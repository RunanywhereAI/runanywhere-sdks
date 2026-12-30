/**
 * @file rac_device_manager.cpp
 * @brief Device Registration Manager Implementation
 *
 * All business logic for device registration lives here.
 * Platform-specific operations are delegated to callbacks.
 */

#include "rac/infrastructure/device/rac_device_manager.h"

#include "rac_device_live_state_internal.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "core/internal/sdk_state_internal.h"
#include "infrastructure/device/device_registration_internal.h"
#include "infrastructure/events/sdk_event_publish.h"
#include "infrastructure/network/auth_session_internal.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_platform_adapter.h"
#include "rac/core/rac_sdk_state.h"
#include "rac/core/rac_types.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/network/rac_endpoints.h"
#include "rac/infrastructure/telemetry/rac_telemetry_manager.h"

// =============================================================================
// INTERNAL STATE
// =============================================================================

namespace {

// Thread-safe callback storage
struct DeviceManagerState {
    rac_device_callbacks_t callbacks = {};
    bool callbacks_set = false;
    // Set when the authenticate response reported device_registered=false —
    // the server holds only a placeholder row, so the platform-persisted
    // is_registered flag is stale and must not skip registration. Atomic,
    // because that response can arrive inside a registration's own callback.
    std::atomic<bool> server_unregistered{false};
    // A registration holds the mutex, on this thread or another one.
    std::atomic<bool> registering{false};
    // The platform's flag only says that the device is registered. This is for whom, see
    // rac::auth::account_id(). Empty while it is not known.
    std::string registered_account;
    std::mutex mutex;
};

DeviceManagerState& get_state() {
    static DeviceManagerState state;
    return state;
}

// Logging category
static const char* LOG_CAT = "DeviceManager";

constexpr const char* kRegisteredAccountKey = "com.runanywhere.sdk.device.registeredAccount";

// Whether the platform's flag counts for this account. Ask before reading the flag: on desktop
// that also marks this run as registered. Caller must hold state.mutex.
bool registration_is_for(DeviceManagerState& state, const std::string& account) {
    const rac_platform_adapter_t* adapter = rac_get_platform_adapter();
    if (state.registered_account.empty() && adapter && adapter->secure_get) {
        char* stored = nullptr;
        const rac_result_t result =
            adapter->secure_get(kRegisteredAccountKey, &stored, adapter->user_data);
        state.registered_account = stored ? stored : "";
        rac_free(stored);
        if (state.registered_account.empty() && result != RAC_ERROR_FILE_NOT_FOUND) {
            return false;  // Not readable. Registering once more does no harm.
        }
    }
    // An install from before the account was stored has none, and its flag counts.
    return state.registered_account.empty() || state.registered_account == account;
}

// False when it cannot be stored. Caller must hold state.mutex.
bool remember_registered_account(DeviceManagerState& state, const std::string& account) {
    if (state.registered_account == account) {
        return true;
    }
    const rac_platform_adapter_t* adapter = rac_get_platform_adapter();
    if (adapter && adapter->secure_set &&
        adapter->secure_set(kRegisteredAccountKey, account.c_str(), adapter->user_data) !=
            RAC_SUCCESS) {
        return false;
    }
    state.registered_account = account;
    return true;
}

}  // namespace

// =============================================================================
// PUBLIC API
// =============================================================================

extern "C" {

rac_result_t rac_device_manager_set_callbacks(const rac_device_callbacks_t* callbacks) {
    if (!callbacks) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // Validate required callbacks
    if (!callbacks->get_device_info || !callbacks->get_device_id || !callbacks->is_registered ||
        !callbacks->set_registered || !callbacks->http_post) {
        RAC_LOG_ERROR(LOG_CAT, "One or more required callbacks are NULL");
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    auto& state = get_state();
    std::lock_guard<std::mutex> lock(state.mutex);

    state.callbacks = *callbacks;
    state.callbacks_set = true;

    RAC_LOG_INFO(LOG_CAT, "Device manager callbacks configured");
    return RAC_SUCCESS;
}

void rac_device_manager_clear_callbacks(void) {
    auto& state = get_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.callbacks = {};
    state.callbacks_set = false;
    state.registered_account.clear();
    RAC_LOG_INFO(LOG_CAT, "Device manager callbacks cleared");
}

void rac_device_manager_notify_server_unregistered(void) {
    get_state().server_unregistered = true;
    RAC_LOG_INFO(LOG_CAT,
                 "Server reports device not registered (placeholder row) — next "
                 "registration attempt will run regardless of the persisted flag");
}

rac_result_t rac_device_manager_sample_live_state(rac_device_live_state_t* out) {
    if (!out) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    *out = {};
    out->battery_level = -1.0;

    auto& state = get_state();
    // try_lock: never let event tracking block behind an in-flight
    // registration HTTP round-trip; the caller keeps unknown sentinels.
    std::unique_lock<std::mutex> lock(state.mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        return RAC_ERROR_NOT_INITIALIZED;
    }
    if (!state.callbacks_set || !state.callbacks.get_device_info) {
        return RAC_ERROR_NOT_INITIALIZED;
    }

    // Platform fills a stack struct; string fields point at platform-owned
    // storage (same contract as registration) — copy what we keep before
    // releasing the lock.
    rac_device_registration_info_t info = {};
    info.battery_level = -1.0;
    state.callbacks.get_device_info(&info, state.callbacks.user_data);

    out->battery_level = info.battery_level;
    if (info.battery_state && info.battery_state[0] != '\0') {
        strncpy(out->battery_state, info.battery_state, sizeof(out->battery_state) - 1);
    }
    out->is_low_power_mode = info.is_low_power_mode;
    out->has_low_power_mode = RAC_TRUE;
    out->total_memory = info.total_memory;
    out->available_memory = info.available_memory;
    return RAC_SUCCESS;
}

static thread_local rac::auth::Session t_registration_session;

struct RegistrationScope {
    RegistrationScope(std::atomic<bool>& running, const rac::auth::Session& session)
        : running_(running) {
        t_registration_session = session;  // first, because the copy can throw
        running_ = true;
    }
    ~RegistrationScope() {
        running_ = false;
        t_registration_session = {};
    }

   private:
    std::atomic<bool>& running_;
};

// What is read, sent and answered in here belongs to `session`. Caller must hold state.mutex.
static rac_result_t register_if_needed_locked(DeviceManagerState& state,
                                              const rac::auth::Session& session,
                                              rac_environment_t env, const char* build_token) {
    const RegistrationScope scope(state.registering, session);
    if (!state.callbacks_set) {
        // Benign during early init: the platform adapter may bind callbacks
        // after the first register-attempt (Web SDK ordering). Caller surfaces
        // a typed RAC_ERROR_NOT_INITIALIZED for retry logic.
        RAC_LOG_DEBUG(LOG_CAT, "Device manager callbacks not set yet — deferring registration");
        return RAC_ERROR_NOT_INITIALIZED;
    }
    const auto stopped = [&session] { return session != rac::auth::current_session(); };
    if (stopped()) {
        return RAC_ERROR_CANCELLED;
    }
    // An install that has no account stored yet gets this one, so its flag counts for no other.
    const bool is_for_this_account = registration_is_for(state, session.backend) &&
                                     remember_registered_account(state, session.backend);
    if (stopped()) {
        return RAC_ERROR_CANCELLED;
    }
    if (!is_for_this_account) {
        state.callbacks.set_registered(RAC_FALSE, state.callbacks.user_data);
    }

    // Step 1: Check if already registered
    // Production behavior: Skip if already registered (performance, network efficiency)
    // Development behavior: Always update via UPSERT (track active devices, update last_seen_at)
    // Server heal: the authenticate response can report device_registered=false
    // (backend holds only a placeholder row), which overrides the stale
    // platform-persisted flag — otherwise a server-side device reset leaves an
    // "Unknown"/"SDK Device" row that production mode never upgrades.
    const bool was_registered =
        is_for_this_account &&
        state.callbacks.is_registered(state.callbacks.user_data) == RAC_TRUE &&
        !state.server_unregistered;
    if (was_registered && env != RAC_ENV_DEVELOPMENT) {
        RAC_LOG_DEBUG(LOG_CAT, "Device already registered, skipping (production mode)");
        // Skip the network round-trip, but still emit the device.registered
        // telemetry so the dashboard reflects the active device on every launch
        // (not only the first-ever registration).
        const char* registered_device_id = state.callbacks.get_device_id(state.callbacks.user_data);
        if (stopped()) {
            return RAC_ERROR_CANCELLED;
        }
        if (registered_device_id != nullptr && registered_device_id[0] != '\0') {
            rac::events::publish_device_registered(session.run, registered_device_id);
        }
        return RAC_SUCCESS;
    }

    if (was_registered && env == RAC_ENV_DEVELOPMENT) {
        RAC_LOG_DEBUG(LOG_CAT,
                      "Device marked as registered, but will update via UPSERT (development mode)");
    }

    RAC_LOG_INFO(LOG_CAT, "Starting device registration%s",
                 (env == RAC_ENV_DEVELOPMENT && was_registered)
                     ? " (UPSERT will update existing records)"
                     : "");

    // Step 2: Get device ID
    const char* device_id = state.callbacks.get_device_id(state.callbacks.user_data);
    if (!device_id || strlen(device_id) == 0) {
        RAC_LOG_ERROR(LOG_CAT, "Failed to get device ID");
        rac::events::publish_device_registration_failed(session.run, RAC_ERROR_INVALID_STATE,
                                                        "Failed to get device ID");
        return RAC_ERROR_INVALID_STATE;
    }
    RAC_LOG_DEBUG(LOG_CAT, "Device identifier resolved for registration");

    // Step 3: Get device info
    rac_device_registration_info_t device_info = {};
    state.callbacks.get_device_info(&device_info, state.callbacks.user_data);

    // Ensure device_id is set in info
    device_info.device_id = device_id;

    // Step 4: Build registration request
    rac_device_registration_request_t request = {};
    request.device_info = device_info;

    // Get SDK version from SDK config if available
    const rac_sdk_config_t* sdk_config = rac_sdk_get_config();
    request.sdk_version = sdk_config ? sdk_config->sdk_version : "unknown";
    request.client_info = sdk_config ? sdk_config->client_info : *rac_sdk_get_client_info();
    request.build_token = (env == RAC_ENV_DEVELOPMENT) ? build_token : nullptr;
    request.last_seen_at_ms = rac_get_current_time_ms();

    // Step 5: Serialize to JSON
    char* json_ptr = nullptr;
    size_t json_len = 0;
    rac_result_t result = rac_device_registration_to_json(&request, env, &json_ptr, &json_len);

    if (result != RAC_SUCCESS || !json_ptr) {
        RAC_LOG_ERROR(LOG_CAT, "Failed to build registration JSON");
        rac::events::publish_device_registration_failed(session.run, result,
                                                        "Failed to build registration JSON");
        return result;
    }

    // Step 6: Get endpoint
    const char* endpoint = rac_endpoint_device_registration(env);
    if (!endpoint) {
        RAC_LOG_ERROR(LOG_CAT, "Failed to get device registration endpoint");
        rac_free(json_ptr);
        rac::events::publish_device_registration_failed(session.run, RAC_ERROR_INVALID_STATE,
                                                        "Failed to get endpoint");
        return RAC_ERROR_INVALID_STATE;
    }
    RAC_LOG_DEBUG(LOG_CAT, "Registration endpoint: %s", endpoint);
    RAC_LOG_DEBUG(LOG_CAT, "Registration payload prepared (%zu bytes)", json_len);

    // Step 7: The register endpoint always requires the SDK bearer token.
    rac_bool_t requires_auth = RAC_TRUE;
    (void)env;

    // Step 8: Make HTTP request via callback
    rac_device_http_response_t response = {};
    result = stopped() ? RAC_ERROR_CANCELLED
                       : state.callbacks.http_post(endpoint, json_ptr, requires_auth, &response,
                                                   state.callbacks.user_data);

    // Free JSON after use
    rac_free(json_ptr);

    if (result == RAC_ERROR_CANCELLED || stopped()) {
        RAC_LOG_INFO(LOG_CAT, "Device registration stopped by a sign-out or another account");
        return RAC_ERROR_CANCELLED;  // the next account registers itself
    }

    // Step 9: Handle response
    if (result != RAC_SUCCESS || response.result != RAC_SUCCESS) {
        const rac_result_t response_result = result != RAC_SUCCESS ? result : response.result;
        if (response_result == RAC_ERROR_NOT_INITIALIZED) {
            // Browser callbacks start a bounded fetch on the event loop and
            // return this sentinel. The Web adapter awaits it and invokes this
            // operation once more with the prepared response; do not emit a
            // false registration-failed event while that request is pending.
            RAC_LOG_DEBUG(LOG_CAT, "Device registration request pending platform completion");
            return response_result;
        }
        std::string error_msg = "Device registration failed";
        if (response.error_message) {
            error_msg = error_msg + ": " + response.error_message;
        }
        RAC_LOG_ERROR(LOG_CAT, "%s", error_msg.c_str());
        rac::events::publish_device_registration_failed(
            session.run, result != RAC_SUCCESS ? result : response.result,
            response.error_message ? response.error_message : "HTTP request failed");
        return response_result;
    }

    // Step 10: Mark as registered (server placeholder, if any, is now upgraded). The account
    // comes first: the flag alone would count for any account.
    const bool is_account_stored = remember_registered_account(state, session.backend);
    if (stopped()) {
        return RAC_ERROR_CANCELLED;
    }
    if (is_account_stored) {
        state.callbacks.set_registered(RAC_TRUE, state.callbacks.user_data);
    } else {
        // For this run, the next one registers it again.
        rac::state::mark_device_registered(session.backend);
    }
    state.server_unregistered = false;
    if (stopped()) {
        return RAC_ERROR_CANCELLED;
    }

    // Step 11: Emit success event
    rac::events::publish_device_registered(session.run, device_id);

    RAC_LOG_INFO(LOG_CAT, "Device registration successful");
    return RAC_SUCCESS;
}

rac_result_t rac_device_manager_register_if_needed(rac_environment_t env, const char* build_token) {
    return rac::device::register_if_needed(rac::auth::current_session(), env, build_token);
}

rac_bool_t rac_device_manager_is_registered(void) {
    auto& state = get_state();
    std::lock_guard<std::mutex> lock(state.mutex);

    if (!state.callbacks_set) {
        return RAC_FALSE;
    }

    // Another account can start while the platform reads its storage, both times.
    const std::string account = rac::auth::current_backend();
    const auto is_current = [&account] { return account == rac::auth::current_backend(); };
    return registration_is_for(state, account) && is_current() &&
                   state.callbacks.is_registered(state.callbacks.user_data) == RAC_TRUE &&
                   is_current()
               ? RAC_TRUE
               : RAC_FALSE;
}

void rac_device_manager_clear_registration(void) {
    auto& state = get_state();
    std::lock_guard<std::mutex> lock(state.mutex);

    if (!state.callbacks_set) {
        return;
    }

    state.callbacks.set_registered(RAC_FALSE, state.callbacks.user_data);
    RAC_LOG_INFO(LOG_CAT, "Device registration cleared");
}

const char* rac_device_manager_get_device_id(void) {
    static thread_local std::string device_id_snapshot;

    auto& state = get_state();
    std::lock_guard<std::mutex> lock(state.mutex);

    if (!state.callbacks_set) {
        device_id_snapshot.clear();
        return nullptr;
    }

    const char* device_id = state.callbacks.get_device_id(state.callbacks.user_data);
    if (device_id == nullptr) {
        device_id_snapshot.clear();
        return nullptr;
    }

    // The callback owns its returned buffer and platform teardown may release
    // that storage as soon as this critical section ends. Snapshot it before
    // unlocking so callers never observe callback-owned memory after return.
    device_id_snapshot = device_id;
    return device_id_snapshot.c_str();
}

}  // extern "C"

rac_result_t rac::device::register_if_needed(const rac::auth::Session& session,
                                             rac_environment_t env, const char* build_token) {
    auto& state = get_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    return register_if_needed_locked(state, session, env, build_token);
}

const rac::auth::Session& rac::device::registration_session() {
    return t_registration_session;
}

rac_result_t rac::device::register_unless_busy(const rac::auth::Session& session,
                                               rac_environment_t env) {
    // Other holders of the mutex only read device values, so they are worth a short
    // wait. A registration is not: it may be waiting for the caller's token.
    constexpr int kMaxWaitMs = 1000;
    auto& state = get_state();
    std::unique_lock<std::mutex> lock(state.mutex, std::defer_lock);
    for (int waited_ms = 0; !state.registering && waited_ms < kMaxWaitMs; ++waited_ms) {
        if (lock.try_lock()) {
            return register_if_needed_locked(state, session, env, nullptr);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return RAC_ERROR_SERVICE_BUSY;
}

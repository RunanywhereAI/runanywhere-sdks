/**
 * @file sdk_state.cpp
 * @brief Implementation of centralized SDK state management
 *
 * C++ implementation using:
 * - Meyer's Singleton for thread-safe lazy initialization
 * - std::mutex for thread-safe state access
 * - std::string for automatic memory management
 *
 * Holds non-auth state only. Auth state (tokens, user/org IDs, expiry,
 * refresh-window math, persistence) lives in rac_auth_manager.h /
 * auth_manager.cpp (the single source of truth).
 */

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "core/internal/sdk_state_internal.h"
#include "infrastructure/events/sdk_event_publish.h"
#include "infrastructure/network/auth_session_internal.h"
#include "infrastructure/network/base_url.h"
#include "infrastructure/telemetry/telemetry_manager_internal.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_sdk_state.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/network/rac_environment.h"

// =============================================================================
// Internal C++ State Class
// =============================================================================

class SDKState {
   public:
    // Singleton access (Meyer's Singleton - thread-safe in C++11)
    static SDKState& instance() {
        static SDKState instance;
        return instance;
    }

    // Delete copy/move constructors
    SDKState(const SDKState&) = delete;
    SDKState& operator=(const SDKState&) = delete;

    // ==========================================================================
    // Initialization
    // ==========================================================================

    // Lifecycle STARTED/COMPLETED/FAILED events are published by the sole
    // caller (rac_sdk_init_phase1_proto), which owns the whole Phase-1 span —
    // including validation — and the duration_ms payload.
    rac_result_t initialize(rac_environment_t env, const char* api_key, const char* base_url,
                            const char* device_id, const std::function<void()>& store_rest = {}) {
        const std::lock_guard<std::mutex> start_lock(start_mutex_);
        if (refuses_starts_) {
            return RAC_ERROR_INVALID_STATE;
        }
        const rac_environment_t environment = rac_env_normalize(env);
        const std::string key = api_key ? api_key : "";
        const std::string url = rac::network::resolve_base_url(environment, base_url);
        const std::string account = rac::auth::account_id(url, key);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            is_starting_ = true;
        }
        rac::auth::change_account(url, key, [&] {
            std::lock_guard<std::mutex> lock(mutex_);
            is_starting_ = false;
            ++start_count_;
            if (!account_.empty() && account_ != account) {
                // Nothing of the last account may be sent with the new key and URL.
                rac::events::drop_unsent_telemetry();
                is_device_registered_ = false;
            }
            account_ = account;
            environment_ = environment;
            api_key_ = key;
            base_url_ = url;
            device_id_ = device_id ? device_id : "";
            is_initialized_ = true;
            is_active_ = true;
            account_need_ = rac_env_auth_expected(environment, key.c_str())
                                ? rac::state::AccountNeed::kYes
                                : rac::state::AccountNeed::kNo;
        });
        if (store_rest) {
            store_rest();
        }
        return RAC_SUCCESS;
    }

    // See rac::state::RefuseStarts.
    void refuseStarts(bool refuses) {
        const std::lock_guard<std::mutex> start_lock(start_mutex_);
        refuses_starts_ = refuses;
    }

    bool isInitialized() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return is_initialized_;
    }

    void reset() {
        bool emit_device_unregistered = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // Clear device state only; environment config survives reset.
            emit_device_unregistered = is_device_registered_;
            is_device_registered_ = false;
        }

        if (emit_device_unregistered) {
            rac::events::publish_device_registration_state_changed(false);
        }
    }

    void shutdown() {
        bool was_initialized = false;
        bool emit_device_unregistered = false;
        uint32_t run = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            run = start_count_;
            was_initialized = is_initialized_;
            emit_device_unregistered = is_device_registered_;

            is_device_registered_ = false;
            is_initialized_ = false;
        }

        if (emit_device_unregistered) {
            rac::events::publish_device_registration_state_changed(false);
        }
        // An app can start again when it hears of an event. That run has its own shutdown.
        if (!was_initialized || startCount() != run) {
            return;  // Nothing to clear, or another shutdown still needs the configuration.
        }
        rac::events::publish_shutdown();
        if (startCount() != run) {
            return;
        }
        // The last batch needs the URL and key, so send it before they are cleared.
        (void)rac::events::flush_telemetry_with_failed_batches();

        std::lock_guard<std::mutex> lock(mutex_);
        if (start_count_ != run) {
            return;
        }
        environment_ = RAC_ENV_DEVELOPMENT;
        api_key_.clear();
        base_url_.clear();
        device_id_.clear();
        is_active_ = false;
        ++shutdown_count_;
    }

    // ==========================================================================
    // Environment Queries
    // ==========================================================================

    rac_environment_t getEnvironment() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return environment_;
    }

    const char* getBaseUrl() const {
        // Use thread_local copy to avoid returning c_str() that dangles after mutex release.
        // Valid until the next call from the same thread.
        static thread_local std::string tl_base_url;
        std::lock_guard<std::mutex> lock(mutex_);
        tl_base_url = base_url_;
        return tl_base_url.c_str();
    }

    const char* getApiKey() const {
        // Use thread_local copy to avoid returning c_str() that dangles after mutex release.
        // Valid until the next call from the same thread.
        static thread_local std::string tl_api_key;
        std::lock_guard<std::mutex> lock(mutex_);
        tl_api_key = api_key_;
        return tl_api_key.c_str();
    }

    const char* getDeviceId() const {
        // Use thread_local copy to avoid returning c_str() that dangles after mutex release.
        // Valid until the next call from the same thread.
        static thread_local std::string tl_device_id;
        std::lock_guard<std::mutex> lock(mutex_);
        tl_device_id = device_id_;
        return tl_device_id.c_str();
    }

    // See sdk_state_internal.h.
    uint32_t shutdownCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return shutdown_count_;
    }

    rac::state::AccountNeed accountNeed(uint32_t since) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!is_active_ && is_starting_) {
            return rac::state::AccountNeed::kStarting;
        }
        return is_active_ || shutdown_count_ != since ? account_need_
                                                      : rac::state::AccountNeed::kNoRun;
    }

    rac::state::Backend backend() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {base_url_, api_key_};
    }

    // ==========================================================================
    // Device State
    // ==========================================================================

    void setDeviceRegistered(bool registered, const std::string* backend = nullptr) {
        uint32_t run = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (is_device_registered_ == registered ||
                (backend && *backend != rac::auth::account_id(base_url_, api_key_))) {
                return;
            }
            is_device_registered_ = registered;
            run = rac::telemetry::current_run();
        }
        rac::events::publish_device_registration_state_changed(run, registered);
    }

    bool isDeviceRegistered() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return is_device_registered_;
    }

   private:
    SDKState() = default;
    ~SDKState() = default;

    uint32_t startCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return start_count_;
    }

    // Held for a whole start, before every other lock.
    std::mutex start_mutex_;
    bool refuses_starts_ = false;

    // State
    mutable std::mutex mutex_;
    bool is_initialized_ = false;
    bool is_active_ = false;  // until a shutdown has sent the last batch
    // A start that has not stored its key yet. It waits until the tokens of the last account are
    // gone, and the last run can end meanwhile.
    bool is_starting_ = false;
    uint32_t start_count_ = 0;
    uint32_t shutdown_count_ = 0;

    // Environment
    rac_environment_t environment_ = RAC_ENV_DEVELOPMENT;
    std::string api_key_;
    std::string base_url_;
    std::string device_id_;
    // Of the last start, see rac::auth::account_id(). Both outlive a shutdown.
    std::string account_;
    rac::state::AccountNeed account_need_ = rac::state::AccountNeed::kNoRun;

    // Device
    bool is_device_registered_ = false;
};

rac_result_t rac::state::initialize(rac_environment_t env, const char* api_key,
                                    const char* base_url, const char* device_id,
                                    const std::function<void()>& store_rest) {
    return SDKState::instance().initialize(env, api_key, base_url, device_id, store_rest);
}

rac::state::RefuseStarts::RefuseStarts() {
    SDKState::instance().refuseStarts(true);
}

rac::state::RefuseStarts::~RefuseStarts() {
    SDKState::instance().refuseStarts(false);
}

uint32_t rac::state::shutdown_count() {
    return SDKState::instance().shutdownCount();
}

rac::state::AccountNeed rac::state::account_need(uint32_t since) {
    return SDKState::instance().accountNeed(since);
}

rac::state::Backend rac::state::backend() {
    return SDKState::instance().backend();
}

void rac::state::mark_device_registered(const std::string& backend) {
    SDKState::instance().setDeviceRegistered(true, &backend);
}

// =============================================================================
// C API Implementation
// =============================================================================

extern "C" {

rac_result_t rac_state_initialize(rac_environment_t env, const char* api_key, const char* base_url,
                                  const char* device_id) {
    return SDKState::instance().initialize(env, api_key, base_url, device_id);
}

bool rac_state_is_initialized(void) {
    return SDKState::instance().isInitialized();
}

void rac_state_reset(void) {
    SDKState::instance().reset();
}

void rac_state_shutdown(void) {
    SDKState::instance().shutdown();
}

rac_environment_t rac_state_get_environment(void) {
    return SDKState::instance().getEnvironment();
}

const char* rac_state_get_base_url(void) {
    return SDKState::instance().getBaseUrl();
}

const char* rac_state_get_api_key(void) {
    return SDKState::instance().getApiKey();
}

const char* rac_state_get_device_id(void) {
    return SDKState::instance().getDeviceId();
}

void rac_state_set_device_registered(bool registered) {
    SDKState::instance().setDeviceRegistered(registered);
}

bool rac_state_is_device_registered(void) {
    return SDKState::instance().isDeviceRegistered();
}

}  // extern "C"

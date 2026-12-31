/**
 * @file auth_manager.cpp
 * @brief Authentication state management implementation
 */

#include "auth_session_internal.h"

#include <cstdlib>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <mutex>
#include <string>

#include "../device/rac_device_live_state_internal.h"
#include "core/internal/sdk_state_internal.h"
#include "infrastructure/device/device_registration_internal.h"
#include "infrastructure/events/sdk_event_publish.h"
#include "infrastructure/telemetry/telemetry_manager_internal.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_sdk_state.h"
#include "rac/core/rac_types.h"
#include "rac/foundation/rac_sha256.h"
#include "rac/infrastructure/device/rac_device_manager.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/network/rac_api_types.h"
#include "rac/infrastructure/network/rac_auth_manager.h"

// =============================================================================
// Global State
// =============================================================================

// commons-005: every read/write of g_auth_state, g_storage, g_storage_available,
// g_session must hold g_auth_mutex. Refresh fires asynchronously from a timer; sign-out
// can happen from any UI thread; HTTP layer reads token on every request.
// Without this lock, rac_auth_clear() can free strings still pointed at by
// callers, and concurrent writes corrupt the state struct.
static std::mutex g_auth_mutex;
static rac_auth_state_t g_auth_state = {};
static rac_secure_storage_t g_storage = {};
static bool g_storage_available = false;
static uint64_t g_session = 0;         // the id of rac::auth::Session
static std::string g_session_backend;  // what that session talks to, see current_backend()
static std::string g_account;          // whose tokens g_auth_state holds, see current_account()
static thread_local uint64_t t_bound_session = 0;  // see rac_auth_bind_session()

// Caller must hold g_auth_mutex. Whether the session this thread is bound to has ended.
static bool bound_session_ended_locked() {
    return t_bound_session != 0 && t_bound_session != g_session;
}

// =============================================================================
// Helpers
// =============================================================================

// Caller must hold g_auth_mutex.
static void free_auth_state_strings_locked() {
    free(g_auth_state.access_token);
    free(g_auth_state.refresh_token);
    free(g_auth_state.device_id);
    free(g_auth_state.user_id);
    free(g_auth_state.organization_id);

    g_auth_state.access_token = nullptr;
    g_auth_state.refresh_token = nullptr;
    g_auth_state.device_id = nullptr;
    g_auth_state.user_id = nullptr;
    g_auth_state.organization_id = nullptr;
}

// Caller must hold g_auth_mutex.
static void reset_auth_state_locked() {
    free_auth_state_strings_locked();
    memset(&g_auth_state, 0, sizeof(g_auth_state));
    g_account.clear();
    ++g_session;
}

std::string rac::auth::account_id(const std::string& base_url, const std::string& api_key) {
    return runanywhere::sha256_hex(base_url + '\n' + api_key);
}

std::string rac::auth::current_backend() {
    const rac::state::Backend backend = rac::state::backend();
    return account_id(backend.base_url, backend.api_key);
}

// The account this run signs in to. Tokens of one account must never reach another backend.
// Empty when the SDK runs without a key.
static std::string current_account() {
    const rac::state::Backend backend = rac::state::backend();
    return backend.api_key.empty() ? "" : rac::auth::account_id(backend.base_url, backend.api_key);
}

// Caller must hold g_auth_mutex.
static rac::auth::Session current_session_locked() {
    return {g_session, rac::auth::current_backend(), rac::telemetry::current_run()};
}

static int64_t current_time_seconds() {
    return (int64_t)time(nullptr);
}

// Caller must hold g_auth_mutex (touches no globals but kept local for symmetry).
static const char* auth_subject_id(const rac_auth_response_t* response) {
    if (!response) {
        return nullptr;
    }
    if (response->user_id && response->user_id[0] != '\0') {
        return response->user_id;
    }
    if (response->organization_id && response->organization_id[0] != '\0') {
        return response->organization_id;
    }
    return nullptr;
}

static void publish_auth_success_event(uint32_t run, const rac_auth_response_t* response,
                                       bool refresh) {
    const char* operation = refresh ? "auth.refresh" : "auth.authenticate";
    if (refresh) {
        rac::events::publish_auth_token_refreshed(run, auth_subject_id(response), "runanywhere",
                                                  "sdk", operation,
                                                  response ? response->device_id : nullptr);
    } else {
        rac::events::publish_auth_succeeded(run, auth_subject_id(response), "runanywhere", "sdk",
                                            operation, response ? response->device_id : nullptr);
    }
}

static void publish_auth_failure_event(uint32_t run, const char* message, bool refresh,
                                       rac_result_t code = RAC_ERROR_AUTHENTICATION_FAILED) {
    rac::events::publish_auth_failed(run, code, message, "runanywhere", "sdk",
                                     refresh ? "auth.refresh" : "auth.authenticate");
}

// Caller must hold g_auth_mutex. Mirrors rac_auth_is_authenticated() without
// re-locking so authenticated checks performed inside the lock stay consistent.
static bool is_authenticated_locked() {
    return g_auth_state.is_authenticated && g_auth_state.access_token != nullptr &&
           g_auth_state.access_token[0] != '\0';
}

// What RAC_KEY_ACCOUNT holds: the account, and a hash of the credentials stored with it. Each is
// a write of its own, so two processes that share the storage can leave the credentials of one
// account with the name of another.
static std::string account_record(const std::string& account,
                                  std::initializer_list<const char*> credentials) {
    std::string stored_together = account;
    for (const char* value : credentials) {
        stored_together += '\n';
        stored_together += value ? value : "";
    }
    return account + ':' + runanywhere::sha256_hex(stored_together);
}

// Caller must hold g_auth_mutex. Mirrors rac_auth_save_tokens(); extracted so
// handle_auth_response() can persist atomically without releasing the lock.
static int save_tokens_locked() {
    if (!g_storage_available) {
        return RAC_SUCCESS;
    }

    int result = RAC_SUCCESS;

    // Persist an exact snapshot, including removal of optional values omitted
    // by a later refresh response. Otherwise a future process launch could
    // restore stale device/user/organization identity from an older response.
    const auto persist = [&](const char* key, const char* value) {
        const int operation_result = value ? g_storage.store(key, value, g_storage.context)
                                           : g_storage.delete_key(key, g_storage.context);
        if (operation_result != 0) {
            result = RAC_ERROR_SECURE_STORAGE_FAILED;
        }
    };
    persist(RAC_KEY_ACCESS_TOKEN, g_auth_state.access_token);
    persist(RAC_KEY_REFRESH_TOKEN, g_auth_state.refresh_token);
    persist(RAC_KEY_DEVICE_ID, g_auth_state.device_id);
    persist(RAC_KEY_USER_ID, g_auth_state.user_id);
    persist(RAC_KEY_ORGANIZATION_ID, g_auth_state.organization_id);
    const std::string record = account_record(
        g_account, {g_auth_state.access_token, g_auth_state.refresh_token, g_auth_state.device_id,
                    g_auth_state.user_id, g_auth_state.organization_id});
    persist(RAC_KEY_ACCOUNT, g_account.empty() ? nullptr : record.c_str());

    return result;
}

// Caller must hold g_auth_mutex. Every key is attempted even after a failure
// so logout and rollback cannot leave avoidable credential fragments behind.
static rac_result_t delete_stored_auth_locked() {
    if (!g_storage_available) {
        return RAC_SUCCESS;
    }

    rac_result_t result = RAC_SUCCESS;
    const auto delete_key = [&](const char* key) {
        if (g_storage.delete_key(key, g_storage.context) != 0) {
            result = RAC_ERROR_SECURE_STORAGE_FAILED;
        }
    };
    delete_key(RAC_KEY_ACCESS_TOKEN);
    delete_key(RAC_KEY_REFRESH_TOKEN);
    delete_key(RAC_KEY_DEVICE_ID);
    delete_key(RAC_KEY_USER_ID);
    delete_key(RAC_KEY_ORGANIZATION_ID);
    delete_key(RAC_KEY_ACCOUNT);
    return result;
}

// =============================================================================
// Initialization
// =============================================================================

void rac_auth_init(const rac_secure_storage_t* storage) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    if (bound_session_ended_locked()) {
        return;
    }
    reset_auth_state_locked();
    if (t_bound_session != 0) {
        t_bound_session = g_session;
    }

    if (storage && storage->store && storage->retrieve && storage->delete_key) {
        g_storage = *storage;
        g_storage_available = true;
    } else {
        memset(&g_storage, 0, sizeof(g_storage));
        g_storage_available = false;
    }
}

void rac_auth_reset(void) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    reset_auth_state_locked();
}

// =============================================================================
// Token State
// =============================================================================

bool rac_auth_is_authenticated(void) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    return is_authenticated_locked();
}

// Caller must hold g_auth_mutex. Shared by rac_auth_needs_refresh() and
// rac_auth_get_valid_token() so the staleness rule cannot drift between the
// two call sites the way it did before (#605 review): checking "no refresh
// token" before "unknown expiry" let a restored access-only token (no
// refresh_token, token_expires_at == 0 — the only state
// rac_auth_load_stored_tokens() can produce for legacy/refresh-less storage)
// bypass the unknown-expiry check entirely and report authenticated forever,
// with no way to ever detect staleness or trigger recovery.
//
// Unknown expiry (token_expires_at <= 0, true for every token that just came
// from storage) always needs revalidation, checked first regardless of
// whether a refresh token exists: with one, the caller refreshes; without
// one (access-only), rac_auth_build_refresh_request() has no refresh_token
// to build a request from, so perform_authentication() fails that refresh
// attempt closed and re-authenticates with the API key instead of trusting
// a token whose staleness can never be known. Only once expiry is known (set
// by an actual authenticate/refresh response, which always persists both
// tokens together) does "no refresh token" become a legitimate no-op.
static bool needs_refresh_locked() {
    if (g_auth_state.token_expires_at <= 0) {
        return true;  // Unknown expiry, assume needs refresh
    }
    if (!g_auth_state.refresh_token || g_auth_state.refresh_token[0] == '\0') {
        return false;  // Known-fresh expiry with nothing to refresh toward.
    }

    // Check if token expires within 60 seconds
    int64_t now = current_time_seconds();
    return (g_auth_state.token_expires_at - now) < 60;
}

bool rac_auth_needs_refresh(void) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    return needs_refresh_locked();
}

// commons-005: getters copy under the lock into a thread_local buffer so the
// returned pointer remains valid even if another thread calls rac_auth_clear()
// or handle_auth_response() right after we return. Mirrors the proven pattern
// in sdk_state.cpp / model_paths.cpp. Contract: pointer is valid until the
// next rac_auth_* call on this thread.
const char* rac_auth_get_access_token(void) {
    static thread_local std::string tl_access_token;
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    if (!is_authenticated_locked()) {
        return nullptr;
    }
    tl_access_token = g_auth_state.access_token;
    return tl_access_token.c_str();
}

const char* rac_auth_get_refresh_token(void) {
    static thread_local std::string tl_refresh_token;
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    if (!g_auth_state.refresh_token || g_auth_state.refresh_token[0] == '\0') {
        return nullptr;
    }
    tl_refresh_token = g_auth_state.refresh_token;
    return tl_refresh_token.c_str();
}

int64_t rac_auth_get_token_expires_at(void) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    return g_auth_state.token_expires_at;
}

const char* rac_auth_get_device_id(void) {
    static thread_local std::string tl_device_id;
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    if (!g_auth_state.device_id) {
        return nullptr;
    }
    tl_device_id = g_auth_state.device_id;
    return tl_device_id.c_str();
}

const char* rac_auth_get_user_id(void) {
    static thread_local std::string tl_user_id;
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    if (!g_auth_state.user_id) {
        return nullptr;
    }
    tl_user_id = g_auth_state.user_id;
    return tl_user_id.c_str();
}

const char* rac_auth_get_organization_id(void) {
    static thread_local std::string tl_organization_id;
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    if (!g_auth_state.organization_id) {
        return nullptr;
    }
    tl_organization_id = g_auth_state.organization_id;
    return tl_organization_id.c_str();
}

// =============================================================================
// Request Building
// =============================================================================

char* rac_auth_build_authenticate_request(const rac_sdk_config_t* config) {
    if (!config)
        return nullptr;

    rac_auth_request_t request = {};
    request.api_key = config->api_key;
    request.device_id = config->device_id;
    request.platform = config->platform;
    request.sdk_version = config->sdk_version;

    return rac_auth_request_to_json(&request);
}

char* rac_auth_build_refresh_request(void) {
    // Snapshot the two strings under the lock then build the JSON outside —
    // rac_refresh_request_to_json() allocates and is independent of globals.
    std::string device_id_copy;
    std::string refresh_token_copy;
    {
        std::lock_guard<std::mutex> lock(g_auth_mutex);
        if (!g_auth_state.refresh_token || !g_auth_state.device_id) {
            return nullptr;
        }
        device_id_copy = g_auth_state.device_id;
        refresh_token_copy = g_auth_state.refresh_token;
    }

    rac_refresh_request_t request = {};
    request.device_id = device_id_copy.c_str();
    request.refresh_token = refresh_token_copy.c_str();

    return rac_refresh_request_to_json(&request);
}

// =============================================================================
// Response Handling
// =============================================================================

// Caller must hold g_auth_mutex.
static int update_auth_state_from_response_locked(const rac_auth_response_t* response,
                                                  const std::string& account) {
    if (!response || !response->access_token || !response->refresh_token) {
        return -1;
    }

    // Pre-allocate required strings before modifying state
    char* new_access = rac_strdup(response->access_token);
    char* new_refresh = rac_strdup(response->refresh_token);
    if (!new_access || !new_refresh) {
        free(new_access);
        free(new_refresh);
        return -1;
    }

    // Free old strings
    free_auth_state_strings_locked();

    // Assign pre-allocated required values
    g_auth_state.access_token = new_access;
    g_auth_state.refresh_token = new_refresh;

    // Copy optional values (NULL is acceptable)
    g_auth_state.device_id = rac_strdup(response->device_id);
    g_auth_state.user_id = rac_strdup(response->user_id);
    g_auth_state.organization_id = rac_strdup(response->organization_id);

    // Calculate expiry timestamp
    g_auth_state.token_expires_at = current_time_seconds() + response->expires_in;
    g_auth_state.is_authenticated = true;
    g_account = account;

    return 0;
}

rac_result_t rac::auth::handle_token_response(const char* json, bool refresh,
                                              const Session& session,
                                              const std::function<void()>& before_callbacks) {
    const auto refuse = [&](const char* message) -> rac_result_t {
        if (session != current_session()) {
            return RAC_ERROR_CANCELLED;
        }
        before_callbacks();
        publish_auth_failure_event(session.run, message, refresh);
        return -1;
    };
    if (!json) {
        return refuse("Authentication response body is missing");
    }

    rac_auth_response_t response = {};
    if (rac_auth_response_from_json(json, &response) != 0) {
        return refuse("Authentication response is invalid");
    }

    // Registration heal: the authenticate response reports
    // device_registered=false when the backend only holds a placeholder row
    // for this device. Absent field (older backends) means no override.
    const bool server_unregistered =
        !refresh && (strstr(json, "\"device_registered\":false") != nullptr ||
                     strstr(json, "\"device_registered\": false") != nullptr);

    int result;
    bool renewed;
    {
        std::lock_guard<std::mutex> lock(g_auth_mutex);
        if (session != current_session_locked()) {
            rac_auth_response_free(&response);
            return RAC_ERROR_CANCELLED;
        }
        renewed = is_authenticated_locked();
        // The session's backend, not the current one: another thread can switch right now.
        result = update_auth_state_from_response_locked(
            &response, current_account().empty() ? "" : session.backend);

        // Save to secure storage atomically while still holding the lock so
        // we cannot race a concurrent rac_auth_clear() between the in-memory
        // update and the persisted copy.
        if (result == RAC_SUCCESS) {
            result = save_tokens_locked();
            if (result != RAC_SUCCESS) {
                // A partial durable write is not authenticated state. Fail
                // closed, clear process memory, and best-effort delete every
                // auth key before returning the persistence failure.
                reset_auth_state_locked();
                (void)delete_stored_auth_locked();
            }
        }
    }

    before_callbacks();

    // Flag the device manager so the phase-2 registration runs even when the
    // platform-persisted is_registered flag says otherwise.
    if (server_unregistered) {
        rac_device_manager_notify_server_unregistered();
    }

    // Publish events outside the lock (lock-copy-dispatch) — subscribers may
    // re-enter auth APIs (e.g. to log token state) so holding the mutex would
    // deadlock.
    if (result == RAC_SUCCESS) {
        publish_auth_success_event(session.run, &response, refresh);
        // The first token: drain telemetry batches deferred by the pre-auth
        // flush gate (see rac_telemetry_manager_flush). Not after a renewal: a
        // batch can be what asked for it, and one more would ask again.
        if (!renewed) {
            rac_events_flush_telemetry_sink();
        }
        // The freshly minted token is now available: run the forced
        // registration immediately so the server's placeholder row upgrades
        // this session instead of on the next launch.
        // A registration that is running already sends with this token.
        if (server_unregistered) {
            (void)rac::device::register_unless_busy(session, rac_state_get_environment());
        }
    } else {
        if (result == RAC_ERROR_SECURE_STORAGE_FAILED) {
            publish_auth_failure_event(session.run, "Failed to persist authentication state",
                                       refresh, RAC_ERROR_SECURE_STORAGE_FAILED);
        } else {
            publish_auth_failure_event(session.run, "Failed to update authentication state",
                                       refresh);
        }
    }

    rac_auth_response_free(&response);
    return result;
}

int rac_auth_handle_authenticate_response(const char* json) {
    return rac::auth::handle_token_response(json, false, rac::auth::current_session(), [] {});
}

int rac_auth_handle_refresh_response(const char* json) {
    // Same response format as authenticate; event semantics are distinct.
    return rac::auth::handle_token_response(json, true, rac::auth::current_session(), [] {});
}

uint64_t rac_auth_get_session_id(void) {
    return rac::auth::current_session().id;
}

rac_result_t rac_auth_handle_session_response(uint64_t session_id, const char* json,
                                              rac_bool_t is_refresh) {
    const rac::auth::Session session = rac::auth::current_session();
    if (session.id != session_id) {
        return RAC_ERROR_CANCELLED;
    }
    return rac::auth::handle_token_response(json, is_refresh == RAC_TRUE, session, [] {});
}

// =============================================================================
// Token Management
// =============================================================================

int rac_auth_get_valid_token(const char** out_token, bool* out_needs_refresh) {
    if (!out_token || !out_needs_refresh)
        return -1;

    *out_token = nullptr;
    *out_needs_refresh = false;

    // commons-005: copy the token under the lock into a thread_local buffer so
    // the *out_token pointer remains valid after we drop the lock.
    static thread_local std::string tl_valid_token;
    std::lock_guard<std::mutex> lock(g_auth_mutex);

    if (!is_authenticated_locked()) {
        return -1;
    }

    // Shared with rac_auth_needs_refresh() (see needs_refresh_locked()) so
    // an access-only restored token (no refresh_token) cannot independently
    // bypass the unknown-expiry check here and report itself valid forever.
    if (needs_refresh_locked()) {
        *out_needs_refresh = true;
        return 1;  // Caller should refresh
    }

    tl_valid_token = g_auth_state.access_token;
    *out_token = tl_valid_token.c_str();
    return 0;
}

rac_result_t rac_auth_clear(void) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);

    // Clear in-memory state
    reset_auth_state_locked();

    return delete_stored_auth_locked();
}

rac_result_t rac_auth_clear_session(uint64_t session_id) {
    const rac::auth::Session session = rac::auth::current_session();
    return session.id == session_id ? rac::auth::drop_tokens(session) : RAC_ERROR_CANCELLED;
}

void rac_auth_bind_session(uint64_t session_id) {
    t_bound_session = session_id;
}

rac::auth::Session rac::auth::current_session() {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    return current_session_locked();
}

// Caller must hold g_auth_mutex.
static void use_backend_locked(const std::string& backend) {
    if (g_session_backend != backend) {
        g_session_backend = backend;
        ++g_session;  // also before the first sign-in: its answer may still be on the way
    }
}

// Caller must hold g_auth_mutex. `account` is empty for a run without a key. The stored tokens
// stay, with the name of their account: the storage can still be the one of an older start, and
// Flutter's must not be called from another isolate. Loading them for another account deletes
// them, and the next sign-in replaces them.
static void forget_other_accounts_locked(const std::string& account) {
    if (is_authenticated_locked() && (account.empty() || g_account != account)) {
        reset_auth_state_locked();
    }
}

void rac::auth::change_account(const std::string& base_url, const std::string& api_key,
                               const std::function<void()>& set_state) {
    const std::string backend = account_id(base_url, api_key);
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    use_backend_locked(backend);
    forget_other_accounts_locked(api_key.empty() ? "" : backend);
    set_state();
}

rac::auth::Session rac::auth::start_session() {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    const std::string backend = current_backend();
    use_backend_locked(backend);
    const std::string account = current_account();
    // Before the state is set there is no account yet, and loaded tokens wait for it.
    if (!account.empty() || rac_state_is_initialized()) {
        forget_other_accounts_locked(account);
    }
    // One that ended is no current session, so nothing is sent or stored for it.
    const uint64_t id = t_bound_session != 0 ? t_bound_session : g_session;
    return {id, backend, rac::telemetry::current_run()};
}

const char* rac::auth::access_token(const Session& session) {
    static thread_local std::string tl_access_token;
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    if (session != current_session_locked() || !is_authenticated_locked()) {
        return nullptr;
    }
    tl_access_token = g_auth_state.access_token;
    return tl_access_token.c_str();
}

rac_result_t rac::auth::drop_tokens(const Session& session) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    if (session != current_session_locked()) {
        return RAC_ERROR_CANCELLED;
    }
    reset_auth_state_locked();
    return delete_stored_auth_locked();
}

// =============================================================================
// Persistence
// =============================================================================

int rac_auth_load_stored_tokens(void) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    if (bound_session_ended_locked()) {
        return RAC_ERROR_CANCELLED;
    }

    // Platforms that restore after the state is set: a keyless development run
    // is anonymous, so an account from an earlier run must not come back.
    if (rac_state_is_initialized() &&
        !rac_env_auth_expected(rac_state_get_environment(), rac_state_get_api_key())) {
        return RAC_ERROR_FILE_NOT_FOUND;
    }

    if (!g_storage_available) {
        return RAC_ERROR_NOT_SUPPORTED;
    }

    char* loaded_access_token = nullptr;
    char* loaded_refresh_token = nullptr;
    char* loaded_device_id = nullptr;
    char* loaded_user_id = nullptr;
    char* loaded_organization_id = nullptr;
    char* loaded_record = nullptr;

    const auto free_loaded = [&]() {
        free(loaded_access_token);
        free(loaded_refresh_token);
        free(loaded_device_id);
        free(loaded_user_id);
        free(loaded_organization_id);
        free(loaded_record);
    };

    const auto retrieve = [&](const char* key, bool required, char** out_value) -> int {
        // More than a server takes in a header, so a token that works fits
        char buffer[16 * 1024] = {};
        const int result = g_storage.retrieve(key, buffer, sizeof(buffer), g_storage.context);

        if (result > 0) {
            if (static_cast<size_t>(result) >= sizeof(buffer)) {
                memset(buffer, 0, sizeof(buffer));
                return RAC_ERROR_BUFFER_TOO_SMALL;
            }
            if (buffer[0] == '\0') {
                memset(buffer, 0, sizeof(buffer));
                return RAC_ERROR_SECURE_STORAGE_FAILED;
            }

            *out_value = rac_strdup(buffer);
            memset(buffer, 0, sizeof(buffer));
            return *out_value != nullptr ? RAC_SUCCESS : RAC_ERROR_OUT_OF_MEMORY;
        }

        memset(buffer, 0, sizeof(buffer));
        if (result == RAC_ERROR_FILE_NOT_FOUND) {
            return required ? RAC_ERROR_FILE_NOT_FOUND : RAC_SUCCESS;
        }
        if (result == 0) {
            return RAC_ERROR_SECURE_STORAGE_FAILED;
        }
        return result;
    };

    int result = retrieve(RAC_KEY_ACCESS_TOKEN, true, &loaded_access_token);
    if (result == RAC_SUCCESS) {
        result = retrieve(RAC_KEY_REFRESH_TOKEN, false, &loaded_refresh_token);
    }
    if (result == RAC_SUCCESS) {
        result = retrieve(RAC_KEY_DEVICE_ID, false, &loaded_device_id);
    }
    if (result == RAC_SUCCESS) {
        result = retrieve(RAC_KEY_USER_ID, false, &loaded_user_id);
    }
    if (result == RAC_SUCCESS) {
        result = retrieve(RAC_KEY_ORGANIZATION_ID, false, &loaded_organization_id);
    }
    if (result == RAC_SUCCESS) {
        result = retrieve(RAC_KEY_ACCOUNT, false, &loaded_record);
    }
    if (result != RAC_SUCCESS) {
        free_loaded();
        return result;
    }

    const std::string record = loaded_record ? loaded_record : "";
    const std::string account = record.substr(0, record.find(':'));
    const bool stored_together =
        record.empty() ||
        record ==
            account_record(account, {loaded_access_token, loaded_refresh_token, loaded_device_id,
                                     loaded_user_id, loaded_organization_id});
    if (!stored_together) {
        // Nothing is deleted: another process may be storing them right now.
        free_loaded();
        return RAC_ERROR_FILE_NOT_FOUND;
    }
    if (rac_state_is_initialized() && account != current_account()) {
        free_loaded();
        (void)delete_stored_auth_locked();  // the next sign-in replaces what is left
        return RAC_ERROR_FILE_NOT_FOUND;
    }

    // Commit only after every read succeeds or cleanly misses. A transient
    // failure on one optional item must not replace an already-valid in-memory
    // auth state with a partially restored one.
    free_auth_state_strings_locked();
    g_auth_state.access_token = loaded_access_token;
    g_auth_state.refresh_token = loaded_refresh_token;
    g_auth_state.device_id = loaded_device_id;
    g_auth_state.user_id = loaded_user_id;
    g_auth_state.organization_id = loaded_organization_id;
    free(loaded_record);
    g_account = account;
    g_auth_state.is_authenticated = true;
    // Token expiry is unknown when loading, so it will trigger refresh on first use.
    g_auth_state.token_expires_at = 0;

    return RAC_SUCCESS;
}

int rac_auth_save_tokens(void) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    return save_tokens_locked();
}

/**
 * @file rac_auth_manager.h
 * @brief Authentication state management
 *
 * Manages authentication state including tokens, expiry, and refresh logic.
 * Platform SDKs provide HTTP transport and secure storage callbacks.
 */

#ifndef RAC_AUTH_MANAGER_H
#define RAC_AUTH_MANAGER_H

#include <stdbool.h>
#include <stdint.h>

#include "rac/core/rac_error.h"
#include "rac/infrastructure/network/rac_api_types.h"
#include "rac/infrastructure/network/rac_environment.h"

#ifdef __cplusplus
extern "C" {
#endif

// =============================================================================
// Auth State
// =============================================================================

/**
 * @brief Authentication state structure
 *
 * Managed internally - use accessor functions.
 */
typedef struct {
    char* access_token;
    char* refresh_token;
    char* device_id;
    char* user_id;  // Can be NULL
    char* organization_id;
    int64_t token_expires_at;  // Unix timestamp (seconds)
    bool is_authenticated;
} rac_auth_state_t;

// =============================================================================
// Platform Callbacks
// =============================================================================

/**
 * @brief Callback for secure storage operations
 *
 * Platform implements to store tokens in Keychain/KeyStore. They run while the
 * core holds its session lock, so they must not call the SDK.
 */
typedef struct {
    /**
     * @brief Store string value securely
     * @param key Storage key
     * @param value Value to store
     * @return 0 on success, -1 on error
     */
    int (*store)(const char* key, const char* value, void* context);

    /**
     * @brief Retrieve string value
     * @param key Storage key
     * @param out_value Output buffer (caller provides)
     * @param buffer_size Size of output buffer
     * @return Positive, non-zero value length on success,
     * RAC_ERROR_FILE_NOT_FOUND for a clean miss, or
     * RAC_ERROR_SECURE_STORAGE_FAILED (or another negative rac_result_t) for
     * a real storage/authentication failure. Zero is a contract violation.
     */
    int (*retrieve)(const char* key, char* out_value, size_t buffer_size, void* context);

    /**
     * @brief Delete stored value
     * @param key Storage key
     * @return 0 on success, -1 on error
     */
    int (*delete_key)(const char* key, void* context);

    /**
     * @brief Context pointer passed to all callbacks
     */
    void* context;
} rac_secure_storage_t;

// =============================================================================
// Keychain Keys (for platform implementations)
// =============================================================================

#define RAC_KEY_ACCESS_TOKEN "com.runanywhere.sdk.accessToken"
#define RAC_KEY_REFRESH_TOKEN "com.runanywhere.sdk.refreshToken"
#define RAC_KEY_DEVICE_ID "com.runanywhere.sdk.deviceId"
#define RAC_KEY_USER_ID "com.runanywhere.sdk.userId"
#define RAC_KEY_ORGANIZATION_ID "com.runanywhere.sdk.organizationId"
#define RAC_KEY_ACCOUNT "com.runanywhere.sdk.account"

// =============================================================================
// Initialization
// =============================================================================

/**
 * @brief Initialize auth manager
 *
 * It signs out in memory, which ends the session. On a thread that is bound to a session it does
 * that only for this one, and the thread is bound to the new session after it. When the session
 * has ended nothing changes. See rac_auth_bind_session().
 *
 * @param storage Secure storage callbacks (can be NULL for in-memory only)
 */
RAC_API void rac_auth_init(const rac_secure_storage_t* storage);

/**
 * @brief Reset auth manager state
 */
RAC_API void rac_auth_reset(void);

// =============================================================================
// Token State
// =============================================================================

/**
 * @brief Check if currently authenticated
 * @return true if valid access token exists
 */
RAC_API bool rac_auth_is_authenticated(void);

/**
 * @brief Check if token needs refresh
 *
 * Returns true if token expires within 60 seconds.
 *
 * @return true if token should be refreshed
 */
RAC_API bool rac_auth_needs_refresh(void);

/**
 * @brief Get current access token
 * @return Access token string, or NULL if not authenticated
 */
RAC_API const char* rac_auth_get_access_token(void);

/**
 * @brief Get current refresh token
 * @return Refresh token string, or NULL if not set
 */
RAC_API const char* rac_auth_get_refresh_token(void);

/**
 * @brief Get token expiry timestamp
 * @return Unix timestamp (seconds) when token expires, or 0 if not set
 */
RAC_API int64_t rac_auth_get_token_expires_at(void);

/**
 * @brief Get current device ID
 * @return Device ID string, or NULL if not set
 */
RAC_API const char* rac_auth_get_device_id(void);

/**
 * @brief Get current user ID
 * @return User ID string, or NULL if not set
 */
RAC_API const char* rac_auth_get_user_id(void);

/**
 * @brief Get current organization ID
 * @return Organization ID string, or NULL if not set
 */
RAC_API const char* rac_auth_get_organization_id(void);

// =============================================================================
// Request Building
// =============================================================================

/**
 * @brief Build authentication request JSON
 *
 * Creates JSON payload for POST /api/v1/auth/sdk/authenticate
 *
 * @param config SDK configuration with credentials
 * @return JSON string (caller must free), or NULL on error
 */
RAC_API char* rac_auth_build_authenticate_request(const rac_sdk_config_t* config);

/**
 * @brief Build token refresh request JSON
 *
 * Creates JSON payload for POST /api/v1/auth/sdk/refresh
 *
 * @return JSON string (caller must free), or NULL if no refresh token
 */
RAC_API char* rac_auth_build_refresh_request(void);

// =============================================================================
// Response Handling
// =============================================================================

/**
 * @brief Id of the session that goes on now
 *
 * A session ends when the account signs out, and when the SDK starts with another
 * backend or API key. Read the id before rac_auth_build_authenticate_request() or
 * rac_auth_build_refresh_request(), and hand it to rac_auth_handle_session_response()
 * with the answer.
 */
RAC_API uint64_t rac_auth_get_session_id(void);

/**
 * @brief Parse and store the answer to a request of this session
 *
 * Like the two functions below, but an answer that comes after the session ended is
 * dropped: nothing is stored and no event is published.
 *
 * @param session_id rac_auth_get_session_id() from before the request was built
 * @param json JSON response body
 * @param is_refresh RAC_TRUE for a refresh, RAC_FALSE for a sign-in with the API key
 * @return RAC_ERROR_CANCELLED when the session ended, else as the functions below
 */
RAC_API rac_result_t rac_auth_handle_session_response(uint64_t session_id, const char* json,
                                                      rac_bool_t is_refresh);

/**
 * @brief Parse and store authentication response
 *
 * Updates internal auth state and optionally persists to secure storage.
 *
 * The tokens go to the session that goes on now. Only for an app that cannot sign out
 * or switch the account while it waits for the answer; any other one uses
 * rac_auth_handle_session_response().
 *
 * @param json JSON response body
 * @return RAC_SUCCESS on success, RAC_ERROR_SECURE_STORAGE_FAILED when the
 * authenticated state cannot be persisted, or another negative error
 */
RAC_API int rac_auth_handle_authenticate_response(const char* json);

/**
 * @brief Parse and store refresh response
 *
 * Updates internal auth state and optionally persists to secure storage.
 * See rac_auth_handle_authenticate_response() for when not to use it.
 *
 * @param json JSON response body
 * @return RAC_SUCCESS on success, RAC_ERROR_SECURE_STORAGE_FAILED when the
 * authenticated state cannot be persisted, or another negative error
 */
RAC_API int rac_auth_handle_refresh_response(const char* json);

// =============================================================================
// Token Management
// =============================================================================

/**
 * @brief Get valid access token, triggering refresh if needed
 *
 * This is the main entry point for getting a token. If the current token
 * is expired or about to expire, it will:
 * 1. Build a refresh request
 * 2. Return a pending state indicating refresh is needed
 *
 * Platform must then:
 * 1. Execute the HTTP request
 * 2. Call rac_auth_handle_session_response with result
 * 3. Call this function again to get the new token
 *
 * @param out_token Output pointer for token string
 * @param out_needs_refresh Set to true if refresh HTTP call is needed
 * @return 0 on success (token valid), 1 if refresh needed, -1 on error
 */
RAC_API int rac_auth_get_valid_token(const char** out_token, bool* out_needs_refresh);

/**
 * @brief Clear all authentication state
 *
 * Clears in-memory state and attempts every secure-storage deletion even when
 * one fails.
 *
 * @return RAC_SUCCESS when every persisted key was deleted, otherwise
 * RAC_ERROR_SECURE_STORAGE_FAILED
 */
RAC_API rac_result_t rac_auth_clear(void);

/**
 * @brief Clear all authentication state of one session
 *
 * For a platform that sends the token requests itself, when the backend takes neither the
 * tokens nor the API key any more. Another thread can have started the SDK with another
 * account meanwhile, and that one stays signed in.
 *
 * @param session_id rac_auth_get_session_id() from before the request was built
 * @return RAC_ERROR_CANCELLED when the session ended, else as rac_auth_clear()
 */
RAC_API rac_result_t rac_auth_clear_session(uint64_t session_id);

/**
 * @brief Make what this thread starts belong to one session
 *
 * For a platform whose parts share the SDK without knowing of each other, like the isolates of
 * Dart: another one can start it with another account just before a call. A call that needs a
 * token then ends with RAC_ERROR_CANCELLED, and does not use or renew the token of the other one.
 * rac_auth_init() and rac_auth_load_stored_tokens() leave the other one signed in as well.
 * Calls that only read or write the state here, like rac_auth_get_access_token() and
 * rac_auth_get_valid_token(), are not bound: they are about the account that is signed in now.
 *
 * It lasts until the thread passes 0, which is never the id of a session. Do that before the
 * thread does anything else.
 *
 * @param session_id rac_auth_get_session_id() from when the call was asked for, or 0
 */
RAC_API void rac_auth_bind_session(uint64_t session_id);

// =============================================================================
// Persistence
// =============================================================================

/**
 * @brief Load tokens from secure storage
 *
 * Call during initialization to restore saved auth state.
 *
 * @return RAC_SUCCESS when tokens loaded, RAC_ERROR_FILE_NOT_FOUND when no
 * access token is stored, when the SDK runs keyless in development (which never
 * signs in) or with another backend or API key than the stored tokens belong to,
 * RAC_ERROR_CANCELLED when the session this thread is bound to has ended,
 * RAC_ERROR_NOT_SUPPORTED without secure storage callbacks, or the underlying
 * storage error on a real failure
 */
RAC_API int rac_auth_load_stored_tokens(void);

/**
 * @brief Save current tokens to secure storage
 *
 * Called automatically by response handlers, but can be called manually.
 *
 * @return RAC_SUCCESS on success or RAC_ERROR_SECURE_STORAGE_FAILED when any
 * token cannot be persisted
 */
RAC_API int rac_auth_save_tokens(void);

#ifdef __cplusplus
}
#endif

#endif  // RAC_AUTH_MANAGER_H

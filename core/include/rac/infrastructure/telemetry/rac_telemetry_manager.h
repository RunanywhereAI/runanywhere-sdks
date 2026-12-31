/**
 * @file rac_telemetry_manager.h
 * @brief Telemetry manager - handles event queuing, batching, and serialization
 *
 * C++ handles all telemetry logic:
 * - Convert analytics events to telemetry payloads
 * - Queue and batch events
 * - Group by modality for production
 * - Serialize to JSON (environment-aware)
 * - Callback to platform SDK for HTTP calls
 *
 * Platform SDKs only need to:
 * - Provide device info
 * - Make HTTP calls when callback is invoked
 */

#ifndef RAC_TELEMETRY_MANAGER_H
#define RAC_TELEMETRY_MANAGER_H

#include "rac/core/rac_error.h"
#include "rac/core/rac_types.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/network/rac_environment.h"
#include "rac/infrastructure/telemetry/rac_telemetry_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// =============================================================================
// TELEMETRY MANAGER
// =============================================================================

/**
 * @brief Opaque telemetry manager handle
 */
typedef struct rac_telemetry_manager rac_telemetry_manager_t;

/**
 * @brief HTTP request callback from C++ to platform SDK
 *
 * C++ builds the JSON and determines the endpoint.
 * Platform SDK just makes the HTTP call.
 *
 * @param user_data User data provided at registration
 * @param endpoint The API endpoint path (e.g., "/api/v1/sdk/telemetry")
 * @param json_body The JSON request body (null-terminated string)
 * @param json_length Length of JSON body
 * @param requires_auth RAC_TRUE when the app has an account. Without an access token such a batch
 *                      must not be sent: report a failure, and it is sent again later. A backend
 *                      that accepts telemetry without a token would count it as anonymous.
 */
typedef void (*rac_telemetry_http_callback_t)(void* user_data, const char* endpoint,
                                              const char* json_body, size_t json_length,
                                              rac_bool_t requires_auth);

/**
 * @brief HTTP response callback from platform SDK to C++
 *
 * For a platform that makes the HTTP call inside the callback: the outcome goes
 * to the batch of that callback. Called anywhere else, it goes to the oldest
 * batch still open, which is only right when batches finish in the order they
 * were sent. A platform that sends in the background must use
 * rac_telemetry_manager_http_complete_batch().
 *
 * @param manager The telemetry manager
 * @param success Whether HTTP call succeeded
 * @param response_json Response JSON (can be NULL on failure)
 * @param error_message Error message if failed (can be NULL)
 */
RAC_API void rac_telemetry_manager_http_complete(rac_telemetry_manager_t* manager,
                                                 rac_bool_t success, const char* response_json,
                                                 const char* error_message);

/**
 * @brief Id of the batch the core just handed to the calling thread.
 *
 * Read it inside rac_telemetry_http_callback_t, or right after
 * rac_telemetry_manager_poll_http_request() returned a request, and pass it to
 * rac_telemetry_manager_http_complete_batch().
 *
 * @return The batch id, or 0 when this thread was not handed a batch
 */
RAC_API uint32_t rac_telemetry_current_batch_id(void);

/**
 * @brief Report the outcome of one batch, in any order and from any thread
 *
 * The core sends a failed batch again with backoff. An id that is no longer
 * open is ignored, and so is 0.
 *
 * @param manager The telemetry manager
 * @param batch_id Id from rac_telemetry_current_batch_id()
 * @param success Whether HTTP call succeeded
 * @param error_message Error message if failed (can be NULL)
 */
RAC_API void rac_telemetry_manager_http_complete_batch(rac_telemetry_manager_t* manager,
                                                       uint32_t batch_id, rac_bool_t success,
                                                       const char* error_message);

/**
 * @brief Counts the starts of the SDK with another account than the one before
 */
RAC_API uint32_t rac_telemetry_current_run(void);

/**
 * @brief The rac_telemetry_current_run() that the batch of rac_telemetry_current_batch_id() is from
 *
 * Read it where you read the id, on the same thread, and keep it with the batch.
 *
 * The app can start the SDK with another account while a batch is on its way to
 * the platform. Read the backend URL, the API key and the access token first, and
 * then compare the run of the batch with rac_telemetry_current_run(). When they are
 * the same, all of it is from one account. Otherwise do not send, and report a failure.
 *
 * @return The run of the batch; without meaning when this thread was not handed one
 */
RAC_API uint32_t rac_telemetry_current_batch_run(void);

// =============================================================================
// LIFECYCLE
// =============================================================================

/**
 * @brief Create telemetry manager
 *
 * @param env SDK environment (determines endpoint and encoding)
 * @param device_id Persistent device UUID (from Keychain)
 * @param platform Platform string ("ios", "android", etc.)
 * @param sdk_version SDK version string
 * @return Manager handle or NULL on failure
 */
RAC_API rac_telemetry_manager_t* rac_telemetry_manager_create(rac_environment_t env,
                                                              const char* device_id,
                                                              const char* platform,
                                                              const char* sdk_version);

/**
 * @brief Destroy telemetry manager
 */
RAC_API void rac_telemetry_manager_destroy(rac_telemetry_manager_t* manager);

/**
 * @brief Set device info for telemetry payloads
 *
 * Call this after creating the manager to set device details.
 */
RAC_API void rac_telemetry_manager_set_device_info(rac_telemetry_manager_t* manager,
                                                   const char* device_model,
                                                   const char* os_version);

/**
 * @brief Register HTTP callback
 *
 * Platform SDK must register this to receive HTTP requests.
 */
RAC_API void rac_telemetry_manager_set_http_callback(rac_telemetry_manager_t* manager,
                                                     rac_telemetry_http_callback_t callback,
                                                     void* user_data);

// =============================================================================
// EVENT TRACKING
// =============================================================================

/**
 * @brief Track a telemetry payload directly
 *
 * Queues the payload for batching and sending. RAC_ERROR_INVALID_ARGUMENT when
 * its event_type is NULL or empty.
 */
RAC_API rac_result_t rac_telemetry_manager_track(rac_telemetry_manager_t* manager,
                                                 const rac_telemetry_payload_t* payload);

/**
 * @brief Track from a serialized canonical runanywhere.v1.SDKEvent.
 *
 * Parses the SDKEvent bytes, extracts every telemetry metric per oneof case
 * + envelope (component/category/session_id/error), builds the telemetry
 * payload and queues it (completion events trigger an immediate flush). This is
 * the canonical telemetry ingestion path fed by the destination router. Proto-
 * free C ABI so this header stays C-includable.
 */
RAC_API rac_result_t rac_telemetry_manager_track_proto(rac_telemetry_manager_t* manager,
                                                       const uint8_t* sdk_event_bytes, size_t len);

/**
 * @brief Flush queued events immediately
 *
 * Sends all queued events to the backend.
 */
RAC_API rac_result_t rac_telemetry_manager_flush(rac_telemetry_manager_t* manager);

// =============================================================================
// ISOLATE-SAFE HTTP DELIVERY (poll-queue)
// =============================================================================

/**
 * @brief Wake-up callback signalling that HTTP request(s) are queued.
 *
 * Carries no request data, so it is safe to invoke from any thread/isolate
 * (Dart FFI synchronous callbacks are isolate-bound; this lets Flutter register
 * a cross-isolate `NativeCallable.listener`). On wake-up the platform drains the
 * queue via rac_telemetry_manager_poll_http_request(). SDKs that can invoke a
 * data-carrying callback from any thread (JNI, C function pointer) keep using
 * rac_telemetry_manager_set_http_callback() instead.
 */
typedef void (*rac_telemetry_http_wakeup_callback_t)(void* user_data);

/**
 * @brief Register the wake-up callback (selects poll-queue HTTP delivery).
 *
 * When set, flush enqueues each request and invokes [callback] instead of the
 * data-carrying rac_telemetry_http_callback_t.
 */
RAC_API void rac_telemetry_manager_set_http_wakeup(rac_telemetry_manager_t* manager,
                                                   rac_telemetry_http_wakeup_callback_t callback,
                                                   void* user_data);

/**
 * @brief Pop the next queued HTTP request into [out] (owned; free with
 * rac_proto_buffer_free).
 *
 * Framing: [u8 requires_auth][u32 LE endpoint_len][endpoint utf8][json utf8].
 * Returns RAC_ERROR_NOT_FOUND when the queue is empty.
 */
RAC_API rac_result_t rac_telemetry_manager_poll_http_request(rac_telemetry_manager_t* manager,
                                                             rac_proto_buffer_t* out);

// =============================================================================
// JSON SERIALIZATION
// =============================================================================

/**
 * @brief Serialize telemetry payload to JSON
 *
 * @param payload The payload to serialize
 * @param env Environment (affects field names and which fields to include)
 * @param out_json Output: JSON string (caller must free with rac_free)
 * @param out_length Output: Length of JSON string
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_telemetry_manager_payload_to_json(const rac_telemetry_payload_t* payload,
                                                           rac_environment_t env, char** out_json,
                                                           size_t* out_length);

/**
 * @brief Serialize batch request to JSON
 *
 * @param request The batch request
 * @param env Environment
 * @param out_json Output: JSON string (caller must free with rac_free)
 * @param out_length Output: Length of JSON string
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t
rac_telemetry_manager_batch_to_json(const rac_telemetry_batch_request_t* request,
                                    rac_environment_t env, char** out_json, size_t* out_length);

/**
 * @brief Parse batch response from JSON
 *
 * @param json JSON response string
 * @param out_response Output: Parsed response (caller must free)
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_telemetry_manager_parse_response(
    const char* json, rac_telemetry_batch_response_t* out_response);

// =============================================================================
// DEVICE REGISTRATION
// =============================================================================

/**
 * @brief Serialize device registration request to JSON
 *
 * @param request The registration request
 * @param env Environment
 * @param out_json Output: JSON string (caller must free with rac_free)
 * @param out_length Output: Length of JSON string
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t
rac_device_registration_to_json(const rac_device_registration_request_t* request,
                                rac_environment_t env, char** out_json, size_t* out_length);

/**
 * @brief Get device registration endpoint for environment
 *
 * @param env Environment
 * @return Endpoint path string (static, do not free)
 */
RAC_API const char* rac_device_registration_endpoint(rac_environment_t env);

#ifdef __cplusplus
}
#endif

#endif  // RAC_TELEMETRY_MANAGER_H

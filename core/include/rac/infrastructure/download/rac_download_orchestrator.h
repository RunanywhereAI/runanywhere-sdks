/**
 * @file rac_download_orchestrator.h
 * @brief Download Orchestrator - High-Level Model Download Lifecycle Management
 *
 * Consolidates download business logic from all platform SDKs into C++.
 * Handles the full download lifecycle: path resolution, extraction detection,
 * HTTP download (via platform-registered transport), post-download extraction,
 * model path finding, registry updates, and archive cleanup.
 *
 * HTTP transport is registered by each SDK via rac_http_transport_register().
 * This layer exposes the proto-byte download workflow ABI; each SDK invokes:
 *   1. rac_download_plan_proto() to validate the model + plan files
 *   2. rac_download_start_proto() to launch the worker
 *   3. rac_download_cancel_proto / _resume_proto / _progress_poll_proto /
 *      _cleanup_terminal_tasks_proto for lifecycle management
 *
 * Depends on:
 *  - rac_http_transport.h (SDK-registered HTTP transport)
 *  - rac_extraction.h (rac_extract_archive_native for archive extraction)
 *  - rac_model_paths.h (destination path resolution)
 *  - rac_model_types.h (model types, archive types, frameworks)
 */

#ifndef RAC_DOWNLOAD_ORCHESTRATOR_H
#define RAC_DOWNLOAD_ORCHESTRATOR_H

#include <stddef.h>
#include <stdint.h>

#include "rac/core/rac_error.h"
#include "rac/core/rac_types.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/model_management/rac_model_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// =============================================================================
// PROTO-BYTE DOWNLOAD WORKFLOW ABI
// =============================================================================

/**
 * @brief Callback for proto-encoded runanywhere.v1.DownloadProgress updates.
 *
 * Implementation keeps the last N emitted buffers alive in a ring slot, so
 * async SDK bindings (Flutter Dart `NativeCallable.listener`, React Native
 * NitroModules) may safely copy out the bytes after the synchronous invocation
 * returns. Callers should still copy the payload as soon as possible; the slot
 * is recycled after 32 further emissions.
 *
 * The callback runs while the process-wide progress sink is locked. From inside
 * it, callers may use the download API (for example rac_download_start_proto or
 * rac_download_cancel_proto); progress those calls emit synchronously is queued
 * and delivered after the current callback returns. Cancelling a running task
 * from inside the callback is accepted without waiting for the worker to stop;
 * the response reports was_running=true and partial_bytes_preserved (true only
 * when delete_partial_bytes is false and recorded partial bytes exist), with
 * partial_bytes_deleted=0 because deletion is deferred. The worker finishes
 * cancelling (including any requested partial deletion) after the callback
 * returns. Do not call
 * rac_download_set_progress_proto_callback from inside the callback: it returns
 * RAC_ERROR_INVALID_STATE without changing the registration. The callback
 * blocks progress delivery and callback changes on other threads while it runs,
 * so keep it short.
 */
typedef void (*rac_download_proto_progress_callback_fn)(const uint8_t* proto_bytes,
                                                        size_t proto_size, void* user_data);

/**
 * @brief Register a process-wide DownloadProgress proto callback.
 *
 * Pass NULL to clear. HTTP transport still comes from rac_http_transport_register();
 * this callback only observes C++-owned workflow state.
 *
 * Clearing waits for an in-flight callback running on another thread before
 * returning, so no callback runs after this returns. Calling this from inside
 * the progress callback returns RAC_ERROR_INVALID_STATE.
 */
RAC_API rac_result_t rac_download_set_progress_proto_callback(
    rac_download_proto_progress_callback_fn callback, void* user_data);

/**
 * @brief Plan a download from serialized runanywhere.v1.DownloadPlanRequest.
 *
 * On success, out_result contains serialized runanywhere.v1.DownloadPlanResult.
 * The caller must initialize/free out_result with rac_proto_buffer_* helpers.
 */
RAC_API rac_result_t rac_download_plan_proto(const uint8_t* request_bytes, size_t request_size,
                                             rac_proto_buffer_t* out_result);

/**
 * @brief Start an asynchronous download from serialized DownloadStartRequest.
 *
 * On success, out_result contains serialized runanywhere.v1.DownloadStartResult.
 * A platform HTTP adapter must already be registered.
 */
RAC_API rac_result_t rac_download_start_proto(const uint8_t* request_bytes, size_t request_size,
                                              rac_proto_buffer_t* out_result);

/**
 * @brief Cancel a running or remembered download from serialized DownloadCancelRequest.
 *
 * On success, out_result contains serialized runanywhere.v1.DownloadCancelResult.
 */
RAC_API rac_result_t rac_download_cancel_proto(const uint8_t* request_bytes, size_t request_size,
                                               rac_proto_buffer_t* out_result);

/**
 * @brief Resume a cancelled/failed download from serialized DownloadResumeRequest.
 *
 * On success, out_result contains serialized runanywhere.v1.DownloadResumeResult.
 * Resume reuses the original plan stored by rac_download_start_proto().
 */
RAC_API rac_result_t rac_download_resume_proto(const uint8_t* request_bytes, size_t request_size,
                                               rac_proto_buffer_t* out_result);

/**
 * @brief Poll the latest progress from serialized DownloadSubscribeRequest.
 *
 * On success, out_result contains serialized runanywhere.v1.DownloadProgress.
 */
RAC_API rac_result_t rac_download_progress_poll_proto(const uint8_t* request_bytes,
                                                      size_t request_size,
                                                      rac_proto_buffer_t* out_result);

/**
 * @brief Purge proto download tasks that are already in a terminal state
 *        (COMPLETED, FAILED, or CANCELLED) from the orchestrator's task map.
 *
 * The proto workflow keeps a `proto_state().tasks` entry alive for each
 * started download so cancel / resume / progress_poll can find the task by
 * id / model_id / resume_token even after the worker thread exits. Without
 * periodic cleanup the map grows unbounded for every successful or
 * cancelled download in the process lifetime. SDK callers should invoke
 * this once a download terminates (e.g. after the final progress event has
 * been delivered to the consumer) to release the proto task slot.
 *
 * The call is idempotent and threadsafe; it skips tasks that are still
 * running (state ∈ PENDING / RESUMING / DOWNLOADING / EXTRACTING).
 *
 * @param out_purged_count Optional output: number of tasks erased.
 *                         Pass NULL if the count is not needed.
 * @return RAC_SUCCESS on success.
 */
RAC_API rac_result_t rac_download_cleanup_terminal_tasks_proto(size_t* out_purged_count);

// =============================================================================
// POST-EXTRACTION MODEL PATH FINDING
// =============================================================================

/**
 * @brief Find the actual model path after extraction.
 *
 * Consolidates duplicated Swift/Kotlin logic for scanning extracted directories:
 *  - Finds .gguf, .onnx, .ort, .bin files
 *  - Handles nested directories (e.g., sherpa-onnx archives with subdirectory)
 *  - Handles single-file-nested pattern (model file inside one subdirectory)
 *  - Returns the directory itself for directory-based models (ONNX)
 *
 * Uses POSIX opendir/readdir for cross-platform compatibility (iOS/Android/Linux/macOS).
 *
 * @param extracted_dir Directory where archive was extracted
 * @param structure Archive structure hint (SINGLE_FILE_NESTED, NESTED_DIRECTORY, etc.)
 * @param framework Inference framework (used to determine if directory-based)
 * @param format Model format (used to determine expected file extensions)
 * @param out_path Output buffer for the found model path
 * @param path_size Size of output buffer
 * @return RAC_SUCCESS if model path found, RAC_ERROR_NOT_FOUND if no model file found
 */
RAC_API rac_result_t rac_find_model_path_after_extraction(const char* extracted_dir,
                                                          rac_archive_structure_t structure,
                                                          rac_inference_framework_t framework,
                                                          rac_model_format_t format, char* out_path,
                                                          size_t path_size);

// =============================================================================
// UTILITY FUNCTIONS
// =============================================================================

/**
 * @brief Compute the download destination path for a model.
 *
 * If extraction is needed: returns a temp path in the downloads directory.
 * If no extraction: returns the final model folder path.
 *
 * @param model_id Model identifier
 * @param download_url URL to download (used for archive detection and extension)
 * @param framework Inference framework
 * @param format Model format
 * @param out_path Output buffer for destination path
 * @param path_size Size of output buffer
 * @param out_needs_extraction Output: RAC_TRUE if download needs extraction
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_download_compute_destination(
    const char* model_id, const char* download_url, rac_inference_framework_t framework,
    rac_model_format_t format, char* out_path, size_t path_size, rac_bool_t* out_needs_extraction);

/**
 * @brief Check if a download URL requires extraction.
 *
 * Convenience wrapper around rac_archive_type_from_path().
 *
 * @param download_url URL to check
 * @return RAC_TRUE if URL points to an archive that needs extraction
 */
RAC_API rac_bool_t rac_download_requires_extraction(const char* download_url);

/**
 * @brief Canonical download completion percent for UI / SDK events.
 *
 * Prefer DownloadProgress.overall_progress (0.0..1.0) whenever it is finite
 * and in range — commons already accounts for multi-file plans. Fall back to
 * the byte ratio only when overall_progress is unusable (NaN / out of range).
 * Never invent a percent when both inputs are unknown; returns 0.
 *
 * Result is clamped to [0, 100]. Platforms must not re-derive this with an
 * inverted preference (bytes-first) or a local bytes_downloaded/total_bytes
 * division when overall_progress is present.
 */
RAC_API int32_t rac_download_progress_percent(float overall_progress, int64_t bytes_downloaded,
                                              int64_t total_bytes);

#ifdef __cplusplus
}
#endif

#endif /* RAC_DOWNLOAD_ORCHESTRATOR_H */

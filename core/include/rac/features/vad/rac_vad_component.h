/**
 * @file rac_vad_component.h
 * @brief RunAnywhere Commons - VAD Capability Component
 *
 * C port of Swift's VADCapability.swift from:
 * Sources/RunAnywhere/Features/VAD/VADCapability.swift
 *
 * Actor-based VAD capability that owns model lifecycle and voice detection.
 * Uses lifecycle manager for unified lifecycle + analytics handling.
 *
 * Classification (see docs/CPP_PROTO_OWNERSHIP.md):
 *   - Proto-byte APIs (rac_vad_component_configure_proto,
 *     rac_vad_component_process_proto,
 *     rac_vad_component_get_statistics_proto,
 *     rac_vad_component_set_activity_proto_callback):
 *     `SDK-facing default` over runanywhere.v1.VADConfiguration /
 *     VADOptions / VADResult / VADStatistics / VADStreamEvent bytes.
 *   - Struct APIs (rac_vad_component_create, configure, initialize,
 *     cleanup, set_activity_callback, set_audio_callback, start, stop,
 *     reset, process, is_speech_active, get/set_energy_threshold,
 *     load_model, unload, get_state, get_metrics, get_statistics,
 *     destroy): `delete after SDK migration` for SDK callers — use
 *     proto-byte APIs.
 */

#ifndef RAC_VAD_COMPONENT_H
#define RAC_VAD_COMPONENT_H

#include "rac/core/capabilities/rac_lifecycle.h"
#include "rac/core/rac_error.h"
#include "rac/features/vad/rac_vad_types.h"
#include "rac/foundation/rac_proto_buffer.h"

#ifdef __cplusplus
extern "C" {
#endif

// NOTE: rac_vad_config_t is defined in rac_vad_types.h (included above)

// =============================================================================
// VAD COMPONENT API - Mirrors Swift's VADCapability
// =============================================================================

/**
 * @brief Create a VAD capability component
 *
 * @param out_handle Output: Handle to the component
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_create(rac_handle_t* out_handle);

/**
 * @brief Configure the VAD component
 *
 * @param handle Component handle
 * @param config Configuration
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_configure(rac_handle_t handle,
                                                 const rac_vad_config_t* config);

/**
 * @brief Check if VAD is initialized
 *
 * @param handle Component handle
 * @return RAC_TRUE if initialized, RAC_FALSE otherwise
 */
RAC_API rac_bool_t rac_vad_component_is_initialized(rac_handle_t handle);

/**
 * @brief Initialize the VAD
 *
 * @param handle Component handle
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_initialize(rac_handle_t handle);

/**
 * @brief Cleanup and reset the component
 *
 * @param handle Component handle
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_cleanup(rac_handle_t handle);

/**
 * @brief Set the low-level raw speech activity callback.
 *
 * This remains the internal/native callback path. SDK-facing generated-proto
 * callers should use rac_vad_component_set_activity_proto_callback so commons
 * emits runanywhere.v1.VADStreamEvent envelopes.
 *
 * @param handle Component handle
 * @param callback Activity callback
 * @param user_data User context passed to callback
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_set_activity_callback(rac_handle_t handle,
                                                             rac_vad_activity_callback_fn callback,
                                                             void* user_data);

/**
 * @brief Set audio buffer callback
 *
 * @param handle Component handle
 * @param callback Audio buffer callback
 * @param user_data User context passed to callback
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_set_audio_callback(rac_handle_t handle,
                                                          rac_vad_audio_callback_fn callback,
                                                          void* user_data);

/**
 * @brief Start VAD processing
 *
 * @param handle Component handle
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_start(rac_handle_t handle);

/**
 * @brief Stop VAD processing
 *
 * @param handle Component handle
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_stop(rac_handle_t handle);

/**
 * @brief Reset VAD state
 *
 * @param handle Component handle
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_reset(rac_handle_t handle);

/**
 * @brief Process audio samples
 *
 * @param handle Component handle
 * @param samples Float audio samples (PCM)
 * @param num_samples Number of samples
 * @param out_is_speech Output: Whether speech is detected
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_process(rac_handle_t handle, const float* samples,
                                               size_t num_samples, rac_bool_t* out_is_speech);

/**
 * @brief Get current speech activity state
 *
 * @param handle Component handle
 * @return RAC_TRUE if speech is active, RAC_FALSE otherwise
 */
RAC_API rac_bool_t rac_vad_component_is_speech_active(rac_handle_t handle);

/**
 * @brief Get the active detector threshold
 *
 * @param handle Component handle
 * @return Current energy threshold
 */
RAC_API float rac_vad_component_get_energy_threshold(rac_handle_t handle);

/**
 * @brief Set the active detector threshold
 *
 * Routes to the loaded model backend when present; otherwise configures the
 * built-in energy detector.
 *
 * @param handle Component handle
 * @param threshold New threshold (0.0 to 1.0)
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_set_energy_threshold(rac_handle_t handle, float threshold);

/**
 * @brief Load a VAD model via the service registry.
 *
 * Queries the service registry for a VAD provider that can handle the model
 * (e.g., ONNX backend for Silero VAD). When a model is loaded, process()
 * dispatches through the model service instead of the built-in energy VAD.
 *
 * @param handle Component handle
 * @param model_path Path to the model files
 * @param model_id Model identifier
 * @param model_name Human-readable model name
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_load_model(rac_handle_t handle, const char* model_path,
                                                  const char* model_id, const char* model_name);

/**
 * @brief Check if a VAD model is loaded
 *
 * @param handle Component handle
 * @return RAC_TRUE if a model is loaded, RAC_FALSE otherwise
 */
RAC_API rac_bool_t rac_vad_component_is_loaded(rac_handle_t handle);

/**
 * @brief Unload the current VAD model
 *
 * Reverts to built-in energy-based VAD for processing.
 *
 * @param handle Component handle
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_unload(rac_handle_t handle);

/**
 * @brief Get lifecycle state
 *
 * @param handle Component handle
 * @return Current lifecycle state
 */
RAC_API rac_lifecycle_state_t rac_vad_component_get_state(rac_handle_t handle);

/**
 * @brief Get lifecycle metrics
 *
 * @param handle Component handle
 * @param out_metrics Output: Lifecycle metrics
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_get_metrics(rac_handle_t handle,
                                                   rac_lifecycle_metrics_t* out_metrics);

/**
 * @brief Destroy the VAD component
 *
 * A call from inside an activity or raw audio callback is ignored and leaves
 * the component valid. Call rac_vad_component_destroy again from another
 * thread after the callback returns.
 *
 * @param handle Component handle
 */
RAC_API void rac_vad_component_destroy(rac_handle_t handle);

/**
 * @brief Get running VAD statistics (ambient level, recent average, recent max).
 *
 * Reads live statistics from the VAD's internal energy buffer.  Only the
 * energy-based VAD path populates these values — when a model-based VAD
 * (e.g. Silero ONNX) is loaded the function returns RAC_SUCCESS with
 * zeroes for all three outputs so callers don't need to special-case.
 *
 * @param handle           Component handle
 * @param ambient_level_out   Output: ambient noise level from calibration
 * @param recent_avg_out      Output: recent average energy across frames
 * @param recent_max_out      Output: recent maximum energy across frames
 * @return RAC_SUCCESS or error code
 */
RAC_API rac_result_t rac_vad_component_get_statistics(rac_handle_t handle, float* ambient_level_out,
                                                      float* recent_avg_out, float* recent_max_out);

// =============================================================================
// GENERATED-PROTO C ABI
// =============================================================================

/**
 * @brief Callback fired for serialized runanywhere.v1.VADStreamEvent bytes.
 *
 * The byte buffer is valid only for the duration of the callback.
 */
typedef void (*rac_vad_proto_stream_event_callback_fn)(const uint8_t* event_proto_bytes,
                                                       size_t event_proto_size, void* user_data);

/**
 * @brief Configure VAD from serialized runanywhere.v1.VADConfiguration bytes.
 */
RAC_API rac_result_t rac_vad_component_configure_proto(rac_handle_t handle,
                                                       const uint8_t* config_proto_bytes,
                                                       size_t config_proto_size);

/**
 * @brief Process one serialized runanywhere.v1.VADProcessRequest (inline audio
 *        in request.audio).
 *
 * Returns serialized runanywhere.v1.VADResult bytes in out_result.
 */
RAC_API rac_result_t rac_vad_component_process_proto(rac_handle_t handle,
                                                     const uint8_t* request_proto_bytes,
                                                     size_t request_proto_size,
                                                     rac_proto_buffer_t* out_result);

/**
 * @brief Read VAD statistics as serialized runanywhere.v1.VADStatistics bytes.
 */
RAC_API rac_result_t rac_vad_component_get_statistics_proto(rac_handle_t handle,
                                                            rac_proto_buffer_t* out_result);

/**
 * @brief Register a speech activity callback that receives generated VADStreamEvent bytes.
 */
RAC_API rac_result_t rac_vad_component_set_activity_proto_callback(
    rac_handle_t handle, rac_vad_proto_stream_event_callback_fn callback, void* user_data);

#ifdef __cplusplus
}
#endif

#endif /* RAC_VAD_COMPONENT_H */

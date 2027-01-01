/**
 * @file rac_mlx.h
 * @brief MLX engine callback bridge.
 *
 * The `mlx` engine is registered in commons as a normal plugin, but the model
 * execution lives in Swift through mlx-swift-lm. Hosts that link the optional
 * Swift MLX runtime call rac_mlx_set_callbacks() before registering the engine.
 */

#ifndef RAC_BACKENDS_RAC_MLX_H
#define RAC_BACKENDS_RAC_MLX_H

#include <stddef.h>
#include <stdint.h>

#if __has_include("../features/decision/rac_decision_service.h")
#include "../core/rac_error.h"
#include "../core/rac_types.h"
#include "../features/decision/rac_decision_service.h"
#include "../features/diarization/rac_diarization_service.h"
#include "../features/embeddings/rac_embeddings_service.h"
#include "../features/llm/rac_llm_service.h"
#include "../features/stt/rac_stt_service.h"
#include "../features/tts/rac_tts_service.h"
#include "../features/vlm/rac_vlm_service.h"
#elif __has_include("rac/core/rac_error.h")
#include "rac/core/rac_error.h"
#include "rac/core/rac_types.h"
#include "rac/features/decision/rac_decision_service.h"
#include "rac/features/diarization/rac_diarization_service.h"
#include "rac/features/embeddings/rac_embeddings_service.h"
#include "rac/features/llm/rac_llm_service.h"
#include "rac/features/stt/rac_stt_service.h"
#include "rac/features/tts/rac_tts_service.h"
#include "rac/features/vlm/rac_vlm_service.h"
#else
#include "rac_decision_service.h"
#include "rac_diarization_service.h"
#include "rac_embeddings_service.h"
#include "rac_error.h"
#include "rac_llm_service.h"
#include "rac_stt_service.h"
#include "rac_tts_service.h"
#include "rac_types.h"
#include "rac_vlm_service.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * MLX session kinds mirror runanywhere.v1.SDKComponent wire values from
 * idl/sdk_events.proto. Keep new values in IDL/codegen first, then reflect
 * them here for the C ABI shim.
 */
typedef int32_t rac_mlx_session_kind_t;

#define RAC_MLX_SESSION_KIND_STT 1
#define RAC_MLX_SESSION_KIND_TTS 2
#define RAC_MLX_SESSION_KIND_LLM 4
#define RAC_MLX_SESSION_KIND_VLM 5
#define RAC_MLX_SESSION_KIND_EMBEDDINGS 8
#define RAC_MLX_SESSION_KIND_DIARIZATION 11
#define RAC_MLX_SESSION_KIND_DECISION 15

typedef rac_result_t (*rac_mlx_create_fn)(rac_mlx_session_kind_t kind, const char* model_id,
                                          rac_handle_t* out_handle, void* user_data);

typedef rac_result_t (*rac_mlx_initialize_fn)(rac_handle_t handle, const char* model_path,
                                              void* user_data);

typedef rac_result_t (*rac_mlx_llm_generate_fn)(rac_handle_t handle, const char* prompt,
                                                const rac_llm_options_t* options,
                                                rac_llm_result_t* out_result, void* user_data);

typedef rac_result_t (*rac_mlx_llm_generate_stream_fn)(rac_handle_t handle, const char* prompt,
                                                       const rac_llm_options_t* options,
                                                       rac_llm_stream_callback_fn callback,
                                                       void* callback_user_data, void* user_data);

typedef rac_result_t (*rac_mlx_llm_generate_chat_stream_fn)(
    rac_handle_t handle, const uint8_t* request_proto_bytes, size_t request_proto_size,
    rac_llm_stream_callback_fn callback, void* callback_user_data, void* user_data);

typedef rac_result_t (*rac_mlx_context_length_fn)(rac_handle_t handle,
                                                  int32_t* out_context_length,
                                                  void* user_data);

typedef rac_result_t (*rac_mlx_decision_fn)(rac_handle_t handle, const char* state,
                                            const rac_decision_question_t* questions,
                                            size_t question_count,
                                            const rac_decision_options_t* options,
                                            rac_decision_result_t* out_result, void* user_data);

typedef rac_result_t (*rac_mlx_vlm_process_fn)(rac_handle_t handle, const rac_vlm_image_t* image,
                                               const char* prompt, const rac_vlm_options_t* options,
                                               rac_vlm_result_t* out_result, void* user_data);

typedef rac_result_t (*rac_mlx_vlm_process_stream_fn)(rac_handle_t handle,
                                                      const rac_vlm_image_t* image,
                                                      const char* prompt,
                                                      const rac_vlm_options_t* options,
                                                      rac_vlm_stream_callback_fn callback,
                                                      void* callback_user_data, void* user_data);

typedef rac_result_t (*rac_mlx_embed_batch_fn)(rac_handle_t handle, const char* const* texts,
                                               size_t num_texts,
                                               const rac_embeddings_options_t* options,
                                               rac_embeddings_result_t* out_result,
                                               void* user_data);

typedef rac_result_t (*rac_mlx_embedding_info_fn)(rac_handle_t handle,
                                                  rac_embeddings_info_t* out_info, void* user_data);

typedef rac_result_t (*rac_mlx_stt_transcribe_fn)(rac_handle_t handle, const void* audio_data,
                                                  size_t audio_size,
                                                  const rac_stt_options_t* options,
                                                  rac_stt_result_t* out_result, void* user_data);

typedef rac_result_t (*rac_mlx_stt_transcribe_stream_fn)(rac_handle_t handle,
                                                         const void* audio_data, size_t audio_size,
                                                         const rac_stt_options_t* options,
                                                         rac_stt_stream_callback_t callback,
                                                         void* callback_user_data, void* user_data);

typedef rac_result_t (*rac_mlx_stt_info_fn)(rac_handle_t handle, rac_stt_info_t* out_info,
                                            void* user_data);

typedef rac_result_t (*rac_mlx_tts_synthesize_fn)(rac_handle_t handle, const char* text,
                                                  const rac_tts_options_t* options,
                                                  rac_tts_result_t* out_result, void* user_data);

typedef rac_result_t (*rac_mlx_tts_synthesize_stream_fn)(rac_handle_t handle, const char* text,
                                                         const rac_tts_options_t* options,
                                                         rac_tts_stream_callback_t callback,
                                                         void* callback_user_data, void* user_data);

typedef rac_result_t (*rac_mlx_tts_stop_fn)(rac_handle_t handle, void* user_data);
typedef rac_result_t (*rac_mlx_tts_info_fn)(rac_handle_t handle, rac_tts_info_t* out_info,
                                            void* user_data);

typedef rac_result_t (*rac_mlx_diarize_fn)(rac_handle_t handle, const float* samples,
                                           size_t sample_count,
                                           const rac_diarization_options_t* options,
                                           rac_diarization_result_t* out_result, void* user_data);

typedef rac_result_t (*rac_mlx_diarization_stream_create_fn)(
    rac_handle_t handle, const rac_diarization_options_t* options, rac_handle_t* out_stream_handle,
    void* user_data);

typedef rac_result_t (*rac_mlx_diarization_stream_feed_fn)(
    rac_handle_t handle, rac_handle_t stream_handle, const float* samples, size_t sample_count,
    rac_diarization_stream_callback_t callback, void* callback_user_data, void* user_data);

typedef rac_result_t (*rac_mlx_diarization_stream_destroy_fn)(rac_handle_t handle,
                                                              rac_handle_t stream_handle,
                                                              void* user_data);

typedef rac_result_t (*rac_mlx_cancel_fn)(rac_handle_t handle, void* user_data);
typedef rac_result_t (*rac_mlx_cleanup_fn)(rac_handle_t handle, void* user_data);
typedef void (*rac_mlx_destroy_fn)(rac_handle_t handle, void* user_data);

typedef struct rac_mlx_callbacks {
    uint32_t struct_size;
    rac_mlx_create_fn create;
    rac_mlx_initialize_fn initialize;
    rac_mlx_llm_generate_fn llm_generate;
    rac_mlx_llm_generate_stream_fn llm_generate_stream;
    rac_mlx_vlm_process_fn vlm_process;
    rac_mlx_vlm_process_stream_fn vlm_process_stream;
    rac_mlx_embed_batch_fn embed_batch;
    rac_mlx_embedding_info_fn embedding_info;
    rac_mlx_stt_transcribe_fn stt_transcribe;
    rac_mlx_stt_transcribe_stream_fn stt_transcribe_stream;
    rac_mlx_stt_info_fn stt_info;
    rac_mlx_tts_synthesize_fn tts_synthesize;
    rac_mlx_tts_synthesize_stream_fn tts_synthesize_stream;
    rac_mlx_tts_stop_fn tts_stop;
    rac_mlx_tts_info_fn tts_info;
    rac_mlx_diarize_fn diarize;
    rac_mlx_diarization_stream_create_fn diarization_stream_create;
    rac_mlx_diarization_stream_feed_fn diarization_stream_feed;
    rac_mlx_diarization_stream_destroy_fn diarization_stream_destroy;
    rac_mlx_cancel_fn cancel;
    rac_mlx_cleanup_fn cleanup;
    rac_mlx_destroy_fn destroy;
    void* user_data;

    /**
     * Structured LLM stream callback (optional). Appended for ABI compatibility;
     * rac_mlx_set_callbacks probes struct_size before reading this slot.
     */
    rac_mlx_llm_generate_chat_stream_fn llm_generate_chat_stream;

    /** Loaded model context from Swift's parsed config.json (optional). */
    rac_mlx_context_length_fn context_length;

    /**
     * Joint decision scoring (optional). Runs one forward pass over the encoded
     * request and fills `out_result` with one answer per question, in request
     * order. Swift knows which checkpoint is loaded, so it also sets
     * `prompt_format_version` (0 = none) and refuses a pin the model does not
     * serve with RAC_ERROR_NOT_SUPPORTED. An answer's `confidence` stays 0
     * unless the checkpoint has its own value; the engine then derives it.
     * Appended for ABI compatibility; rac_mlx_set_callbacks probes struct_size
     * before reading this slot.
     */
    rac_mlx_decision_fn decision;
} rac_mlx_callbacks_t;

#define RAC_MLX_CALLBACKS_LEGACY_SIZE \
    ((uint32_t)offsetof(rac_mlx_callbacks_t, llm_generate_chat_stream))

/**
 * Record true prompt/completion/cache counts for the active MLX stream on this
 * thread. cached_prompt_tokens is included in prompt_tokens. Called from Swift
 * after generateStream finishes; read by get_stream_token_counts. No-op when
 * no stream is active on the calling thread.
 */
RAC_API void rac_mlx_note_stream_token_counts(int32_t prompt_tokens, int32_t completion_tokens,
                                              int32_t cached_prompt_tokens);

RAC_API rac_result_t rac_mlx_set_callbacks(const rac_mlx_callbacks_t* callbacks);
RAC_API rac_bool_t rac_mlx_is_available(void);

RAC_API rac_result_t rac_backend_mlx_register(void);
RAC_API rac_result_t rac_backend_mlx_unregister(void);

#ifdef __cplusplus
}
#endif

#endif /* RAC_BACKENDS_RAC_MLX_H */

// RACommons is a static archive: the linker only takes the members something refers to, and
// drops functions it sees no reference to. A lookup by name is no reference, so an app without
// `-all_load` would miss them. This table is the reference, and it answers the lookup itself.
//
// NativeSymbolTableTests fails when Swift looks up a name that is not listed here.

#include "ra_native_symbols.h"

#include <stddef.h>
#include <string.h>

#include "rac/connect/rac_connect.h"
#include "rac/core/rac_model_lifecycle.h"
#include "rac/features/decision/rac_decision_component.h"
#include "rac/features/diarization/rac_diarization_service.h"
#include "rac/features/diarization/rac_diarization_stream.h"
#include "rac/features/diffusion/rac_diffusion_service.h"
#include "rac/features/embeddings/rac_embeddings_service.h"
#include "rac/features/embeddings/rac_embeddings_types.h"
#include "rac/features/embeddings/rac_image_embedding_service.h"
#include "rac/features/llm/rac_llm_service.h"
#include "rac/features/llm/rac_llm_structured_output.h"
#include "rac/features/llm/rac_tool_calling.h"
#include "rac/features/lora/rac_lora_service.h"
#include "rac/features/ocr/rac_ocr_service.h"
#include "rac/features/rag/rac_rag.h"
#include "rac/features/rerank/rac_rerank_component.h"
#include "rac/features/segmentation/rac_segmentation_service.h"
#include "rac/features/stt/rac_stt_service.h"
#include "rac/features/stt/rac_stt_stream.h"
#include "rac/features/tts/rac_tts_service.h"
#include "rac/features/tts/rac_tts_stream.h"
#include "rac/features/vad/rac_vad_component.h"
#include "rac/features/vad/rac_vad_service.h"
#include "rac/features/vlm/rac_vlm_service.h"
#include "rac/features/voice_agent/rac_voice_agent.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/download/rac_download_orchestrator.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/model_management/rac_model_compatibility.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"
#include "rac/infrastructure/model_management/rac_model_types.h"
#include "rac/infrastructure/storage/rac_storage_analyzer.h"
#include "rac/lifecycle/rac_sdk_init.h"
#include "rac/solutions/rac_solution.h"

#define RA_NATIVE_SYMBOLS(X) \
    X(rac_artifact_expected_files_proto) \
    X(rac_component_lifecycle_snapshot_proto) \
    X(rac_connect_client_create_hello_proto) \
    X(rac_connect_client_validate_host_proto) \
    X(rac_connect_get_platform_policy_proto) \
    X(rac_connect_host_accept_client_proto) \
    X(rac_connect_host_close_session_proto) \
    X(rac_connect_host_start_proto) \
    X(rac_connect_host_stop_proto) \
    X(rac_connect_host_validate_cancel_proto) \
    X(rac_connect_host_validate_invocation_proto) \
    X(rac_decision_component_create) \
    X(rac_decision_component_decide_proto) \
    X(rac_decision_component_destroy) \
    X(rac_decision_component_is_loaded) \
    X(rac_decision_component_load_model) \
    X(rac_decision_component_unload) \
    X(rac_diarization_diarize_lifecycle_proto) \
    X(rac_diarization_proto_quiesce) \
    X(rac_diarization_set_stream_proto_callback) \
    X(rac_diarization_stream_cancel_proto) \
    X(rac_diarization_stream_feed_audio_proto) \
    X(rac_diarization_stream_start_proto) \
    X(rac_diarization_stream_stop_proto) \
    X(rac_diarization_unset_stream_proto_callback) \
    X(rac_diffusion_generate_lifecycle_proto) \
    X(rac_download_cancel_proto) \
    X(rac_download_plan_proto) \
    X(rac_download_progress_poll_proto) \
    X(rac_download_set_progress_proto_callback) \
    X(rac_download_start_proto) \
    X(rac_embeddings_embed_batch_lifecycle_proto) \
    X(rac_embeddings_embed_batch_proto) \
    X(rac_embeddings_result_free) \
    X(rac_image_embedding_create) \
    X(rac_image_embedding_destroy) \
    X(rac_image_embedding_embed) \
    X(rac_image_embedding_initialize) \
    X(rac_llm_append_context_lifecycle) \
    X(rac_llm_cancel_proto) \
    X(rac_llm_clear_context_lifecycle) \
    X(rac_llm_generate_from_context_proto) \
    X(rac_llm_generate_proto) \
    X(rac_llm_generate_stream_proto) \
    X(rac_llm_inject_system_prompt_lifecycle) \
    X(rac_lora_apply_proto) \
    X(rac_lora_catalog_get_proto) \
    X(rac_lora_catalog_list_proto) \
    X(rac_lora_catalog_query_proto) \
    X(rac_lora_compatibility_proto) \
    X(rac_lora_list_proto) \
    X(rac_lora_register_proto) \
    X(rac_lora_remove_proto) \
    X(rac_lora_state_proto) \
    X(rac_model_compatibility_check_proto) \
    X(rac_model_info_make_proto) \
    X(rac_model_lifecycle_current_model_proto) \
    X(rac_model_lifecycle_load_proto) \
    X(rac_model_lifecycle_reset) \
    X(rac_model_lifecycle_unload_proto) \
    X(rac_model_registry_discover_proto) \
    X(rac_model_registry_get_proto) \
    X(rac_model_registry_import_proto) \
    X(rac_model_registry_list_downloaded_proto) \
    X(rac_model_registry_list_proto) \
    X(rac_model_registry_proto_free) \
    X(rac_model_registry_query_proto) \
    X(rac_model_registry_refresh_proto) \
    X(rac_model_registry_register_proto) \
    X(rac_model_registry_remove_proto) \
    X(rac_model_registry_update_proto) \
    X(rac_ocr_read_page_lifecycle_proto) \
    X(rac_proto_buffer_free) \
    X(rac_rag_cancel_proto) \
    X(rac_rag_clear_proto) \
    X(rac_rag_ingest_proto) \
    X(rac_rag_query_proto) \
    X(rac_rag_query_stream_proto) \
    X(rac_rag_search_proto) \
    X(rac_rag_session_create_proto) \
    X(rac_rag_session_destroy_proto) \
    X(rac_rag_stats_proto) \
    X(rac_register_model_from_url_proto) \
    X(rac_register_multi_file_model_proto) \
    X(rac_rerank_component_create) \
    X(rac_rerank_component_destroy) \
    X(rac_rerank_component_is_loaded) \
    X(rac_rerank_component_load_model) \
    X(rac_rerank_component_rerank_proto) \
    X(rac_rerank_component_unload) \
    X(rac_sdk_event_clear_queue) \
    X(rac_sdk_event_poll) \
    X(rac_sdk_event_publish_failure) \
    X(rac_sdk_event_publish_proto) \
    X(rac_sdk_event_quiesce) \
    X(rac_sdk_event_subscribe) \
    X(rac_sdk_event_unsubscribe) \
    X(rac_sdk_init_phase1_proto) \
    X(rac_sdk_init_phase2_proto) \
    X(rac_sdk_retry_http_proto) \
    X(rac_segmentation_segment_lifecycle_proto) \
    X(rac_solution_create_from_proto) \
    X(rac_solution_create_from_yaml) \
    X(rac_storage_analyzer_delete_proto) \
    X(rac_storage_analyzer_info_proto) \
    X(rac_structured_output_parse_proto) \
    X(rac_structured_output_prepare_prompt_proto) \
    X(rac_stt_set_stream_proto_callback) \
    X(rac_stt_state_lifecycle_proto) \
    X(rac_stt_stream_cancel_proto) \
    X(rac_stt_stream_feed_audio_proto) \
    X(rac_stt_stream_start_proto) \
    X(rac_stt_stream_stop_proto) \
    X(rac_stt_transcribe_lifecycle_proto) \
    X(rac_stt_transcribe_stream_lifecycle_proto) \
    X(rac_stt_unset_stream_proto_callback) \
    X(rac_tool_calling_run_loop_cancel_proto) \
    X(rac_tool_calling_run_loop_proto) \
    X(rac_tool_value_from_json_proto) \
    X(rac_tool_value_to_json_proto) \
    X(rac_tts_list_voices_lifecycle_proto) \
    X(rac_tts_set_stream_proto_callback) \
    X(rac_tts_state_lifecycle_proto) \
    X(rac_tts_stream_cancel_proto) \
    X(rac_tts_stream_start_proto) \
    X(rac_tts_stream_stop_proto) \
    X(rac_tts_synthesize_lifecycle_proto) \
    X(rac_tts_synthesize_stream_lifecycle_proto) \
    X(rac_tts_unset_stream_proto_callback) \
    X(rac_vad_component_configure_proto) \
    X(rac_vad_component_get_statistics_proto) \
    X(rac_vad_component_process_proto) \
    X(rac_vad_component_set_activity_proto_callback) \
    X(rac_vad_configure_lifecycle_proto) \
    X(rac_vad_process_lifecycle_proto) \
    X(rac_vad_reset_lifecycle_proto) \
    X(rac_vad_start_lifecycle_proto) \
    X(rac_vad_stop_lifecycle_proto) \
    X(rac_vlm_cancel_lifecycle_proto) \
    X(rac_vlm_generate_proto) \
    X(rac_vlm_stream_proto) \
    X(rac_voice_agent_component_states_proto) \
    X(rac_voice_agent_feed_audio_proto) \
    X(rac_voice_agent_initialize_proto) \
    X(rac_voice_agent_process_voice_turn_proto)

typedef void (*ra_native_function)(void);

typedef struct {
    const char* name;
    ra_native_function function;
} ra_native_symbol_entry;

#define RA_ENTRY(name) {#name, (ra_native_function)name},
static const ra_native_symbol_entry entries[] = {RA_NATIVE_SYMBOLS(RA_ENTRY)};
#undef RA_ENTRY

void* ra_native_symbol(const char* name) {
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        if (strcmp(entries[i].name, name) == 0) {
            return (void*)entries[i].function;
        }
    }
    return NULL;
}

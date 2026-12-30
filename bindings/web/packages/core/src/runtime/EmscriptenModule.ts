/**
 * EmscriptenModule.ts
 *
 * Typed surface over the Emscripten-compiled
 * RACommons modules so TypeScript call sites can use one validated shape
 * without redeclaring C ABI signatures.
 *
 * `CommonsModule` loads the core package's commons-only artifact. The
 * llama.cpp and ONNX packages load their own artifacts, then register the
 * module for only the capabilities they implement. This file owns that typed
 * capability registry; it does not contain a concrete backend loader.
 */

import { setBackendWorkersLogLevel } from './BackendWorkerHostRegistry.js';
import {
  clearLostWorkerModel,
  isModelLostWithBackendWorker,
} from './BackendWorkerModelOwnership.js';
import {
  clearAllRecordedModules,
  clearRecordedModulesForOwner,
  deleteRecordedModuleForModel,
  getRecordedModuleForModel,
  setRecordedModuleForModel,
} from './ModelLifecycleRecords.js';
import { DownloadAdapter } from '../Adapters/DownloadAdapter.js';
import { ModelLifecycleAdapter } from '../Adapters/ModelLifecycleAdapter.js';
import { ModelRegistryAdapter } from '../Adapters/ModelRegistryAdapter.js';
import { ModalityProtoAdapter } from '../Adapters/ModalityProtoAdapter.js';
import { SDKEventStreamAdapter } from '../Adapters/SDKEventStreamAdapter.js';
import { setCommonsLogLevelSink } from '../Foundation/SDKLogger.js';

/**
 * Minimal subset of the Emscripten Module object that this SDK uses.
 * Add exported-function signatures here as they're wired through the
 * TS surface.
 */
export interface EmscriptenRunanywhereModule {
  // =============================================================================
  // Exported C functions
  // =============================================================================
  // Must be listed in bindings/web/wasm/CMakeLists.txt
  // RAC_EXPORTED_FUNCTIONS to actually resolve at runtime.

  /**
   * `rac_result_t rac_voice_agent_set_proto_callback(
   *    rac_voice_agent_handle_t handle,
   *    rac_voice_agent_proto_event_callback_fn callback,  // function-table index
   *    void* user_data);`
   *
   * The `callback` argument is a function-table index obtained from
   * `addFunction(fn, 'viii')`. Pass 0 to clear the registration.
   */
  _rac_voice_agent_set_proto_callback(
    handle: number,
    callbackPtr: number,
    userData: number,
  ): number;

  /**
   * `rac_result_t rac_llm_set_stream_proto_callback(
   *    rac_handle_t handle,
   *    rac_llm_stream_proto_callback_fn callback,  // function-table index
   *    void* user_data);`
   *
   * `rac_result_t rac_llm_unset_stream_proto_callback(rac_handle_t handle);`
   *
   * Same function-table-index contract as the voice agent variant; the
   * callback signature is `void (*)(uint8_t*, size_t, void*)` which
   * encodes as `'viii'` when installed via `addFunction`.
   */
  _rac_llm_set_stream_proto_callback(
    handle: number,
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_llm_unset_stream_proto_callback(handle: number): number;

  // -----------------------------------------------------------------------------
  // Generated-proto modality ABI
  // -----------------------------------------------------------------------------
  _rac_llm_generate_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_llm_generate_stream_proto?(
    requestBytes: number,
    requestSize: number,
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_llm_cancel_proto?(outEvent: number): number;

  _rac_stt_component_transcribe_proto?(
    handle: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_stt_component_transcribe_stream_proto?(
    handle: number,
    requestBytes: number,
    requestSize: number,
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_stt_transcribe_lifecycle_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_stt_transcribe_stream_lifecycle_proto?(
    requestBytes: number,
    requestSize: number,
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_stt_state_lifecycle_proto?(outResult: number): number;

  _rac_tts_component_list_voices_proto?(
    handle: number,
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_tts_component_synthesize_proto?(
    handle: number,
    text: number,
    optionsBytes: number,
    optionsSize: number,
    outResult: number,
  ): number;
  _rac_tts_component_synthesize_stream_proto?(
    handle: number,
    text: number,
    optionsBytes: number,
    optionsSize: number,
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_tts_synthesize_lifecycle_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_tts_synthesize_stream_lifecycle_proto?(
    requestBytes: number,
    requestSize: number,
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_tts_stop_lifecycle_proto?(outResult: number): number;
  _rac_tts_list_voices_lifecycle_proto?(outResult: number): number;
  _rac_tts_state_lifecycle_proto?(outResult: number): number;

  _rac_vad_component_configure_proto?(
    handle: number,
    configBytes: number,
    configSize: number,
  ): number;
  _rac_vad_component_process_proto?(
    handle: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_vad_component_get_statistics_proto?(
    handle: number,
    outResult: number,
  ): number;
  _rac_vad_component_set_activity_proto_callback?(
    handle: number,
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_vad_process_lifecycle_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_vad_configure_lifecycle_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_vad_start_lifecycle_proto?(outResult: number): number;
  _rac_vad_stop_lifecycle_proto?(outResult: number): number;
  _rac_vad_reset_lifecycle_proto?(outResult: number): number;

  _rac_voice_agent_initialize_proto?(
    handle: number,
    configBytes: number,
    configSize: number,
    outComponentStates: number,
  ): number;
  _rac_voice_agent_component_states_proto?(
    handle: number,
    outComponentStates: number,
  ): number;
  _rac_voice_agent_process_voice_turn_proto?(
    handle: number,
    audioData: number,
    audioSize: number,
    outResult: number,
  ): number;
  _rac_voice_agent_feed_audio_proto?(
    handle: number,
    frameBytes: number,
    frameSize: number,
    outResult: number,
  ): number;
  _rac_voice_agent_component_destroy_proto?(handle: number): number;

  _rac_vlm_generate_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  /** Typed stream ABI: serialized VLMGenerationRequest in, VLMStreamEvent
   *  per callback. Lifecycle-owned model — no handle, no out-result. */
  _rac_vlm_stream_proto?(
    requestBytes: number,
    requestSize: number,
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_vlm_cancel_lifecycle_proto?(outEvent: number): number;

  _rac_embeddings_embed_batch_proto?(
    handle: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_embeddings_embed_batch_lifecycle_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_embeddings_norm?(vectorPtr: number, dimension: number, outNormPtr: number): number;
  _rac_embeddings_similarity?(
    lhsPtr: number,
    lhsDimension: number,
    rhsPtr: number,
    rhsDimension: number,
    outSimilarityPtr: number,
  ): number;

  _rac_segmentation_segment_lifecycle_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;

  _rac_diffusion_generate_lifecycle_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_diffusion_generate_proto?(
    handle: number,
    optionsBytes: number,
    optionsSize: number,
    outResult: number,
  ): number;
  _rac_diffusion_generate_with_progress_proto?(
    handle: number,
    optionsBytes: number,
    optionsSize: number,
    callbackPtr: number,
    userData: number,
    outResult: number,
  ): number;
  _rac_diffusion_cancel_proto?(handle: number): number;

  _rac_rag_session_create_proto?(
    configBytes: number,
    configSize: number,
    outSession: number,
  ): number;
  _rac_rag_session_destroy_proto?(session: number): void;
  _rac_rag_ingest_proto?(
    session: number,
    documentBytes: number,
    documentSize: number,
    outStats: number,
  ): number;
  _rac_rag_query_proto?(
    session: number,
    queryBytes: number,
    querySize: number,
    outResult: number,
  ): number;
  _rac_rag_search_proto?(
    session: number,
    requestBytes: number,
    requestSize: number,
    outResponse: number,
  ): number;
  _rac_rag_query_stream_proto?(
    session: number,
    queryBytes: number,
    querySize: number,
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_rag_clear_proto?(session: number, outStats: number): number;
  _rac_rag_stats_proto?(session: number, outStats: number): number;

  _rac_get_lora_registry?(): number;
  _rac_lora_register_proto?(
    registry: number,
    entryBytes: number,
    entrySize: number,
    outEntry: number,
  ): number;
  _rac_lora_catalog_list_proto?(
    registry: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_lora_catalog_query_proto?(
    registry: number,
    queryBytes: number,
    querySize: number,
    outResult: number,
  ): number;
  _rac_lora_catalog_get_proto?(
    registry: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_lora_catalog_mark_download_completed_proto?(
    registry: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_lora_compatibility_proto?(
    configBytes: number,
    configSize: number,
    outResult: number,
  ): number;
  _rac_lora_apply_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_lora_remove_proto?(
    requestBytes: number,
    requestSize: number,
    outState: number,
  ): number;
  _rac_lora_list_proto?(
    requestBytes: number,
    requestSize: number,
    outState: number,
  ): number;
  _rac_lora_state_proto?(
    requestBytes: number,
    requestSize: number,
    outState: number,
  ): number;

  _rac_structured_output_parse_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_tool_call_parse_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_tool_call_validate_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_tool_call_format_prompt_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  /**
   * ToolValue <-> JSON bridge — the recursive walk lives in commons so every
   * SDK shares one source of truth (Swift parity: ToolValueJSONABI,
   * ToolCallingTypes.swift). Request/response are serialized
   * `runanywhere.v1.ToolValueJSON` / `runanywhere.v1.ToolValue` protos.
   */
  _rac_tool_value_to_json_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_tool_value_from_json_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  /**
   * Session-based tool-calling ABI. The Web SDK uses these
   * (instead of the synchronous `_rac_tool_calling_run_loop_proto`) so that
   * TypeScript executors returning `Promise<ToolResult>` can be awaited
   * between commons-driven generate -> parse -> validate cycles.
   *
   * `_rac_tool_calling_session_create_proto(requestBytes, requestSize, eventCallbackPtr, eventUserData, handleCallbackPtr, handleUserData)`:
   *   callbackPtr is a function-table index obtained from `addFunction(fn, 'viii')`
   *   whose JS implementation receives `(eventBytesPtr, eventSize, userData)` and
   *   decodes a serialized `runanywhere.v1.ToolCallingSessionEvent`.
   *   handleCallbackPtr uses `addFunction(fn, 'vji')`; commons invokes it
   *   synchronously with the uint64 session handle before initial generation.
   */
  _rac_tool_calling_session_create_proto?(
    requestBytes: number,
    requestSize: number,
    callbackPtr: number,
    userData: number,
    handleCallbackPtr: number,
    handleUserData: number,
  ): number;
  /**
   * `_rac_tool_calling_session_step_with_result_proto(requestBytes, requestSize)`:
   *   Accepts a serialized `runanywhere.v1.ToolCallingSessionStepWithResultRequest`
   *   and resumes the run loop. WebGPU hosts must await it through Asyncify-aware
   *   `ccall`; any new events (further tool_call, final_result, or error) fire via
   *   the callback installed at session create before that call resolves.
   */
  _rac_tool_calling_session_step_with_result_proto?(
    requestBytes: number,
    requestSize: number,
  ): number;
  /**
   * `_rac_tool_calling_session_destroy_proto(sessionHandle)`:
   *   Tears down session state. Idempotent / safe to call after final_result.
   *   Used by the TS `generateWithTools` for both normal completion and abort.
   *   `sessionHandle` is the uint64 returned by session_create (matches
   *   `_rac_sdk_event_unsubscribe` — receives a bigint because every shipped
   *   Web artifact is linked with `-sWASM_BIGINT=1`.
   */
  _rac_tool_calling_session_destroy_proto?(
    sessionHandle: bigint,
  ): number;
  /**
   * `_rac_tool_calling_session_cancel_proto(sessionHandle)`:
   *   Latches a cancel-requested flag on the session and asks the in-flight
   *   LifecycleLlmRef to interrupt the underlying backend `ops->generate`.
   *   Distinct from `_rac_tool_calling_session_destroy_proto` — the host
   *   should still call destroy once the in-flight call has resolved. Safe
   *   to call from any context. Asyncify-backed calls yield to the browser
   *   event loop, so an AbortSignal callback can latch cancellation after the
   *   session handle is published; native inference workers may still run on
   *   their own execution backend.
   */
  _rac_tool_calling_session_cancel_proto?(
    sessionHandle: bigint,
  ): number;
  _rac_structured_output_prepare_prompt_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_structured_output_validate_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  /**
   * `rac_result_t rac_structured_output_schema_to_json_proto(
   *    const uint8_t* schema_bytes, size_t size, rac_proto_buffer_t* out);`
   *
   * Request: serialized `JSONSchema` bytes; result buffer carries the raw
   * UTF-8 JSON Schema text (NOT proto bytes). Backs the Web port of Swift's
   * `RAJSONSchema.jsonSchemaString` (StructuredOutputProto+Helpers.swift:38).
   */
  _rac_structured_output_schema_to_json_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;

  // -----------------------------------------------------------------------------
  // Model-path helpers
  // -----------------------------------------------------------------------------

  /**
   * `rac_result_t rac_inference_framework_from_proto(int32_t proto_value,
   *    rac_inference_framework_t* out);`
   *
   * Converts a proto enum integer (the JS `InferenceFramework` rawValue) to
   * the C `rac_inference_framework_t` enum value required by path helpers.
   * `outPtr` must point to a 4-byte malloc'd slot; read back with HEAP32.
   */
  _rac_inference_framework_from_proto?(protoValue: number, outPtr: number): number;

  /**
   * `const char* rac_framework_raw_value(rac_inference_framework_t framework);`
   *
   * Returns a statically-allocated C string with the directory-name component
   * used under `/opfs/RunAnywhere/Models/<dir>/<modelId>/` (e.g. "LlamaCpp",
   * "ONNX"). Returns "Unknown" for unrecognized values. The pointer is valid
   * for the lifetime of the WASM module; callers must NOT free it.
   */
  _rac_framework_raw_value?(frameworkCEnum: number): number;

  // -----------------------------------------------------------------------------
  // SDK initialization / auth state
  // -----------------------------------------------------------------------------
  _rac_sdk_init_phase1_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_sdk_init_phase2_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_sdk_retry_http_proto?(outResult: number): number;
  _rac_wasm_set_client_info?(
    sdkBinding: number,
    appIdentifier: number,
    appName: number,
    appVersion: number,
    appBuild: number,
    locale: number,
    timezone: number,
  ): void;
  _rac_auth_is_authenticated?(): number;
  _rac_auth_get_user_id?(): number;
  _rac_auth_get_organization_id?(): number;
  _rac_state_is_device_registered?(): number;
  _rac_device_manager_register_if_needed?(environment: number, buildTokenPtr: number): number;

  // -----------------------------------------------------------------------------
  // Solutions runtime — `rac/solutions/rac_solution.h`
  // -----------------------------------------------------------------------------
  // Backing the `RunAnywhere.solutions.run(...)` capability. `_create_from_proto`
  // takes a `(bytesPtr, bytesLen, outHandlePtr)` triple and populates the
  // out-pointer with an opaque handle on success; the lifecycle verbs operate
  // on that handle. The proto-byte path requires the WASM module to be built
  // with Protobuf support (`RAC_WASM_PROTOBUF=ON`), otherwise it returns
  // `RAC_ERROR_FEATURE_NOT_AVAILABLE`.

  /**
   * `rac_result_t rac_solution_create_from_proto(
   *    const void* proto_bytes, size_t len,
   *    rac_solution_handle_t* out_handle);`
   */
  _rac_solution_create_from_proto(
    bytesPtr: number,
    bytesLen: number,
    outHandlePtr: number,
  ): number;

  /** Parse YAML into a rac_solution_kind_t without creating a runner. */
  _rac_solution_classify_yaml(yamlPtr: number, outKindPtr: number): number;

  /**
   * `rac_result_t rac_solution_create_from_yaml(
   *    const char* yaml_text,
   *    rac_solution_handle_t* out_handle);`
   */
  _rac_solution_create_from_yaml(
    yamlPtr: number,
    outHandlePtr: number,
  ): number;

  _rac_solution_start(handle: number): number;
  _rac_solution_stop(handle: number): number;
  _rac_solution_cancel(handle: number): number;
  _rac_solution_feed(handle: number, itemPtr: number): number;
  _rac_solution_close_input(handle: number): number;
  _rac_solution_destroy(handle: number): void;

  // -----------------------------------------------------------------------------
  // Model registry proto-byte ABI
  // -----------------------------------------------------------------------------
  // These are mandatory for every current RunAnywhere WASM artifact.
  _rac_get_model_registry(): number;
  _rac_model_registry_refresh_proto(
    handle: number,
    requestBytes: number,
    requestSize: number,
    protoBytesOut: number,
    protoSizeOut: number,
  ): number;
  _rac_model_registry_register_proto(
    handle: number,
    protoBytes: number,
    protoSize: number,
  ): number;
  _rac_model_registry_update_proto(
    handle: number,
    protoBytes: number,
    protoSize: number,
  ): number;
  _rac_model_registry_update_download_status(
    handle: number,
    modelId: number,
    localPath: number,
  ): number;
  _rac_model_registry_get_proto(
    handle: number,
    modelId: number,
    protoBytesOut: number,
    protoSizeOut: number,
  ): number;
  _rac_model_registry_list_proto(
    handle: number,
    protoBytesOut: number,
    protoSizeOut: number,
  ): number;
  _rac_model_registry_query_proto(
    handle: number,
    queryProtoBytes: number,
    queryProtoSize: number,
    protoBytesOut: number,
    protoSizeOut: number,
  ): number;
  _rac_model_registry_list_downloaded_proto(
    handle: number,
    protoBytesOut: number,
    protoSizeOut: number,
  ): number;
  _rac_model_registry_remove_proto(
    handle: number,
    modelId: number,
  ): number;
  _rac_model_registry_import_proto(
    handle: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_model_registry_proto_free(protoBytes: number): void;

  // -----------------------------------------------------------------------------
  // Model lifecycle proto-byte ABI
  // -----------------------------------------------------------------------------
  _rac_model_lifecycle_load_proto?(
    registryHandle: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_model_lifecycle_unload_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_model_lifecycle_current_model_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_component_lifecycle_snapshot_proto?(
    component: number,
    outSnapshot: number,
  ): number;
  _rac_model_lifecycle_reset?(): void;

  // -----------------------------------------------------------------------------
  // Shared proto-buffer ABI
  // -----------------------------------------------------------------------------
  _rac_proto_buffer_init?(bufferPtr: number): void;
  _rac_proto_buffer_free?(bufferPtr: number): void;
  _rac_wasm_sizeof_proto_buffer?(): number;
  _rac_wasm_offsetof_proto_buffer_data?(): number;
  _rac_wasm_offsetof_proto_buffer_size?(): number;
  _rac_wasm_offsetof_proto_buffer_status?(): number;
  _rac_wasm_offsetof_proto_buffer_error_message?(): number;

  /**
   * Canonical rac_result_t -> serialized SDKError proto mapping.
   * Lets SDKException route error construction through the
   * shared commons helper rac_result_to_proto_error.
   */
  _rac_wasm_result_to_proto_error?(code: number, outBufferPtr: number): number;

  // -----------------------------------------------------------------------------
  // Computer-Use Agent (CUA) — `rac/features/cua/rac_cua.h`
  // -----------------------------------------------------------------------------
  // Stateless, model-agnostic profile ABI (pairs with rac_vlm_*). `profileId`
  // and `modelOutput` are NUL-terminated C strings the caller writes into the
  // heap; the parse result crosses back as a serialized `runanywhere.v1.CuaAction`
  // in a `rac_proto_buffer_t` (the shared proto-buffer helpers above) — the same
  // proto-byte bridging every other modality uses.

  /**
   * `int rac_cua_system_prompt(const char* profile_id, uint32_t display_w,
   *    uint32_t display_h, char* out, size_t out_size);`
   *
   * Returns the full length excluding NUL (>= out_size means truncated), or -1
   * for an unknown profile. Pass `out=0, out_size=0` to size the buffer first.
   */
  _rac_cua_system_prompt?(
    profileIdPtr: number,
    displayW: number,
    displayH: number,
    outPtr: number,
    outSize: number,
  ): number;

  /**
   * `rac_result_t rac_cua_parse_action_proto(const char* profile_id,
   *    const char* model_output, uint32_t viewport_w, uint32_t viewport_h,
   *    rac_proto_buffer_t* out);`
   *
   * Serializes a `runanywhere.v1.CuaAction` into `out` (inspect the decoded
   * `parseOk` field), or returns an error for an unknown profile / NULL args.
   */
  _rac_cua_parse_action_proto?(
    profileIdPtr: number,
    modelOutputPtr: number,
    viewportW: number,
    viewportH: number,
    outBufferPtr: number,
  ): number;

  // -----------------------------------------------------------------------------
  // Storage analyzer proto-byte ABI
  // -----------------------------------------------------------------------------
  _rac_storage_analyzer_create?(callbacksPtr: number, outHandlePtr: number): number;
  _rac_storage_analyzer_destroy?(handle: number): void;
  _rac_storage_analyzer_info_proto?(
    handle: number,
    registryHandle: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_storage_analyzer_availability_proto?(
    handle: number,
    registryHandle: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_storage_analyzer_delete_plan_proto?(
    handle: number,
    registryHandle: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_storage_analyzer_delete_proto?(
    handle: number,
    registryHandle: number,
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_wasm_sizeof_storage_callbacks?(): number;
  _rac_wasm_offsetof_storage_callbacks_calculate_dir_size?(): number;
  _rac_wasm_offsetof_storage_callbacks_get_file_size?(): number;
  _rac_wasm_offsetof_storage_callbacks_path_exists?(): number;
  _rac_wasm_offsetof_storage_callbacks_get_available_space?(): number;
  _rac_wasm_offsetof_storage_callbacks_get_total_space?(): number;
  _rac_wasm_offsetof_storage_callbacks_delete_path?(): number;
  _rac_wasm_offsetof_storage_callbacks_is_model_loaded?(): number;
  _rac_wasm_offsetof_storage_callbacks_unload_model?(): number;
  _rac_wasm_offsetof_storage_callbacks_user_data?(): number;

  // -----------------------------------------------------------------------------
  // Download proto-byte ABI
  // -----------------------------------------------------------------------------
  _rac_download_set_progress_proto_callback?(
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_download_plan_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_download_start_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_download_cancel_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_download_resume_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_download_progress_poll_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;

  // -----------------------------------------------------------------------------
  // SDKEvent proto-byte event stream ABI
  // -----------------------------------------------------------------------------
  _rac_sdk_event_subscribe?(callbackPtr: number, userData: number): bigint;
  _rac_sdk_event_unsubscribe?(subscriptionId: bigint): void;
  _rac_sdk_event_quiesce?(): void;
  _rac_sdk_event_publish_proto?(protoBytes: number, protoSize: number): number;
  _rac_sdk_event_poll?(outEvent: number): number;
  _rac_sdk_event_publish_failure?(
    errorCode: number,
    message: number,
    component: number,
    operation: number,
    recoverable: number,
  ): number;
  _rac_sdk_event_clear_queue?(): void;

  // =============================================================================
  // Emscripten runtime helpers
  // =============================================================================

  /**
   * Read a scalar value from the WASM heap at `ptr`.
   * `type` is an Emscripten type string: `'i8'`, `'i16'`, `'i32'`, `'i64'`,
   * `'float'`, `'double'`, or `'*'` (pointer-width integer).
   */
  getValue(ptr: number, type: string): number;

  /**
   * Write a scalar value to the WASM heap at `ptr`.
   * `type` mirrors the `getValue` type string vocabulary.
   */
  setValue(ptr: number, value: number, type: string): void;

  /** Raw heap as a typed array — only valid until the next WASM alloc. */
  readonly HEAPU8: Uint8Array;
  readonly HEAP32: Int32Array;
  readonly HEAPU32: Uint32Array;

  /**
   * Install a JS function into the WASM function table and return its
   * index, suitable for passing as a C function pointer. `signature` is
   * an Emscripten sig string: `'v'`=void, `'i'`=i32, `'j'`=i64,
   * `'f'`=f32, `'d'`=f64, `'p'`=pointer. Return type is the first char.
   *
   * Requires `-sEXPORTED_RUNTIME_METHODS=['addFunction','removeFunction']`
   * and `-sALLOW_TABLE_GROWTH=1` at link time.
   */
  addFunction(fn: (...args: never[]) => number | bigint | void, signature: string): number;

  /** Remove a previously-installed JS callback. Idempotent. */
  removeFunction(ptr: number): void;

  /** Allocate `size` bytes in the WASM heap. Returns a pointer. */
  _malloc(size: number): number;
  /** Free a pointer previously returned by `_malloc` / equivalent. */
  _free(ptr: number): void;

  /** Read a UTF-8 C string at `ptr` into a JS string. Stops at NUL. */
  UTF8ToString(ptr: number, maxBytesToRead?: number): string;

  /** Write a UTF-8 string into the WASM heap at `ptr`, NUL-terminated.
   *  Requires `ptr` to point at a buffer of at least
   *  `lengthBytesUTF8(str) + 1` bytes. */
  stringToUTF8(str: string, ptr: number, maxBytesToWrite: number): number;

  /** UTF-8 byte-length of a JS string (excluding the trailing NUL). */
  lengthBytesUTF8(str: string): number;

  /** Emscripten's main-thread invocation helper (ccall). Rarely used. */
  ccall?: (
    fname: string,
    returnType: string | null,
    argTypes: string[],
    args: unknown[],
    opts?: { async?: boolean },
  ) => unknown;

  // -----------------------------------------------------------------------------
  // Logger min-level C ABI
  // -----------------------------------------------------------------------------
  _rac_logger_set_min_level?(level: number): void;
  _rac_logger_get_min_level?(): number;
}

// ---------------------------------------------------------------------------
// Capability-aware module registry
// ---------------------------------------------------------------------------
// The Web SDK ships three independent WASM artifacts (commons / llamacpp /
// onnx-sherpa). Each backend bridge registers its module against the
// capabilities it serves. Operation-level facade dispatch then looks up the
// correct module per capability — without colliding with the other modules.
//
// Capability ownership (typical layout):
//   - racommons.wasm           → 'commons'
//   - racommons-llamacpp.wasm  → 'llm', 'vlm', 'structured-output',
//                                 'tool-calling', 'lora'
//   - racommons-onnx-sherpa.wasm → 'stt', 'tts', 'vad', 'embedding', 'rag'
//
// The same module may register multiple capabilities; duplicate registration
// of a capability replaces the previous owner (last-writer-wins per
// capability, NOT per module).

/**
 * Cross-cutting capability tag used by the Web SDK's facade to route each
 * operation to the WASM module that actually exports the relevant proto
 * symbols. See `getModuleForCapability` for the lookup contract.
 */
export type WasmCapability =
  | 'commons'           // SDK init/lifecycle, model registry, events, etc.
  | 'llm'               // LLM ops (text generation)
  | 'vlm'               // VLM ops (vision-language); typically same module as 'llm'
  | 'stt'               // Speech-to-text
  | 'tts'               // Text-to-speech
  | 'vad'               // Voice activity detection
  | 'embedding'         // Embeddings
  | 'segmentation'      // Semantic image segmentation
  | 'diarization'       // Standalone speaker diarization
  | 'rerank'            // Cross-encoder reranking
  | 'rag'               // RAG pipeline (embeddings + retrieval)
  | 'diffusion'         // Diffusion (image generation)
  | 'structured-output' // Structured-output parse/validate/prepare-prompt
  | 'tool-calling'      // Tool-calling session ABI
  | 'lora'              // LoRA registry/apply/state
  | 'voice-agent';      // Voice-agent component (lives in same module as STT/TTS/VAD)

export type WasmBackendKind = 'commons' | 'llamacpp' | 'onnx-sherpa' | 'custom';
export type WasmModuleReadiness = 'registering' | 'ready' | 'unregistered';

/**
 * Immutable-at-registration backend description.  This deliberately records
 * ownership rather than treating a mutable "default module" as lifecycle
 * truth: multiple Emscripten instances have isolated C++ static state.
 */
export interface WasmModuleRecord {
  readonly module: EmscriptenRunanywhereModule;
  readonly capabilities: readonly WasmCapability[];
  /** Last registration generation for each capability claimed by this module. */
  readonly capabilityGenerations: ReadonlyMap<WasmCapability, number>;
  readonly frameworks: readonly string[];
  readonly backend: WasmBackendKind;
  readonly acceleration: string | null;
  readonly readiness: WasmModuleReadiness;
  readonly generation: number;
  /** Incremented when this module successfully changes a model lifecycle. */
  readonly lifecycleGeneration: number;
}

export interface WasmModuleRegistration {
  readonly backend?: WasmBackendKind;
  readonly acceleration?: string | null;
  readonly readiness?: Exclude<WasmModuleReadiness, 'unregistered'>;
}

/** Capability → owning backend record. Backends register; facade looks up. */
const _recordByCapability = new Map<WasmCapability, WasmModuleRecord>();
const _recordByModule = new Map<EmscriptenRunanywhereModule, WasmModuleRecord>();
let _registrationGeneration = 0;

/**
 * Framework → module map. Each backend WASM owns its own static
 * `s_plugin_registry`; the plugin registry lookup (`rac_plugin_find*`) only
 * finds the framework's plugin inside the WASM that ran the backend's
 * `rac_backend_*_register()` call. Web-only: native SDKs share a single
 * process-wide plugin registry.
 */
const _moduleByFramework = new Map<string, EmscriptenRunanywhereModule>();

const BACKEND_CAPABILITY_PRECEDENCE: readonly WasmCapability[] = [
  'llm',
  'vlm',
  'stt',
  'tts',
  'vad',
  'embedding',
  'segmentation',
  'rag',
  'diffusion',
];

function reelectLifecycleAndRegistryPrimary(): void {
  let primary: EmscriptenRunanywhereModule | null = null;
  for (const capability of BACKEND_CAPABILITY_PRECEDENCE) {
    const candidate = _recordByCapability.get(capability)?.module;
    if (candidate) {
      primary = candidate;
      break;
    }
  }
  primary ??= _recordByCapability.get('commons')?.module ?? null;

  if (primary) {
    ModelLifecycleAdapter.setDefaultModule(primary);
    ModelRegistryAdapter.setDefaultModule(primary);
  } else {
    ModelLifecycleAdapter.clearDefaultModule();
    ModelRegistryAdapter.clearDefaultModule();
  }
}

/** Look up which WASM owns the registered plugin for a model framework. */
export function getModuleForFramework(framework: string): EmscriptenRunanywhereModule | null {
  if (!framework) return null;
  return _moduleByFramework.get(framework.toLowerCase()) ?? null;
}

/**
 * Register a module against one or more capabilities. Replaces any prior
 * owner of those capabilities (last-writer-wins per capability). Also
 * forwards the module to the applicable adapter slots,
 * keyed by which capabilities are claimed — so e.g. an LLM-only bridge no
 * longer overwrites the commons-installed `ModelRegistryAdapter`.
 *
 * The same module instance may be registered against any subset of
 * capabilities — duplicate calls are idempotent for that capability.
 */
export function registerWasmModule(
  capabilities: readonly WasmCapability[],
  mod: EmscriptenRunanywhereModule,
  frameworks: readonly string[] = [],
  registration: WasmModuleRegistration = {},
): void {
  const prior = _recordByModule.get(mod);
  const mergedCapabilities = new Set<WasmCapability>([
    ...(prior?.capabilities ?? []),
    ...capabilities,
  ]);
  const mergedFrameworks = new Set<string>([
    ...(prior?.frameworks ?? []),
    ...frameworks.filter(Boolean).map((framework) => framework.toLowerCase()),
  ]);
  const generation = ++_registrationGeneration;
  const capabilityGenerations = new Map<WasmCapability, number>(
    prior?.capabilityGenerations,
  );
  for (const capability of capabilities) {
    capabilityGenerations.set(capability, generation);
  }
  const record: WasmModuleRecord = {
    module: mod,
    capabilities: [...mergedCapabilities],
    capabilityGenerations,
    frameworks: [...mergedFrameworks],
    backend: registration.backend ?? prior?.backend ?? 'custom',
    acceleration: registration.acceleration ?? prior?.acceleration ?? null,
    readiness: registration.readiness ?? 'ready',
    generation,
    lifecycleGeneration: prior?.lifecycleGeneration ?? 0,
  };
  _recordByModule.set(mod, record);
  for (const cap of capabilities) {
    _recordByCapability.set(cap, record);
  }
  for (const fw of frameworks) {
    if (fw) _moduleByFramework.set(fw.toLowerCase(), mod);
  }
  // Commons-level adapters (model registry, downloads, events)
  // follow the 'commons' capability — they target SDK-state surface exports
  // that live in racommons.wasm. Routing them by capability prevents a
  // later llamacpp/onnx bridge from clobbering the core's installed
  // adapters when it registers its own narrower capabilities.
  if (capabilities.includes('commons')) {
    DownloadAdapter.setDefaultModule(mod);
    ModelRegistryAdapter.setDefaultModule(mod);
    SDKEventStreamAdapter.setDefaultModule(mod);
    // Pre-bind ModelLifecycleAdapter to commons too — backend bridges
    // overwrite this when they register (see below), but a bare commons
    // module still answers `currentModel` / `componentLifecycleSnapshot`
    // for inspect-only use cases that don't require a plugin route.
    ModelLifecycleAdapter.setDefaultModule(mod);
  }
  // Model lifecycle + model registry routing — special case. The C++
  // plugin-registry route (driven by ModelLifecycleAdapter.load) lives
  // inside whichever WASM module's `s_plugin_registry` was populated by
  // the backend's `rac_backend_*_register()` call. The commons artifact
  // has NO backend plugins linked in, so routing model loads through
  // commons fails with "no backend route supports model". The model
  // REGISTRY (catalog) is per-module too, so it must point at the SAME
  // module as the lifecycle adapter or `loadModel` looks up the model in
  // an empty registry. When any backend bridge (LlamaCPP, ONNX) registers,
  // repoint BOTH adapters at THAT module. Last-writer-wins per
  // registration.
  if (BACKEND_CAPABILITY_PRECEDENCE.some((cap) => capabilities.includes(cap))) {
    ModelLifecycleAdapter.setDefaultModule(mod);
    ModelRegistryAdapter.setDefaultModule(mod);
  }
  // The ModalityProtoAdapter's internal per-capability slot is the canonical
  // dispatch table for the modality verbs (LLM/VLM/STT/TTS/VAD/embedding/
  // diffusion/rag/lora/voice-agent/structured-output). Push the module into
  // every claimed slot so per-modality `tryDefault()` calls find it.
  ModalityProtoAdapter.registerModuleCapabilities(capabilities, mod);

  // Synchronize the newly registered module with the active commons log level.
  if (typeof mod._rac_logger_set_min_level === 'function') {
    try {
      mod._rac_logger_set_min_level(_currentCommonsMinLogLevel);
    } catch {
      // Ignore module errors
    }
  }
}

/** Typed backend metadata for diagnostics and model-owner routing. */
export function getWasmModuleRecord(
  module: EmscriptenRunanywhereModule,
): WasmModuleRecord | null {
  return _recordByModule.get(module) ?? null;
}

/** Typed backend metadata for a capability's current owning module. */
export function getWasmModuleRecordForCapability(
  cap: WasmCapability,
): WasmModuleRecord | null {
  return _recordByCapability.get(cap) ?? null;
}

/** Module that owns the loaded lifecycle instance for a model, if known. */
export function getModuleForModel(modelId: string): EmscriptenRunanywhereModule | null {
  if (
    isModelLostWithBackendWorker(modelId, 'llamacpp')
    || isModelLostWithBackendWorker(modelId, 'onnx')
  ) {
    return null;
  }
  return getRecordedModuleForModel(modelId);
}

/**
 * Commit lifecycle ownership after a successful load/unload. This is kept
 * separate from catalog/framework routing: the model's live C++ state is the
 * authoritative source for later unload/inference dispatch.
 */
export function recordModelLifecycle(
  modelId: string,
  module: EmscriptenRunanywhereModule,
  loaded: boolean,
): void {
  if (!modelId) return;
  clearLostWorkerModel(modelId);
  if (loaded) setRecordedModuleForModel(modelId, module);
  else if (getRecordedModuleForModel(modelId) === module) deleteRecordedModuleForModel(modelId);

  const previous = _recordByModule.get(module);
  if (!previous) return;
  const record: WasmModuleRecord = {
    ...previous,
    lifecycleGeneration: previous.lifecycleGeneration + 1,
  };
  _recordByModule.set(module, record);
  for (const capability of record.capabilities) {
    if (_recordByCapability.get(capability)?.module === module) {
      _recordByCapability.set(capability, record);
    }
  }
}

/**
 * Drop a single module from the registry. All capability slots that
 * point at this module are removed, and downstream adapters are cleared
 * if they were tracking it. Use this on backend teardown / acceleration
 * switch — any sibling that still claims a released capability regains
 * ownership of that slot.
 */
export function unregisterWasmModule(mod: EmscriptenRunanywhereModule): void {
  for (const [fw, current] of Array.from(_moduleByFramework.entries())) {
    if (current === mod) _moduleByFramework.delete(fw);
  }
  const releasedCapabilities: WasmCapability[] = [];
  for (const [cap, current] of Array.from(_recordByCapability.entries())) {
    if (current.module === mod) {
      _recordByCapability.delete(cap);
      releasedCapabilities.push(cap);
    }
  }
  _recordByModule.delete(mod);

  // Re-elect a surviving owner for every released capability. Registration
  // is last-writer-wins, so among the modules still registered the one that
  // claimed this capability most recently (highest per-capability generation)
  // regains the slot. This is what lets siblings keep their slots intact across
  // a single-backend teardown / acceleration switch.
  const restoredByModule = new Map<EmscriptenRunanywhereModule, WasmCapability[]>();
  for (const cap of releasedCapabilities) {
    let survivor: WasmModuleRecord | null = null;
    let survivorGeneration = -1;
    for (const record of _recordByModule.values()) {
      const capabilityGeneration = record.capabilityGenerations.get(cap);
      if (capabilityGeneration !== undefined && capabilityGeneration > survivorGeneration) {
        survivor = record;
        survivorGeneration = capabilityGeneration;
      }
    }
    if (survivor) {
      _recordByCapability.set(cap, survivor);
      const restored = restoredByModule.get(survivor.module) ?? [];
      restored.push(cap);
      restoredByModule.set(survivor.module, restored);
    }
  }
  clearRecordedModulesForOwner(mod);
  // Drop THIS module from the ModelRegistryAdapter broadcast set
  // regardless of which capability it owned — the broadcast list mirrors
  // every WASM that has registered. If commons was
  // released we also clear the commons-only adapters. Lifecycle and registry
  // primaries are re-elected below because a sibling backend or commons module
  // may still be alive.
  ModelRegistryAdapter.unregisterModule(mod);
  if (releasedCapabilities.includes('commons')) {
    DownloadAdapter.clearDefaultModule();
    SDKEventStreamAdapter.clearDefaultModule();
  }
  ModalityProtoAdapter.unregisterModuleCapabilities(releasedCapabilities, mod);
  // Restore the modality dispatch slots for re-elected survivors so
  // per-modality routing and the aggregate `defaultModule` keep pointing at a
  // live module rather than going null.
  for (const [module, restoredCapabilities] of restoredByModule) {
    ModalityProtoAdapter.registerModuleCapabilities(restoredCapabilities, module);
  }
  reelectLifecycleAndRegistryPrimary();
}

/**
 * Look up the module that owns a given capability. Returns null when no
 * backend has registered for that capability — facade verbs should throw
 * a `SDKException.backendNotAvailable(...)` in that case to surface the
 * missing backend clearly.
 */
export function getModuleForCapability(
  cap: WasmCapability,
): EmscriptenRunanywhereModule | null {
  return _recordByCapability.get(cap)?.module ?? null;
}

/**
 * Enumerate every distinct WASM module currently registered. Useful when
 * a caller needs to fan an operation out across every backend (e.g. OPFS
 * MEMFS restore — see `OPFSBridge.restoreToMemfsAll`), because each
 * Emscripten WASM owns a private MEMFS and writing into one is invisible
 * to another.
 *
 * This includes a module that lost every capability slot to a later
 * registration: it is still registered, keeps its own MEMFS and lifecycle
 * state, and can still hold a loaded model, so cleanup must reach it. To ask
 * which module can serve a request, use `getCapabilityOwnerModules()`.
 *
 * Returns an empty array when no backend has registered. Order is
 * first-registration order.
 */
export function getAllRegisteredModules(): EmscriptenRunanywhereModule[] {
  return Array.from(_recordByModule.keys());
}

/**
 * Enumerate every distinct WASM module that owns at least one capability
 * slot. Inference is routed by capability, so a module that lost every slot
 * to a later registration cannot serve a request even if it still holds a
 * loaded model. State queries that decide whether a load is needed
 * (`WebModelLifecycle.currentModel`, `componentLifecycleSnapshot`) use this
 * list, so a model resident only in such a module does not make them skip
 * loading it into the module that will run it. Order follows the first claim
 * of each capability slot.
 */
export function getCapabilityOwnerModules(): EmscriptenRunanywhereModule[] {
  const unique = new Set<EmscriptenRunanywhereModule>();
  for (const record of _recordByCapability.values()) {
    unique.add(record.module);
  }
  return Array.from(unique);
}

let _currentCommonsMinLogLevel = 2; // Default to INFO (2)

/**
 * Set the minimum log level across existing backend workers and all registered
 * WASM modules, including one that lost every capability slot to a later
 * registration: it still logs, so it must receive the new level too.
 */
export function setCommonsMinLogLevel(racLevel: number): void {
  _currentCommonsMinLogLevel = racLevel;
  setBackendWorkersLogLevel(racLevel);
  for (const mod of getAllRegisteredModules()) {
    try {
      mod._rac_logger_set_min_level?.(racLevel);
    } catch {
      // Ignore module errors
    }
  }
}

/** Get the minimum log level from the commons WASM module (or fallback recorded value). */
export function getCommonsMinLogLevel(): number {
  const mod = tryRunanywhereModule();
  if (mod && typeof mod._rac_logger_get_min_level === 'function') {
    try {
      return mod._rac_logger_get_min_level();
    } catch {
      // Fall through to recorded value
    }
  }
  return _currentCommonsMinLogLevel;
}

// Wire the sink so changes made to SDKLogger automatically propagate to WASM modules.
setCommonsLogLevelSink(setCommonsMinLogLevel);


/** Clear the entire registry during full SDK shutdown. */
export function clearRunanywhereModule(): void {
  _recordByCapability.clear();
  _recordByModule.clear();
  clearAllRecordedModules();
  // Framework→module map mirrors the capability registry and is populated
  // alongside it via `registerWasmModule(_, _, frameworks)`. Without this
  // clear, a fresh tab boot followed by re-registration would see stale
  // framework rows from the previous session (e.g. plugin-route lookups
  // routing 'llamacpp' to a torn-down WASM instance).
  _moduleByFramework.clear();
  DownloadAdapter.clearDefaultModule();
  ModelLifecycleAdapter.clearDefaultModule();
  ModelRegistryAdapter.clearDefaultModule();
  ModalityProtoAdapter.clearDefaultModule();
  SDKEventStreamAdapter.clearDefaultModule();
}

/**
 * Canonical fallback precedence for `tryRunanywhereModule()` when no
 * 'commons' module is registered. Insertion order of `_moduleByCapability`
 * is not load-order deterministic (backends may register/unregister at
 * runtime), so callers used to see different "primary" modules based on
 * which backend booted first. Pin the order explicitly: LLM-bearing
 * backends first (most likely to expose SDK-state proto exports), then
 * speech, then the remaining specialized capabilities.
 */
const FALLBACK_CAPABILITY_PRECEDENCE: readonly WasmCapability[] = [
  'llm',
  'vlm',
  'embedding',
  'segmentation',
  'rag',
  'tool-calling',
  'structured-output',
  'lora',
  'diffusion',
  'stt',
  'tts',
  'vad',
  'voice-agent',
];

/**
 * Return the COMMONS module, if registered. This is the closest analog of
 * the old monolithic singleton — facade reads that touch SDK-state surface
 * (init, auth, model registry, lifecycle, events) route through this.
 * Modality verbs should use `getModuleForCapability(...)` instead.
 */
export function tryRunanywhereModule(): EmscriptenRunanywhereModule | null {
  // Prefer the commons module; fall back to a canonical precedence order
  // (see FALLBACK_CAPABILITY_PRECEDENCE) so the SDK-state APIs continue to
  // work when only a backend (not commons) is loaded. Deterministic
  // precedence (rather than insertion order) keeps `tryRunanywhereModule`
  // stable across register/unregister churn.
  const commons = _recordByCapability.get('commons')?.module;
  if (commons) return commons;
  for (const cap of FALLBACK_CAPABILITY_PRECEDENCE) {
    const candidate = _recordByCapability.get(cap)?.module;
    if (candidate) return candidate;
  }
  return null;
}

/**
 * Typed accessor for the runanywhere WASM module.
 *
 * Throws a descriptive error if the module hasn't been installed yet —
 * better than getting a TypeError on `undefined._rac_voice_agent_*` at
 * a call site.
 *
 * Usage:
 *
 *     import { runanywhereModule } from '../runtime/EmscriptenModule';
 *     const rc = runanywhereModule._rac_voice_agent_set_proto_callback(h, 0, 0);
 */
export const runanywhereModule: EmscriptenRunanywhereModule = new Proxy(
  {} as EmscriptenRunanywhereModule,
  {
    get(_target, prop) {
      const mod = tryRunanywhereModule();
      if (mod == null) {
        throw new Error(
          `RunAnywhere WASM module is not initialized. Call ` +
            `registerWasmModule(capabilities, mod) during app init before touching ` +
            `any RunAnywhere.* API that reaches into C++. Property accessed: ${String(prop)}`,
        );
      }
      const value = (mod as unknown as Record<string | symbol, unknown>)[prop];
      // Bind methods so `this` is the real Emscripten module.
      return typeof value === 'function'
        ? (value as (...args: unknown[]) => unknown).bind(mod)
        : value;
    },
  },
);

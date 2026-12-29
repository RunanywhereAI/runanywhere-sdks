/**
 * @file rac_backend_platform_register.cpp
 * @brief RunAnywhere Commons - Platform Backend Registration
 *
 * Registers the Platform backend (Apple Foundation Models + System TTS) with
 * the module and service registries. Provides vtable implementations for
 * the generic service APIs.
 */

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>

#include "rac/core/rac_core.h"

namespace fs = std::filesystem;
#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/features/diffusion/rac_diffusion_service.h"
#include "rac/features/llm/rac_llm_service.h"
#include "rac/features/platform/rac_diffusion_platform.h"
#include "rac/features/platform/rac_llm_platform.h"
#include "rac/features/platform/rac_tts_platform.h"
#include "rac/features/tts/rac_tts_service.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"

static const char* LOG_CAT = "Platform";

// =============================================================================
// LLM VTABLE IMPLEMENTATION - Foundation Models
// =============================================================================

namespace {

// Initialize (no-op for Foundation Models - already initialized during create)
static rac_result_t platform_llm_vtable_initialize(void* impl, const char* model_path) {
    (void)impl;
    (void)model_path;
    RAC_LOG_DEBUG(LOG_CAT, "LLM initialize (no-op for Foundation Models)");
    return RAC_SUCCESS;
}

// Foundation Models receives a single prompt, including on a repair attempt.
static std::string platform_prompt(const char* prompt, const rac_llm_options_t* options) {
    if (!options || !options->system_prompt || !*options->system_prompt)
        return prompt;
    return std::string(options->system_prompt) + "\n\n" + prompt;
}

// Generate (blocking)
static rac_result_t platform_llm_vtable_generate(void* impl, const char* prompt,
                                                 const rac_llm_options_t* options,
                                                 rac_llm_result_t* out_result) {
    if (!impl || !prompt || !out_result)
        return RAC_ERROR_NULL_POINTER;

    RAC_LOG_DEBUG(LOG_CAT, "LLM generate via Swift");

    // Convert options
    rac_llm_platform_options_t platform_options = {};
    if (options) {
        platform_options.temperature = options->temperature;
        platform_options.max_tokens = options->max_tokens;
    } else {
        platform_options.temperature = 0.7f;
        platform_options.max_tokens = 1000;
    }

    auto handle = static_cast<rac_llm_platform_handle_t>(impl);
    char* response = nullptr;
    const auto input = platform_prompt(prompt, options);
    rac_result_t result =
        rac_llm_platform_generate(handle, input.c_str(), &platform_options, &response);

    if (result == RAC_SUCCESS && response) {
        out_result->text = response;
        out_result->prompt_tokens = 0;
        out_result->completion_tokens = 0;
    }

    return result;
}

// Generate stream - Platform handles streaming at Swift level
static rac_result_t platform_llm_vtable_generate_stream(void* impl, const char* prompt,
                                                        const rac_llm_options_t* options,
                                                        rac_llm_stream_callback_fn callback,
                                                        void* user_data) {
    if (!impl || !prompt || !callback)
        return RAC_ERROR_NULL_POINTER;

    RAC_LOG_DEBUG(LOG_CAT, "LLM generate_stream via Swift");

    // Convert options
    rac_llm_platform_options_t platform_options = {};
    if (options) {
        platform_options.temperature = options->temperature;
        platform_options.max_tokens = options->max_tokens;
    } else {
        platform_options.temperature = 0.7f;
        platform_options.max_tokens = 1000;
    }

    // For Foundation Models, streaming is handled at Swift level
    // We call generate and emit the response
    auto handle = static_cast<rac_llm_platform_handle_t>(impl);
    char* response = nullptr;
    const auto input = platform_prompt(prompt, options);
    rac_result_t result =
        rac_llm_platform_generate(handle, input.c_str(), &platform_options, &response);

    if (result == RAC_SUCCESS && response) {
        // One-shot Foundation Models path: emit the full response as a
        // non-final token, then a terminal with finish_reason="stop".
        if (callback(response, RAC_FALSE, nullptr, /*tokens_in_delta*/ 1, user_data) == RAC_FALSE) {
            free(response);
            return RAC_ERROR_CANCELLED;
        }
        callback("", RAC_TRUE, "stop", /*tokens_in_delta*/ 1, user_data);
        free(response);
    }

    return result;
}

// Get info
static rac_result_t platform_llm_vtable_get_info(void* impl, rac_llm_info_t* out_info) {
    (void)impl;
    if (!out_info)
        return RAC_ERROR_NULL_POINTER;

    out_info->is_ready = RAC_TRUE;  // Always ready (built-in)
    out_info->supports_streaming = RAC_TRUE;
    out_info->current_model = nullptr;
    // Foundation Models does not expose the initialized session's context window.
    // Do not mistake a catalog/default value for backend-observed state.
    out_info->context_length = 0;

    return RAC_SUCCESS;
}

// Cancel (handled at Swift level)
static rac_result_t platform_llm_vtable_cancel(void* impl) {
    (void)impl;
    RAC_LOG_DEBUG(LOG_CAT, "LLM cancel (handled at Swift level)");
    return RAC_SUCCESS;
}

// Cleanup (no-op)
static rac_result_t platform_llm_vtable_cleanup(void* impl) {
    (void)impl;
    return RAC_SUCCESS;
}

// Destroy
static void platform_llm_vtable_destroy(void* impl) {
    if (impl) {
        RAC_LOG_DEBUG(LOG_CAT, "LLM destroy via Swift");
        rac_llm_platform_destroy(static_cast<rac_llm_platform_handle_t>(impl));
    }
}

// v3 Phase B7: Platform LLM `create` adapter (Apple Foundation Models).
// Delegates to the Swift-side create callback.
static rac_result_t platform_llm_create_impl(const char* model_id, const char* /*config_json*/,
                                             void** out_impl) {
    if (!out_impl)
        return RAC_ERROR_NULL_POINTER;
    *out_impl = nullptr;

    const auto* callbacks = rac_platform_llm_get_callbacks();
    if (!callbacks || !callbacks->create) {
        RAC_LOG_ERROR(LOG_CAT, "LLM create: Swift callbacks not registered");
        return RAC_ERROR_NOT_SUPPORTED;
    }

    RAC_LOG_INFO(LOG_CAT, "Creating Foundation Models LLM service via Swift: model=%s",
                 model_id ? model_id : "(default)");

    rac_llm_platform_config_t config = {};
    rac_handle_t backend_handle = callbacks->create(model_id, &config, callbacks->user_data);
    if (!backend_handle) {
        RAC_LOG_ERROR(LOG_CAT, "Swift create callback returned null");
        return RAC_ERROR_UNKNOWN;
    }
    *out_impl = backend_handle;
    return RAC_SUCCESS;
}
}  // namespace

extern "C" const rac_llm_service_ops_t g_platform_llm_ops = {
    .initialize = platform_llm_vtable_initialize,
    .generate = platform_llm_vtable_generate,
    .generate_stream = platform_llm_vtable_generate_stream,
    .get_info = platform_llm_vtable_get_info,
    .cancel = platform_llm_vtable_cancel,
    .cleanup = platform_llm_vtable_cleanup,
    .destroy = platform_llm_vtable_destroy,
    .load_lora = nullptr,
    .remove_lora = nullptr,
    .clear_lora = nullptr,
    .get_lora_info = nullptr,
    .inject_system_prompt = nullptr,
    .append_context = nullptr,
    .generate_from_context = nullptr,
    .clear_context = nullptr,
    .create = platform_llm_create_impl,
    .get_stream_token_counts = nullptr,
};

namespace {

// =============================================================================
// TTS VTABLE IMPLEMENTATION - System TTS
// =============================================================================

// Initialize (no-op - System TTS is always ready)
static rac_result_t platform_tts_vtable_initialize(void* impl) {
    (void)impl;
    RAC_LOG_DEBUG(LOG_CAT, "TTS initialize (no-op for System TTS)");
    return RAC_SUCCESS;
}

// Synthesize (blocking)
static rac_result_t platform_tts_vtable_synthesize(void* impl, const char* text,
                                                   const rac_tts_options_t* options,
                                                   rac_tts_result_t* out_result) {
    if (!impl || !text || !out_result)
        return RAC_ERROR_NULL_POINTER;

    RAC_LOG_DEBUG(LOG_CAT, "TTS synthesize via Swift");

    // Convert options
    rac_tts_platform_options_t platform_options = {};
    if (options) {
        platform_options.rate = options->rate;
        platform_options.pitch = options->pitch;
        platform_options.volume = options->volume;
        platform_options.voice_id = options->voice;
    } else {
        platform_options.rate = 1.0f;
        platform_options.pitch = 1.0f;
        platform_options.volume = 1.0f;
    }

    const auto* callbacks = rac_platform_tts_get_callbacks();
    if (!callbacks || !callbacks->synthesize) {
        return RAC_ERROR_NOT_SUPPORTED;
    }

    rac_result_t result =
        callbacks->synthesize(impl, text, &platform_options, callbacks->user_data);

    // System TTS doesn't return audio data - it plays directly
    // Set result to indicate success but no audio data
    out_result->audio_data = nullptr;
    out_result->audio_size = 0;

    return result;
}

// Stream synthesis (System TTS handles streaming internally)
static rac_result_t platform_tts_vtable_synthesize_stream(void* impl, const char* text,
                                                          const rac_tts_options_t* options,
                                                          rac_tts_stream_callback_t callback,
                                                          void* user_data) {
    (void)callback;
    (void)user_data;

    // System TTS doesn't support streaming to a callback - it plays directly
    // Fall back to regular synthesis
    rac_tts_result_t result = {};
    return platform_tts_vtable_synthesize(impl, text, options, &result);
}

// Stop
static rac_result_t platform_tts_vtable_stop(void* impl) {
    if (!impl)
        return RAC_ERROR_NULL_POINTER;

    const auto* callbacks = rac_platform_tts_get_callbacks();
    if (callbacks && callbacks->stop) {
        callbacks->stop(impl, callbacks->user_data);
    }

    return RAC_SUCCESS;
}

// Get info
static rac_result_t platform_tts_vtable_get_info(void* impl, rac_tts_info_t* out_info) {
    (void)impl;
    if (!out_info)
        return RAC_ERROR_NULL_POINTER;

    out_info->is_ready = RAC_TRUE;
    out_info->is_synthesizing = RAC_FALSE;
    out_info->available_voices = nullptr;
    out_info->num_voices = 0;

    return RAC_SUCCESS;
}

// Cleanup (no-op)
static rac_result_t platform_tts_vtable_cleanup(void* impl) {
    (void)impl;
    return RAC_SUCCESS;
}

// Destroy
static void platform_tts_vtable_destroy(void* impl) {
    if (!impl)
        return;

    RAC_LOG_DEBUG(LOG_CAT, "TTS destroy via Swift");

    const auto* callbacks = rac_platform_tts_get_callbacks();
    if (callbacks && callbacks->destroy) {
        callbacks->destroy(impl, callbacks->user_data);
    }
}

// v3 Phase B7: Platform TTS `create` adapter (System TTS).
static rac_result_t platform_tts_create_impl(const char* model_id, const char* /*config_json*/,
                                             void** out_impl) {
    if (!out_impl)
        return RAC_ERROR_NULL_POINTER;
    *out_impl = nullptr;

    const auto* callbacks = rac_platform_tts_get_callbacks();
    if (!callbacks || !callbacks->create) {
        RAC_LOG_ERROR(LOG_CAT, "TTS create: Swift callbacks not registered");
        return RAC_ERROR_NOT_SUPPORTED;
    }

    RAC_LOG_INFO(LOG_CAT, "Creating System TTS service via Swift: voice=%s",
                 model_id ? model_id : "(default)");

    rac_tts_platform_config_t config = {};
    config.voice_id = model_id;
    rac_handle_t backend_handle = callbacks->create(&config, callbacks->user_data);
    if (!backend_handle) {
        RAC_LOG_ERROR(LOG_CAT, "Swift TTS create callback returned null");
        return RAC_ERROR_UNKNOWN;
    }
    *out_impl = backend_handle;
    return RAC_SUCCESS;
}
}  // namespace

extern "C" const rac_tts_service_ops_t g_platform_tts_ops = {
    .initialize = platform_tts_vtable_initialize,
    .synthesize = platform_tts_vtable_synthesize,
    .synthesize_stream = platform_tts_vtable_synthesize_stream,
    .stop = platform_tts_vtable_stop,
    .get_info = platform_tts_vtable_get_info,
    .cleanup = platform_tts_vtable_cleanup,
    .destroy = platform_tts_vtable_destroy,
    .create = platform_tts_create_impl,
    .get_languages = nullptr,
};

namespace {

// =============================================================================
// DIFFUSION VTABLE IMPLEMENTATION - ml-stable-diffusion
// =============================================================================

// Initialize
static rac_result_t platform_diffusion_vtable_initialize(void* impl, const char* model_path,
                                                         const rac_diffusion_config_t* config) {
    (void)impl;
    (void)model_path;
    (void)config;
    RAC_LOG_DEBUG(LOG_CAT, "Diffusion initialize (handled during create)");
    return RAC_SUCCESS;
}

// Generate (blocking)
static rac_result_t platform_diffusion_vtable_generate(void* impl,
                                                       const rac_diffusion_options_t* options,
                                                       rac_diffusion_result_t* out_result) {
    if (!impl || !options || !out_result)
        return RAC_ERROR_NULL_POINTER;

    RAC_LOG_DEBUG(LOG_CAT, "Diffusion generate via Swift");

    // Convert options
    rac_diffusion_platform_options_t platform_options = {};
    platform_options.prompt = options->prompt;
    platform_options.negative_prompt = options->negative_prompt;
    platform_options.width = options->width;
    platform_options.height = options->height;
    platform_options.steps = options->steps;
    platform_options.guidance_scale = options->guidance_scale;
    platform_options.seed = options->seed;
    platform_options.scheduler = options->scheduler;

    auto handle = static_cast<rac_diffusion_platform_handle_t>(impl);
    rac_diffusion_platform_result_t platform_result = {};

    rac_result_t result =
        rac_diffusion_platform_generate(handle, &platform_options, &platform_result);

    if (result == RAC_SUCCESS) {
        // Copy result
        out_result->image_data = platform_result.image_data;  // Transfer ownership
        out_result->image_size = platform_result.image_size;
        out_result->width = platform_result.width;
        out_result->height = platform_result.height;
        out_result->seed_used = platform_result.seed_used;
        out_result->safety_flagged = platform_result.safety_triggered;
        out_result->error_code = RAC_SUCCESS;
    }

    return result;
}

// Progress callback wrapper
struct DiffusionProgressWrapper {
    rac_diffusion_progress_callback_fn callback;
    void* user_data;
};

static rac_bool_t platform_diffusion_progress_adapter(float progress, int32_t step,
                                                      int32_t total_steps, void* user_data) {
    auto* wrapper = static_cast<DiffusionProgressWrapper*>(user_data);
    if (!wrapper || !wrapper->callback) {
        return RAC_TRUE;
    }

    rac_diffusion_progress_t prog = {};
    prog.progress = progress;
    prog.current_step = step;
    prog.total_steps = total_steps;
    prog.stage = "Generating";

    return wrapper->callback(&prog, wrapper->user_data);
}

// Generate with progress
static rac_result_t platform_diffusion_vtable_generate_with_progress(
    void* impl, const rac_diffusion_options_t* options,
    rac_diffusion_progress_callback_fn progress_callback, void* user_data,
    rac_diffusion_result_t* out_result) {
    if (!impl || !options || !out_result)
        return RAC_ERROR_NULL_POINTER;

    RAC_LOG_DEBUG(LOG_CAT, "Diffusion generate with progress via Swift");

    // Convert options
    rac_diffusion_platform_options_t platform_options = {};
    platform_options.prompt = options->prompt;
    platform_options.negative_prompt = options->negative_prompt;
    platform_options.width = options->width;
    platform_options.height = options->height;
    platform_options.steps = options->steps;
    platform_options.guidance_scale = options->guidance_scale;
    platform_options.seed = options->seed;
    platform_options.scheduler = options->scheduler;

    auto handle = static_cast<rac_diffusion_platform_handle_t>(impl);
    rac_diffusion_platform_result_t platform_result = {};

    // Setup progress wrapper
    DiffusionProgressWrapper wrapper = {.callback = progress_callback, .user_data = user_data};

    rac_result_t result = rac_diffusion_platform_generate_with_progress(
        handle, &platform_options, platform_diffusion_progress_adapter, &wrapper, &platform_result);

    if (result == RAC_SUCCESS) {
        out_result->image_data = platform_result.image_data;
        out_result->image_size = platform_result.image_size;
        out_result->width = platform_result.width;
        out_result->height = platform_result.height;
        out_result->seed_used = platform_result.seed_used;
        out_result->safety_flagged = platform_result.safety_triggered;
        out_result->error_code = RAC_SUCCESS;
    }

    return result;
}

// Get info
static rac_result_t platform_diffusion_vtable_get_info(void* impl, rac_diffusion_info_t* out_info) {
    (void)impl;
    if (!out_info)
        return RAC_ERROR_NULL_POINTER;

    out_info->is_ready = RAC_TRUE;
    out_info->current_model = nullptr;
    out_info->model_variant = RAC_DIFFUSION_MODEL_SD_1_5;
    out_info->supports_text_to_image = RAC_TRUE;
    out_info->supports_image_to_image = RAC_TRUE;
    out_info->supports_inpainting = RAC_TRUE;
    out_info->safety_checker_enabled = RAC_TRUE;
    out_info->max_width = 1024;
    out_info->max_height = 1024;

    return RAC_SUCCESS;
}

// Get capabilities
static uint32_t platform_diffusion_vtable_get_capabilities(void* impl) {
    (void)impl;
    return RAC_DIFFUSION_CAP_TEXT_TO_IMAGE | RAC_DIFFUSION_CAP_IMAGE_TO_IMAGE |
           RAC_DIFFUSION_CAP_INPAINTING | RAC_DIFFUSION_CAP_INTERMEDIATE_IMAGES |
           RAC_DIFFUSION_CAP_SAFETY_CHECKER;
}

// Cancel
static rac_result_t platform_diffusion_vtable_cancel(void* impl) {
    if (!impl)
        return RAC_ERROR_NULL_POINTER;

    RAC_LOG_DEBUG(LOG_CAT, "Diffusion cancel via Swift");
    return rac_diffusion_platform_cancel(static_cast<rac_diffusion_platform_handle_t>(impl));
}

// Cleanup (no-op)
static rac_result_t platform_diffusion_vtable_cleanup(void* impl) {
    (void)impl;
    return RAC_SUCCESS;
}

// Destroy
static void platform_diffusion_vtable_destroy(void* impl) {
    if (impl) {
        RAC_LOG_DEBUG(LOG_CAT, "Diffusion destroy via Swift");
        rac_diffusion_platform_destroy(static_cast<rac_diffusion_platform_handle_t>(impl));
    }
}

// v3 Phase B7: Platform Diffusion `create` adapter (CoreML Diffusion).
static rac_result_t platform_diffusion_create_impl(const char* model_id,
                                                   const char* /*config_json*/, void** out_impl) {
    if (!out_impl)
        return RAC_ERROR_NULL_POINTER;
    *out_impl = nullptr;

    const auto* callbacks = rac_platform_diffusion_get_callbacks();
    if (!callbacks || !callbacks->create) {
        RAC_LOG_ERROR(LOG_CAT, "Diffusion create: Swift callbacks not registered");
        return RAC_ERROR_NOT_SUPPORTED;
    }

    RAC_LOG_INFO(LOG_CAT, "Creating CoreML Diffusion service via Swift: model=%s",
                 model_id ? model_id : "(default)");

    rac_diffusion_platform_config_t config = {};
    config.model_variant = RAC_DIFFUSION_MODEL_SD_1_5;
    config.enable_safety_checker = RAC_TRUE;
    config.max_memory_mb = 0;
    config.compute_units = 0;
    rac_handle_t backend_handle = callbacks->create(model_id, &config, callbacks->user_data);
    if (!backend_handle) {
        RAC_LOG_ERROR(LOG_CAT, "Swift diffusion create callback returned null");
        return RAC_ERROR_UNKNOWN;
    }
    *out_impl = backend_handle;
    return RAC_SUCCESS;
}
}  // namespace

extern "C" const rac_diffusion_service_ops_t g_platform_diffusion_ops = {
    .initialize = platform_diffusion_vtable_initialize,
    .generate = platform_diffusion_vtable_generate,
    .generate_with_progress = platform_diffusion_vtable_generate_with_progress,
    .get_info = platform_diffusion_vtable_get_info,
    .get_capabilities = platform_diffusion_vtable_get_capabilities,
    .cancel = platform_diffusion_vtable_cancel,
    .cleanup = platform_diffusion_vtable_cleanup,
    .destroy = platform_diffusion_vtable_destroy,
    .create = platform_diffusion_create_impl,
};

namespace {

// =============================================================================
// REGISTRY STATE
// =============================================================================

struct PlatformRegistryState {
    std::mutex mutex;
    bool registered = false;
};

PlatformRegistryState& get_state() {
    static PlatformRegistryState state;
    return state;
}

// v3 Phase B7: 3 legacy rac_service_request_t can_handle/create factories
// removed (platform_llm_can_handle/create, platform_tts_can_handle/create,
// platform_diffusion_can_handle/create). Framework/model-format gating for
// RAC_FRAMEWORK_FOUNDATION_MODELS, RAC_FRAMEWORK_SYSTEM_TTS, and
// RAC_FRAMEWORK_COREML (.mlmodelc / .mlpackage) is now encoded in
// g_platform_engine_vtable.metadata in rac_plugin_entry_platform.cpp.
// Backend impl allocation goes through the per-ops create adapters
// above (platform_{llm,tts,diffusion}_create_impl). The CoreML-vs-ONNX
// directory-scan disambiguation previously in platform_diffusion_can_handle
// is now redundant because the router picks via model format — .mlmodelc
// maps to coreml, .onnx maps to onnx, so the two plugins don't collide.

// =============================================================================
// BUILT-IN MODEL REGISTRATION
// =============================================================================

#if defined(__APPLE__)
void register_coreml_diffusion_entry() {
    rac_model_registry* registry = rac_get_model_registry();
    if (registry == nullptr) {
        return;
    }

    rac_model_info_t model = {};
    model.id = strdup("coreml-diffusion");
    model.name = strdup("CoreML Diffusion");
    model.local_path = strdup("builtin://coreml-diffusion");
    model.description = strdup(
        "Platform's Stable Diffusion implementation using Core ML. "
        "Provides text-to-image, image-to-image, and inpainting capabilities.");

    if (!model.id || !model.name || !model.local_path || !model.description) {
        RAC_LOG_ERROR(LOG_CAT, "OOM registering coreml-diffusion model");
        free(model.id);
        free(model.name);
        free(model.local_path);
        free(model.description);
        return;
    }

    model.category = RAC_MODEL_CATEGORY_IMAGE_GENERATION;
    model.format = RAC_MODEL_FORMAT_COREML;
    model.framework = RAC_FRAMEWORK_COREML;
    model.download_url = nullptr;
    model.artifact_info.kind = RAC_ARTIFACT_KIND_BUILT_IN;
    model.download_size = 0;
    model.memory_required = 4000000000;  // ~4GB for SD 1.5
    model.context_length = 0;
    model.supports_thinking = RAC_FALSE;
    model.tags = nullptr;
    model.tag_count = 0;
    model.source = RAC_MODEL_SOURCE_LOCAL;

    rac_result_t result = rac_model_registry_save(registry, &model);
    if (result == RAC_SUCCESS) {
        RAC_LOG_INFO(LOG_CAT, "Registered built-in model: %s", model.id);
    }

    free(model.id);
    free(model.name);
    free(model.local_path);
    free(model.description);
}

void register_foundation_models_entry() {
    rac_model_registry* registry = rac_get_model_registry();
    if (registry == nullptr) {
        RAC_LOG_WARNING(LOG_CAT, "Cannot register built-in model: registry not available");
        return;
    }

    rac_model_info_t model = {};
    model.id = strdup("foundation-models-default");
    model.name = strdup("Platform LLM");
    model.local_path = strdup("builtin://foundation-models");
    model.description = strdup(
        "Platform's built-in language model. "
        "Uses the device's native AI capabilities when available.");

    if (!model.id || !model.name || !model.local_path || !model.description) {
        RAC_LOG_ERROR(LOG_CAT, "OOM registering foundation-models-default model");
        free(model.id);
        free(model.name);
        free(model.local_path);
        free(model.description);
        return;
    }

    model.category = RAC_MODEL_CATEGORY_LANGUAGE;
    model.format = RAC_MODEL_FORMAT_UNKNOWN;
    model.framework = RAC_FRAMEWORK_FOUNDATION_MODELS;
    model.download_url = nullptr;
    model.artifact_info.kind = RAC_ARTIFACT_KIND_BUILT_IN;
    model.download_size = 0;
    model.memory_required = 0;
    model.context_length = 4096;
    model.supports_thinking = RAC_FALSE;
    model.tags = nullptr;
    model.tag_count = 0;
    model.source = RAC_MODEL_SOURCE_LOCAL;

    rac_result_t result = rac_model_registry_save(registry, &model);
    if (result == RAC_SUCCESS) {
        RAC_LOG_INFO(LOG_CAT, "Registered built-in model: %s", model.id);
    }

    free(model.id);
    free(model.name);
    free(model.local_path);
    free(model.description);
}
#endif  // defined(__APPLE__)

void register_system_tts_entry() {
    rac_model_registry* registry = rac_get_model_registry();
    if (registry == nullptr) {
        return;
    }

    rac_model_info_t model = {};
    model.id = strdup("system-tts");
    model.name = strdup("Platform TTS");
    model.local_path = strdup("builtin://system-tts");
    model.description = strdup("Platform's built-in Text-to-Speech using native synthesis.");

    if (!model.id || !model.name || !model.local_path || !model.description) {
        RAC_LOG_ERROR(LOG_CAT, "OOM registering system-tts model");
        free(model.id);
        free(model.name);
        free(model.local_path);
        free(model.description);
        return;
    }

    model.category = RAC_MODEL_CATEGORY_SPEECH_SYNTHESIS;
    model.format = RAC_MODEL_FORMAT_UNKNOWN;
    model.framework = RAC_FRAMEWORK_SYSTEM_TTS;
    model.download_url = nullptr;
    model.artifact_info.kind = RAC_ARTIFACT_KIND_BUILT_IN;
    model.download_size = 0;
    model.memory_required = 0;
    model.context_length = 0;
    model.supports_thinking = RAC_FALSE;
    model.tags = nullptr;
    model.tag_count = 0;
    model.source = RAC_MODEL_SOURCE_LOCAL;

    rac_result_t result = rac_model_registry_save(registry, &model);
    if (result == RAC_SUCCESS) {
        RAC_LOG_INFO(LOG_CAT, "Registered built-in model: %s", model.id);
    }

    free(model.id);
    free(model.name);
    free(model.local_path);
    free(model.description);
}

}  // namespace

// =============================================================================
// REGISTRATION API
// =============================================================================

extern "C" {

rac_result_t rac_backend_platform_register(void) {
    auto& state = get_state();
    std::lock_guard<std::mutex> lock(state.mutex);

    if (state.registered) {
        return RAC_ERROR_MODULE_ALREADY_REGISTERED;
    }

    // v3 Phase B7: plugin registration for the platform primitives via
    // rac_plugin_entry_platform() — see
    // core/src/features/platform/rac_plugin_entry_platform.cpp.
#if defined(__APPLE__)
    register_foundation_models_entry();
    register_coreml_diffusion_entry();
#endif
    register_system_tts_entry();

    state.registered = true;
    RAC_LOG_INFO(LOG_CAT,
                 "Platform backend registered successfully (module_register + "
                 "built-in models; plugin registration via rac_plugin_entry_platform)");
    return RAC_SUCCESS;
}

rac_result_t rac_backend_platform_unregister(void) {
    auto& state = get_state();
    std::lock_guard<std::mutex> lock(state.mutex);

    if (!state.registered) {
        return RAC_ERROR_MODULE_NOT_FOUND;
    }

    state.registered = false;
    RAC_LOG_INFO(LOG_CAT, "Platform backend unregistered");
    return RAC_SUCCESS;
}

}  // extern "C"

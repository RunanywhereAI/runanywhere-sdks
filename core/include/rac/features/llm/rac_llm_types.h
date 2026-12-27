/**
 * @file rac_llm_types.h
 * @brief RunAnywhere Commons - LLM Types and Data Structures
 *
 * C port of Swift's LLM Models from:
 * Sources/RunAnywhere/Features/LLM/Models/LLMGenerationOptions.swift
 * Sources/RunAnywhere/Features/LLM/Models/LLMGenerationResult.swift
 *
 * This header defines data structures only. For the service interface,
 * see rac_llm_service.h.
 *
 * Classification (see docs/CPP_PROTO_OWNERSHIP.md):
 *   - Public structs/callbacks (rac_llm_config_t, rac_llm_options_t,
 *     rac_llm_result_t, rac_llm_info_t, rac_llm_stream_callback_fn):
 *     `delete after SDK migration`.
 *     Replaced by serialized runanywhere.v1.LLMGenerateRequest /
 *     LLMGenerationResult / LLMStreamEvent bytes via rac_llm_*_proto and
 *     rac_llm_set_stream_proto_callback in rac_llm_stream.h.
 *   - rac_llm_result_free: `internal` C-side memory helper kept while the
 *     struct callbacks remain.
 */

#ifndef RAC_LLM_TYPES_H
#define RAC_LLM_TYPES_H

#include "rac/core/rac_types.h"
#include "rac/rac_defaults_generated.h"

#ifdef __cplusplus
extern "C" {
#endif

// =============================================================================
// CONFIGURATION - Mirrors Swift's LLMConfiguration
// =============================================================================

/**
 * @brief LLM component configuration
 *
 * Mirrors Swift's LLMConfiguration struct exactly.
 * See: Sources/RunAnywhere/Features/LLM/Models/LLMConfiguration.swift
 */
typedef struct rac_llm_config {
    /** Model ID (optional - uses default if NULL) */
    const char* model_id;

    /** Preferred framework for generation (use RAC_FRAMEWORK_UNKNOWN for auto) */
    int32_t preferred_framework;

    /** Context length - max tokens the model can handle (default: 2048) */
    int32_t context_length;

    /** Temperature for sampling (0.0 - 2.0, default: 0.7) */
    float temperature;

    /** Maximum tokens to generate (default: 100) */
    int32_t max_tokens;

    /** System prompt for generation (can be NULL) */
    const char* system_prompt;

    /** Enable streaming mode (default: true) */
    rac_bool_t streaming_enabled;
} rac_llm_config_t;

/**
 * @brief Default LLM configuration
 */
static const rac_llm_config_t RAC_LLM_CONFIG_DEFAULT = {.model_id = RAC_NULL,
                                                        .preferred_framework =
                                                            99,  // RAC_FRAMEWORK_UNKNOWN
                                                        .context_length = 2048,
                                                        .temperature = 0.7f,
                                                        .max_tokens = 100,
                                                        .system_prompt = RAC_NULL,
                                                        .streaming_enabled = RAC_TRUE};

// =============================================================================
// OPTIONS - Mirrors Swift's LLMGenerationOptions
// =============================================================================

/**
 * @brief LLM generation options
 *
 * Mirrors Swift's LLMGenerationOptions struct exactly.
 * See: Sources/RunAnywhere/Features/LLM/Models/LLMGenerationOptions.swift
 */
typedef struct rac_llm_options {
    /** Maximum number of tokens to generate (default: 100) */
    int32_t max_tokens;

    /** Temperature for sampling (0.0 - 2.0, default: 0.8) */
    float temperature;

    /** Top-p sampling parameter (default: 1.0) */
    float top_p;

    /** Stop sequences (null-terminated array, can be NULL) */
    const char* const* stop_sequences;
    size_t num_stop_sequences;

    /** Enable streaming mode (default: false) */
    rac_bool_t streaming_enabled;

    /** System prompt (can be NULL) */
    const char* system_prompt;

    /** Top-k sampling parameter (idl/llm_options.proto:55). 0 = disabled. */
    int32_t top_k;

    /** Repetition penalty (idl/llm_options.proto:59). 1.0 = no penalty. */
    float repetition_penalty;

    /** OpenAI-style frequency penalty (idl/llm_options.proto:100). 0.0 = disabled. */
    float frequency_penalty;

    /** OpenAI-style presence penalty (idl/llm_options.proto:101). 0.0 = disabled. */
    float presence_penalty;

    /** Minimum-probability sampling (idl/llm_options.proto `min_p`). 0.0 = disabled;
     *  RAC_LLM_OPTIONS_DEFAULT uses the IDL's annotated default (0.05). */
    float min_p;

    /** Deterministic sampling seed (idl/llm_options.proto:97). 0 = backend default. */
    int64_t seed;

    /** Grammar / constrained-decoding rule text, GBNF (can be NULL). */
    const char* grammar;

    /** Per-request backend thread hint (idl/llm_options.proto:119). 0 = backend default. */
    int32_t n_threads;

    /**
     * When RAC_TRUE, suppress the model's thinking phase for this generation
     * (idl/thinking_tag_pattern.proto REASONING_MODE_OFF). An engine that can
     * do so uses the switch in the model's chat template; for the others
     * commons prepends the "/no_think" directive. A model without either keeps
     * thinking, and its reasoning is taken out of the reply.
     * RAC_FALSE = normal thinking.
     * Appended at the end of the struct so zero-initialized callers default to
     * RAC_FALSE (thinking enabled).
     */
    rac_bool_t disable_thinking;

    /**
     * Prior conversation turns as alternating user,assistant strings in
     * chronological order, EXCLUDING system_prompt and the current prompt. An
     * engine that owns its chat template (e.g. QHexRT) renders {system_prompt,
     * history, prompt} from the model's markers; engines that don't ignore it.
     * NULL / 0 = single-turn. Appended at the end of the struct so
     * zero-initialized callers default to no history.
     */
    const char* const* history;
    int32_t n_history;

    /**
     * When RAC_TRUE, ask for thinking on a model that can do it but does not by
     * default, such as Gemma 4 or Qwen 3.5 (REASONING_MODE_ON). RAC_FALSE
     * leaves the choice to the model. disable_thinking wins over it.
     *
     * No RAC_PLUGIN_API_VERSION bump: on 64-bit targets the field sits in what
     * was tail padding, so neither the size nor any offset changed, and an
     * engine that does not know it keeps the model's default.
     */
    rac_bool_t request_thinking;
} rac_llm_options_t;

/**
 * @brief Default LLM generation options
 *
 * The sampling values come from the `rac_default` annotations on
 * runanywhere.v1.LLMGenerationOptions, via the generated
 * rac_defaults_generated.h. Editing a number here would desynchronize C++ from
 * the five platform SDKs, which generate their own defaults() from the same
 * annotations — change idl/llm_options.proto instead.
 *
 * min_p is annotated too (0.05, on by default like top_k and repeat_penalty to
 * match llama.cpp/Ollama), so it uses the generated macro the same way
 * RAC_VLM_OPTIONS_DEFAULT does. Fields with no annotation default to the proto's
 * documented "unset / disabled" sentinels: frequency/presence=0.0, seed=0, no
 * grammar, n_threads=0. Engines apply each only when its non-disabled value is
 * present.
 */
static const rac_llm_options_t RAC_LLM_OPTIONS_DEFAULT = {
    .max_tokens = RAC_DEFAULT_LLM_GENERATION_OPTIONS_MAX_OUTPUT_TOKENS,
    .temperature = RAC_DEFAULT_LLM_GENERATION_OPTIONS_TEMPERATURE,
    .top_p = RAC_DEFAULT_LLM_GENERATION_OPTIONS_TOP_P,
    .stop_sequences = RAC_NULL,
    .num_stop_sequences = 0,
    .streaming_enabled = RAC_FALSE,
    .system_prompt = RAC_NULL,
    .top_k = RAC_DEFAULT_LLM_GENERATION_OPTIONS_TOP_K,
    .repetition_penalty = RAC_DEFAULT_LLM_GENERATION_OPTIONS_REPEAT_PENALTY,
    .frequency_penalty = 0.0f,
    .presence_penalty = 0.0f,
    .min_p = RAC_DEFAULT_LLM_GENERATION_OPTIONS_MIN_P,
    .seed = 0,
    .grammar = RAC_NULL,
    .n_threads = 0,
    .disable_thinking = RAC_FALSE,
    .history = RAC_NULL,
    .n_history = 0,
    .request_thinking = RAC_FALSE};

// =============================================================================
// RESULT - Mirrors Swift's LLMGenerationResult
// =============================================================================

/**
 * @brief Engine-reported token totals for the most recent LLM stream.
 *
 * Engines populate this from their tokenizer/runtime after generation.
 * Commons marks fallback estimates through TokenUsage.counts_estimated when
 * `rac_llm_service_ops_t::get_stream_token_counts` is NULL or fails.
 */
typedef struct rac_llm_token_counts {
    int32_t prompt_tokens;
    int32_t completion_tokens;
    /** Prompt tokens reused from cache; included in prompt_tokens. */
    int32_t cached_prompt_tokens;
} rac_llm_token_counts_t;

/**
 * @brief LLM generation result
 */
typedef struct rac_llm_result {
    /** Generated text (owned, must be freed with rac_free) */
    char* text;

    /** Number of tokens in prompt */
    int32_t prompt_tokens;

    /** Number of tokens generated */
    int32_t completion_tokens;

    /** Total tokens (prompt + completion) */
    int32_t total_tokens;

    /** Time to first token in milliseconds */
    int64_t time_to_first_token_ms;

    /** Prompt eval (prefill) time in milliseconds */
    int64_t prompt_eval_time_ms;

    /** Total generation time in milliseconds */
    int64_t total_time_ms;

    /** Tokens per second */
    float tokens_per_second;
} rac_llm_result_t;

// =============================================================================
// INFO - Mirrors Swift's LLMService properties
// =============================================================================

/**
 * @brief LLM service handle info
 *
 * Mirrors Swift's LLMService properties.
 */
typedef struct rac_llm_info {
    /** Whether the service is ready for generation (isReady) */
    rac_bool_t is_ready;

    /** Current model identifier (currentModel, can be NULL) */
    const char* current_model;

    /** Context length (contextLength, 0 if unknown) */
    int32_t context_length;

    /** Whether streaming is supported (supportsStreaming) */
    rac_bool_t supports_streaming;
} rac_llm_info_t;

// =============================================================================
// STREAM TOKEN COUNTS (ABI v9)
// =============================================================================

// =============================================================================
// CALLBACKS
// =============================================================================

/**
 * @brief LLM streaming callback
 *
 * Called for each UTF-8-safe text run generated by the model during streaming, and once more with
 * `is_final=true` when the engine reports a genuine terminal (EOS / stop /
 * length / cancel / error). Non-final calls pass `finish_reason=NULL`; the
 * terminal call passes an OpenAI-style reason string ("stop", "length",
 * "cancelled", "error", or "unknown"). `token` may be empty on the terminal
 * call.
 *
 * @param token The generated text run string (may be empty on the final call)
 * @param is_final RAC_TRUE on the terminal event
 * @param finish_reason NULL until final; then a NUL-terminated reason string
 * @param tokens_in_delta Engine-reported token count represented by this
 *        callback. May be >1 when the backend coalesces tokens (e.g. stop-
 *        sequence buffering). Pass 0 when the engine cannot count.
 * @param user_data User-provided context
 * @return RAC_TRUE to continue, RAC_FALSE to stop generation
 */
typedef rac_bool_t (*rac_llm_stream_callback_fn)(const char* token, rac_bool_t is_final,
                                                 const char* finish_reason, int32_t tokens_in_delta,
                                                 void* user_data);

// =============================================================================
// MEMORY MANAGEMENT
// =============================================================================

/**
 * @brief Free LLM result resources
 *
 * @param result Result to free (can be NULL)
 */
RAC_API void rac_llm_result_free(rac_llm_result_t* result);

#ifdef __cplusplus
}
#endif

#endif /* RAC_LLM_TYPES_H */

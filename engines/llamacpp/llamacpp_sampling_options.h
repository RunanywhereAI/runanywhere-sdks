#ifndef RUNANYWHERE_LLAMACPP_SAMPLING_OPTIONS_H
#define RUNANYWHERE_LLAMACPP_SAMPLING_OPTIONS_H

/**
 * Maps rac_llm_options_t onto the llama.cpp engine's TextGenerationRequest.
 *
 * Kept in a header so the mapping can be unit tested without model weights
 * (engines/llamacpp/tests/test_llamacpp_sampling_options.cpp).
 */

#include "llamacpp_backend.h"

#include "rac/features/llm/rac_llm_types.h"

namespace runanywhere {
namespace llamacpp_internal {

// Copy the proto-exposed sampling knobs from the C ABI options
// struct onto the internal TextGenerationRequest. max_tokens / temperature /
// top_p / system_prompt / stop_sequences are handled inline per call site (each
// also logs them); this centralizes the remaining sampling fields so every
// generation entry point (generate / generate_stream / *_with_timing /
// from_context) threads top_k, repetition_penalty, the OpenAI-style penalties,
// min_p, seed, n_threads, and grammar identically.
inline void apply_extended_sampling_options(const rac_llm_options_t* options,
                                            TextGenerationRequest* request) {
    if (options == nullptr || request == nullptr) {
        return;
    }
    // 0 is a valid top_k: it turns the top-k sampler off (rac_llm_types.h,
    // and build_sampler_chain only adds it for top_k > 0). A negative value
    // keeps the default.
    if (options->top_k >= 0) {
        request->top_k = options->top_k;
    }
    if (options->repetition_penalty > 0.0f) {
        request->repetition_penalty = options->repetition_penalty;
    }
    request->frequency_penalty = options->frequency_penalty;
    request->presence_penalty = options->presence_penalty;
    request->min_p = options->min_p;
    request->seed = options->seed;
    request->n_threads = options->n_threads;
    request->disable_thinking = options->disable_thinking == RAC_TRUE;
    if (options->grammar != nullptr && options->grammar[0] != '\0') {
        request->grammar = options->grammar;
    }

    // Multi-turn history: rac_llm_options_t.history is alternating user/assistant
    // strings (chronological, excluding system prompt + current prompt). Render
    // it into the chat message list so the model sees prior turns. The current
    // prompt is appended as the final user message because build_prompt() prefers
    // `messages` over the raw `prompt` when messages is non-empty.
    if (options->history != nullptr && options->n_history > 0) {
        request->messages.reserve(static_cast<size_t>(options->n_history) + 1);
        int32_t accepted_history_entries = 0;
        for (int32_t i = 0; i < options->n_history; ++i) {
            if (options->history[i] == nullptr) {
                continue;
            }
            const char* role = (accepted_history_entries % 2 == 0) ? "user" : "assistant";
            request->messages.emplace_back(role, options->history[i]);
            ++accepted_history_entries;
        }
        if (!request->prompt.empty()) {
            request->messages.emplace_back("user", request->prompt);
        }
    }
}

}  // namespace llamacpp_internal
}  // namespace runanywhere

#endif  // RUNANYWHERE_LLAMACPP_SAMPLING_OPTIONS_H

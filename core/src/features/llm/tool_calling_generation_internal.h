#ifndef RAC_FEATURES_LLM_TOOL_CALLING_GENERATION_INTERNAL_H
#define RAC_FEATURES_LLM_TOOL_CALLING_GENERATION_INTERNAL_H

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "features/llm/llm_thinking_directive_internal.h"
#include "features/llm/llm_thinking_stream_internal.h"
#include "features/llm/llm_thinking_tags_internal.h"
#include "features/llm/rac_llm_lifecycle_bridge.h"
#include "features/llm/tool_calling_key_repair_internal.h"
#include "features/llm/utf8_internal.h"
#include "rac/features/llm/rac_llm_service.h"
#include "rac/features/llm/rac_llm_thinking.h"
#include "rac/features/llm/rac_llm_types.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "sdk_events.pb.h"
#include "tool_calling.pb.h"

#include "infrastructure/events/sdk_event_publish.h"
#endif

namespace rac::llm::tool_calling {

struct GenerationState {
    int32_t max_tokens = 0;
    float temperature = 0.0f;
    float top_p = 0.0f;
    std::string system_prompt;
    // Optional per-step stop marker. The synchronous generate call only
    // borrows this string, so it is safe to expose through rac_llm_options_t.
    std::string stop_sequence;
    bool disable_thinking = false;
    bool thinking_tags_resolved = false;
    std::string thinking_open_tag;
    std::string thinking_close_tag;
    // Prior conversation turns as a flat alternating list [user0, asst0, ...],
    // EXCLUDING the current turn. Owned here (not borrowed) so it survives the
    // GenerationState copies the loop makes per step / for follow-ups; each
    // run_generate_once flattens it into rac_llm_options_t.history. Unlike
    // llm_module's history normalizer, this is already current-turn-free and
    // pre-alternated, so run_generate_once forwards it as-is (no trailing pop).
    std::vector<std::string> history;
    // Pre-built grammar dialects (TC-1 + RUN-80). Empty = unconstrained.
    // Built via build_tool_call_grammar(); scoped per turn by clearing both
    // when tools are not live. run_generate_once attaches the dialect that
    // matches the acquired engine (supports_grammar → qhexrt, else gbnf).
    // Two dialects because llamacpp and qhexrt read rac_llm_options_t.grammar
    // with incompatible conventions (raw GBNF vs kind-prefixed toolcall:).
    std::string grammar_gbnf;
    std::string grammar_qhexrt;
};

struct GenerationCancelBinding {
    std::mutex* active_ref_mu = nullptr;
    LifecycleLlmRef** active_ref = nullptr;
    std::atomic<bool>* cancel_requested = nullptr;
    bool* generation_started = nullptr;  // guarded by active_ref_mu
};

inline void split_display_text_and_thinking(const std::string& raw_text, std::string* out_text,
                                            std::string* out_thinking,
                                            const GenerationState& generation) {
    const char* response = nullptr;
    size_t response_len = 0;
    const char* thinking = nullptr;
    size_t thinking_len = 0;
    if (rac_llm_extract_thinking_with_tags(
            raw_text.c_str(),
            generation.thinking_open_tag.empty() ? nullptr : generation.thinking_open_tag.c_str(),
            generation.thinking_close_tag.empty() ? nullptr : generation.thinking_close_tag.c_str(),
            &response, &response_len, &thinking, &thinking_len) != RAC_SUCCESS) {
        if (out_text) {
            *out_text = raw_text;
        }
        if (out_thinking) {
            out_thinking->clear();
        }
        return;
    }

    if (out_text) {
        *out_text = response ? std::string(response, response_len) : std::string();
    }
    if (out_thinking) {
        *out_thinking =
            (thinking && thinking_len > 0) ? std::string(thinking, thinking_len) : std::string();
    }
}

/** True when `at` lies between a tool-call opening tag and its closing tag. A closing tag
 *  is missing when it was also the stop sequence; prose that only names the opening tag is
 *  followed by another opening tag instead. */
inline bool inside_tool_call(const std::string& text, size_t at) {
    static constexpr std::pair<const char*, const char*> kEnvelopes[] = {
        {"<tool_call>", "</tool_call>"}, {"<|tool_call_start|>", "<|tool_call_end|>"}};
    for (const auto& [open, close] : kEnvelopes) {
        const size_t opened = text.rfind(open, at);
        if (opened == std::string::npos || text.find(close, opened) < at) {
            continue;
        }
        const size_t next_open = text.find(open, at);
        if (next_open == std::string::npos || text.find(close, at) < next_open) {
            return true;
        }
    }
    return false;
}

/** Where the answer starts when the prompt already opened the reasoning, so the reply holds
 *  only the closing tag. 0 when that is not the case. */
inline size_t prefilled_reasoning_end(const std::string& text,
                                      const std::vector<ThinkingTagPair>& tag_pairs) {
    size_t open_at = std::string::npos;
    size_t close_at = std::string::npos;
    size_t end = 0;
    for (const auto& tags : tag_pairs) {
        open_at = std::min(open_at, text.find(tags.open));
        const size_t at = text.find(tags.close);
        if (at < close_at) {
            close_at = at;
            end = at + tags.close.size();
        }
    }
    return close_at < open_at && !inside_tool_call(text, close_at) ? end : 0;
}

/** The part of a reply that may hold a tool call: everything after the reasoning it opens with.
 *
 *  A reasoning model can draft calls while it thinks (Muse Glimmer repeats the whole
 *  `<tool_call>` format), and a draft must never run. Only reasoning at the start is
 *  dropped, so a thinking tag inside a call's own arguments is passed on unchanged.
 *  Grammar backends write a bare call without an envelope and keep the full split. */
inline std::string tool_call_text(const std::string& raw_text, bool grammar_backend,
                                  const GenerationState& generation) {
    if (grammar_backend) {
        std::string body;
        std::string thinking;
        split_display_text_and_thinking(raw_text, &body, &thinking, generation);
        return body;
    }

    std::vector<ThinkingTagPair> tag_pairs = default_thinking_tag_pairs();
    if (!generation.thinking_open_tag.empty() && !generation.thinking_close_tag.empty()) {
        tag_pairs.push_back({generation.thinking_open_tag, generation.thinking_close_tag});
    }
    size_t start = prefilled_reasoning_end(raw_text, tag_pairs);
    for (;;) {
        const size_t first = raw_text.find_first_not_of(" \t\r\n", start);
        if (first == std::string::npos) {
            return raw_text.substr(start);
        }
        const auto opened =
            std::find_if(tag_pairs.begin(), tag_pairs.end(), [&](const auto& tags) {
                return raw_text.compare(first, tags.open.size(), tags.open) == 0;
            });
        if (opened == tag_pairs.end()) {
            return raw_text.substr(start);
        }
        const size_t close = raw_text.find(opened->close, first + opened->open.size());
        if (close == std::string::npos) {
            return {};  // Cut off while thinking: there is no answer to read.
        }
        start = close + opened->close.size();
    }
}

#if defined(RAC_HAVE_PROTOBUF)
inline GenerationState generation_for_tool_step(const GenerationState& base, uint32_t iteration,
                                                bool has_tool_choice,
                                                runanywhere::v1::ToolChoiceMode tool_choice,
                                                runanywhere::v1::ToolCallFormatName format) {
    GenerationState step = base;
    // Grammar lifetime is owned by the run-loop / session via
    // tool_grammar_constrained_this_turn (clear when tools are not live,
    // including pure synthesis turns). Do NOT unconditionally clear here on
    // iteration > 1 — that would drop grammar when keep_tools_available keeps
    // tools live across multiple decision turns.
    const bool forced_decision = iteration == 1 && has_tool_choice &&
                                 tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC;
    if (!forced_decision) {
        return step;
    }
    step.max_tokens = 192;
    step.temperature = 0.0f;
    step.top_p = 1.0f;
    step.disable_thinking = true;
    step.stop_sequence = format == runanywhere::v1::TOOL_CALL_FORMAT_NAME_LFM2 ? "<|tool_call_end|>"
                                                                               : "</tool_call>";
    return step;
}

inline void set_display_text_and_thinking(runanywhere::v1::ToolCallingResult* result,
                                          const std::string& raw_text,
                                          const GenerationState& generation) {
    if (!result) {
        return;
    }

    std::string display_text;
    std::string thinking_content;
    split_display_text_and_thinking(raw_text, &display_text, &thinking_content, generation);
    result->set_text(display_text);
    if (!thinking_content.empty()) {
        result->set_thinking_content(thinking_content);
    } else {
        result->clear_thinking_content();
    }
}
#endif

inline void publish_generation_completed_event(
    const LifecycleLlmRef& ref, const rac_llm_result_t& raw,
#if defined(RAC_HAVE_PROTOBUF)
    runanywhere::v1::EventDestination destination = runanywhere::v1::EVENT_DESTINATION_UNSPECIFIED
#else
    int destination = 0
#endif
) {
#if defined(RAC_HAVE_PROTOBUF)
    // Tool-calling generate calls still need the canonical LLM telemetry path.
    runanywhere::v1::SDKEvent llm_event;
    if (destination != runanywhere::v1::EVENT_DESTINATION_UNSPECIFIED) {
        llm_event.set_destination(destination);
    }
    auto* gen = llm_event.mutable_generation();
    gen->set_kind(runanywhere::v1::GENERATION_EVENT_KIND_COMPLETED);
    if (ref.model_id != nullptr && ref.model_id[0] != '\0') {
        gen->set_model_id(ref.model_id);
    }
    if (raw.completion_tokens > 0) {
        gen->set_output_tokens(raw.completion_tokens);
    }
    if (raw.prompt_tokens > 0) {
        gen->set_input_tokens(raw.prompt_tokens);
    }
    if (raw.tokens_per_second > 0.0f) {
        gen->set_tokens_per_second(raw.tokens_per_second);
    }
    if (raw.time_to_first_token_ms > 0) {
        gen->set_time_to_first_token_ms(raw.time_to_first_token_ms);
    }
    (void)rac::events::publish(llm_event, runanywhere::v1::SDK_COMPONENT_LLM,
                               runanywhere::v1::EVENT_CATEGORY_LLM);
#else
    (void)ref;
    (void)raw;
    (void)destination;
#endif
}

// Aggregates the tool-calling loop's inner generations into ONE telemetry row
// per logical request. Per-iteration completed events go PUBLIC-only (UI parity);
// without this a single tool-calling request landed N unpaired "completed"
// telemetry rows — one per loop iteration.
struct GenerationTelemetryAgg {
    int64_t input_tokens{0};
    int64_t output_tokens{0};
    double tokens_per_second{0.0};
    int64_t time_to_first_token_ms{0};
    uint32_t generations{0};
    std::string model_id;
};

inline void publish_tool_loop_telemetry(const GenerationTelemetryAgg& agg) {
#if defined(RAC_HAVE_PROTOBUF)
    if (agg.generations == 0) {
        return;
    }
    runanywhere::v1::SDKEvent event;
    // Telemetry-only: the per-iteration PUBLIC events already served consumers.
    event.set_destination(runanywhere::v1::EVENT_DESTINATION_TELEMETRY);
    (*event.mutable_properties())["iterations"] = std::to_string(agg.generations);
    auto* gen = event.mutable_generation();
    gen->set_kind(runanywhere::v1::GENERATION_EVENT_KIND_COMPLETED);
    if (!agg.model_id.empty()) {
        gen->set_model_id(agg.model_id);
    }
    if (agg.output_tokens > 0) {
        gen->set_output_tokens(static_cast<int32_t>(agg.output_tokens));
    }
    if (agg.input_tokens > 0) {
        gen->set_input_tokens(static_cast<int32_t>(agg.input_tokens));
    }
    if (agg.tokens_per_second > 0.0) {
        gen->set_tokens_per_second(agg.tokens_per_second);
    }
    if (agg.time_to_first_token_ms > 0) {
        gen->set_time_to_first_token_ms(agg.time_to_first_token_ms);
    }
    (void)rac::events::publish(event, runanywhere::v1::SDK_COMPONENT_LLM,
                               runanywhere::v1::EVENT_CATEGORY_LLM);
#else
    (void)agg;
#endif
}

#if defined(RAC_HAVE_PROTOBUF)
// Copies the loop's aggregated token counts onto the ToolCallingResult so a
// generate() that routed through the tool loop reports the same usage a non-tool
// generate would (the loop can span several LLM turns; agg sums them). Guarded
// by RAC_HAVE_PROTOBUF like the other ToolCallingResult writers here — the type
// is unavailable on protobuf-less builds (Emscripten defaults it off).
inline void set_tool_result_usage(runanywhere::v1::ToolCallingResult* result,
                                  const GenerationTelemetryAgg& agg) {
    if (!result || agg.generations == 0) {
        return;
    }
    auto* usage = result->mutable_usage();
    usage->set_input_tokens(static_cast<int32_t>(agg.input_tokens));
    usage->set_output_tokens(static_cast<int32_t>(agg.output_tokens));
    usage->set_total_tokens(static_cast<int32_t>(agg.input_tokens + agg.output_tokens));
    usage->set_decode_tokens_per_second(agg.tokens_per_second);
}
#endif  // RAC_HAVE_PROTOBUF

// Emits the aggregate on every loop exit path (success, tool failure, cancel).
struct ToolLoopTelemetryScope {
    GenerationTelemetryAgg agg;
    ToolLoopTelemetryScope() = default;
    ToolLoopTelemetryScope(const ToolLoopTelemetryScope&) = delete;
    ToolLoopTelemetryScope& operator=(const ToolLoopTelemetryScope&) = delete;
    ~ToolLoopTelemetryScope() { publish_tool_loop_telemetry(agg); }
};

// Whether this turn's decoding should be grammar-constrained to the live tool set.
// Returns false — leave decoding unconstrained — when tool calls are forbidden
// this turn (@p none_veto = tool_choice==NONE) or this is a pure synthesis turn
// (@p a_call_was_made and tools are not kept available). The run loop and the
// session are parallel implementations, so both derive their grammar-clearing
// decision from this ONE predicate to stay in lockstep.
inline bool tool_grammar_constrained_this_turn(bool none_veto, bool a_call_was_made,
                                               bool keep_tools_available) {
    if (none_veto) {
        return false;
    }
    if (a_call_was_made && !keep_tools_available) {
        return false;
    }
    return true;
}

// The device-proven system-prompt hint that stops small-model over-calling (RUN-80).
// Given a tool set but NO decision framing, a small model (e.g. Qwen3-0.6B) emits a tool
// call for EVERY prompt — even "what is the capital of France?". Framing the tool-use
// decision on the SYSTEM role (not the user turn, where the tool block already lives)
// makes the model abstain on general-knowledge asks while still calling when a tool IS
// needed. Verified on-device (S25 / v79, qwen3-0.6b): capital-of-France / who-wrote-Hamlet
// -> plain answer; weather-in-Tokyo / 45*12 -> get_weather / calculate. It is a universal
// instruction (the model may still call whenever a tool is genuinely required), so it is
// applied for EVERY engine on the AUTO tool-calling path — no engine loses capability.
inline const char* tool_decision_system_hint() {
    return "Tool use: call a tool only when the user's request genuinely requires it (for "
           "example live data such as the current weather, or performing a calculation). If "
           "you can answer from your own knowledge, reply directly in plain text and do not "
           "call any tool.";
}

// Append the tool-decision hint to @p system_prompt, PRESERVING any caller-set content
// (the app supplies its own system prompt; we add tool-use guidance without clobbering it —
// device-verified that a caller system prompt alone does NOT stop over-calling, but
// caller-prompt + this hint does). A blank base yields the bare hint (no leading newlines).
inline void append_tool_decision_hint(std::string* system_prompt) {
    if (!system_prompt) {
        return;
    }
    if (system_prompt->empty()) {
        *system_prompt = tool_decision_system_hint();
    } else {
        *system_prompt += "\n\n";
        *system_prompt += tool_decision_system_hint();
    }
}

// Whether this turn should carry the tool-decision hint. TRUE only on the AUTO decision
// path where the model itself chooses whether to call: tools are live this turn (same
// predicate as the grammar gate — @p tools_live_this_turn) AND the caller is not forcing a
// call (@p force_a_call = tool_choice REQUIRED/SPECIFIC), where an abstention hint would
// contradict the forced-call directive appended during prompt-build. The run loop and the
// session both derive their append decision from this ONE predicate to stay in lockstep.
inline bool tool_decision_hint_this_turn(bool tools_live_this_turn, bool force_a_call) {
    return tools_live_this_turn && !force_a_call;
}

#if defined(RAC_HAVE_PROTOBUF)
// Commons-owned unary finish-reason derivation (mirrors llm_module
// set_result_from_raw). Never inferred from tool_calls.size().
inline runanywhere::v1::FinishReason finish_reason_from_raw(const rac_llm_result_t& raw,
                                                            int32_t requested_max_tokens) {
    if (requested_max_tokens > 0 && raw.completion_tokens >= requested_max_tokens) {
        return runanywhere::v1::FINISH_REASON_LENGTH;
    }
    return runanywhere::v1::FINISH_REASON_STOP;
}
#endif

/**
 * @brief Runs one constrained generation step for the tool-calling loop.
 *
 * Applies the per-step sampling, grammar dialect, and history overrides on
 * @p generation, drives the loaded engine, and either copies the sanitized
 * output into @p out_response or reports the failure code through @p out_rc.
 * Ambiguous repaired-key collisions are rejected here, before the output is
 * copied or measured, so they can never reach a parser or an executor.
 *
 * @param generation Step options and cached thinking-tag state (in/out).
 * @param cancel_binding Handles exposed to rac_*_cancel while generating.
 * @param prompt Fully formatted prompt for this step.
 * @param out_response Sanitized model output on success (may be null).
 * @param out_rc Receives RAC_SUCCESS or the failure code.
 * @param agg Optional telemetry accumulator for this loop.
 * @param out_finish_reason Optional finish-reason output (protobuf builds).
 * @return true on success; false when the step failed (see @p out_rc).
 */
inline bool run_generate_once(GenerationState& generation,
                              const GenerationCancelBinding& cancel_binding,
                              const std::string& prompt, std::string* out_response,
                              rac_result_t* out_rc, GenerationTelemetryAgg* agg = nullptr
#if defined(RAC_HAVE_PROTOBUF)
                              ,
                              runanywhere::v1::FinishReason* out_finish_reason = nullptr
#endif
) {
#if defined(RAC_HAVE_PROTOBUF)
    if (out_finish_reason) {
        *out_finish_reason = runanywhere::v1::FINISH_REASON_UNSPECIFIED;
    }
#endif
    LifecycleLlmRef ref;
    rac_result_t rc = acquire_lifecycle_llm(&ref);
    if (rc != RAC_SUCCESS) {
        if (out_rc) {
            *out_rc = rc;
        }
        return false;
    }

    rac_llm_options_t options = RAC_LLM_OPTIONS_DEFAULT;
    if (generation.max_tokens > 0) {
        options.max_tokens = generation.max_tokens;
    }
    // 0.0 is an explicit greedy setting, not an "unset" sentinel. The old
    // >0 guard silently retained RAC_LLM_OPTIONS_DEFAULT.temperature (0.8),
    // making a caller-requested deterministic tool decision stochastic.
    options.temperature = generation.temperature;
    if (generation.top_p > 0.0f) {
        options.top_p = generation.top_p;
    }
    const char* stop_sequences[2] = {nullptr, nullptr};
    if (!generation.stop_sequence.empty()) {
        stop_sequences[0] = generation.stop_sequence.c_str();
        options.stop_sequences = stop_sequences;
        options.num_stop_sequences = 1;
    }
    options.streaming_enabled = RAC_FALSE;
    options.system_prompt =
        generation.system_prompt.empty() ? nullptr : generation.system_prompt.c_str();
    options.disable_thinking = generation.disable_thinking ? RAC_TRUE : RAC_FALSE;

    // Attach the pre-built grammar dialect for this engine. Grammar backends
    // (QHexRT, supports_grammar=true) consume the kind-prefixed qhexrt spec;
    // other engines that honor grammar (llamacpp GBNF) use grammar_gbnf.
    // Empty specs leave decoding unconstrained.
    if (ref.supports_grammar && !generation.grammar_qhexrt.empty()) {
        options.grammar = generation.grammar_qhexrt.c_str();
    } else if (!generation.grammar_gbnf.empty()) {
        options.grammar = generation.grammar_gbnf.c_str();
    }

    // Prior conversation turns (tool_calling.proto ToolCallingSessionCreateRequest.history).
    // Already excludes the current turn and is pre-alternated [user,asst,...], so unlike
    // llm_module's normalizer we forward it verbatim (no leading/trailing role fixups). The
    // pointer array must outlive ops->generate, so it lives in this call frame; the backing
    // strings are owned by generation.history.
    std::vector<const char*> history_ptrs;
    if (!generation.history.empty()) {
        history_ptrs.reserve(generation.history.size());
        for (const auto& turn : generation.history) {
            history_ptrs.push_back(turn.c_str());
        }
    }
    options.history = history_ptrs.empty() ? nullptr : history_ptrs.data();
    options.n_history = static_cast<int32_t>(history_ptrs.size());

    clear_lifecycle_llm_cancel(&ref);

    if (!ref.ops || !ref.ops->generate) {
        release_lifecycle_llm(&ref);
        if (out_rc) {
            *out_rc = RAC_ERROR_NOT_SUPPORTED;
        }
        return false;
    }

    if (!generation.thinking_tags_resolved) {
        (void)model_thinking_tags_from_registry(ref.model_id, &generation.thinking_open_tag,
                                                &generation.thinking_close_tag);
        generation.thinking_tags_resolved = true;
    }

    if (cancel_binding.active_ref_mu && cancel_binding.active_ref &&
        cancel_binding.cancel_requested && cancel_binding.generation_started) {
        bool cancelled_before_start = false;
        {
            std::lock_guard<std::mutex> guard(*cancel_binding.active_ref_mu);
            *cancel_binding.active_ref = &ref;
            *cancel_binding.generation_started = false;
            if (cancel_binding.cancel_requested->load(std::memory_order_acquire)) {
                *cancel_binding.active_ref = nullptr;
                cancelled_before_start = true;
            } else {
                *cancel_binding.generation_started = true;
            }
        }
        if (cancelled_before_start) {
            request_lifecycle_llm_cancel(&ref);
            release_lifecycle_llm(&ref);
            if (out_rc) {
                *out_rc = RAC_ERROR_CANCELLED;
            }
            return false;
        }
    }

    rac_llm_result_t raw{};
    const std::string effective_prompt = apply_no_think_directive(
        prompt, options.disable_thinking, ref.framework, ref.supports_thinking);
    rc = ref.ops->generate(ref.impl, effective_prompt.c_str(), &options, &raw);

    if (cancel_binding.active_ref_mu && cancel_binding.active_ref) {
        std::lock_guard<std::mutex> guard(*cancel_binding.active_ref_mu);
        if (cancel_binding.generation_started) {
            *cancel_binding.generation_started = false;
        }
        *cancel_binding.active_ref = nullptr;
    }

    if (cancel_binding.cancel_requested &&
        cancel_binding.cancel_requested->load(std::memory_order_acquire)) {
        rac_llm_result_free(&raw);
        release_lifecycle_llm(&ref);
        if (out_rc) {
            *out_rc = RAC_ERROR_CANCELLED;
        }
        return false;
    }

    if (rc != RAC_SUCCESS) {
        rac_llm_result_free(&raw);
        release_lifecycle_llm(&ref);
        if (out_rc) {
            *out_rc = rc;
        }
        return false;
    }

    if (raw.text) {
        // Check exactly the text the tool loops parse. A collision that only exists
        // inside a think block can never reach a parser or an executor.
        if (default_call_has_repaired_key_collision(
                tool_call_text(raw.text, ref.supports_grammar, generation))) {
            rac_llm_result_free(&raw);
            release_lifecycle_llm(&ref);
            if (out_rc) {
                *out_rc = RAC_ERROR_INVALID_ARGUMENT;
            }
            return false;
        }
    }

    if (out_response) {
        // Both orchestration paths serialize model output into ToolParseRequest
        // string fields before parsing; repair bytes before that strict boundary.
        *out_response = rac::llm::sanitize_utf8(raw.text ? raw.text : "");
    }
#if defined(RAC_HAVE_PROTOBUF)
    if (out_finish_reason) {
        *out_finish_reason = finish_reason_from_raw(raw, options.max_tokens);
    }
#endif
    if (agg) {
        agg->generations++;
        agg->input_tokens += raw.prompt_tokens;
        agg->output_tokens += raw.completion_tokens;
        if (agg->generations == 1) {
            agg->time_to_first_token_ms = raw.time_to_first_token_ms;
        }
        if (raw.tokens_per_second > 0.0f) {
            agg->tokens_per_second = raw.tokens_per_second;
        }
        if (agg->model_id.empty() && ref.model_id != nullptr) {
            agg->model_id = ref.model_id;
        }
#if defined(RAC_HAVE_PROTOBUF)
        publish_generation_completed_event(ref, raw, runanywhere::v1::EVENT_DESTINATION_PUBLIC);
#else
        publish_generation_completed_event(ref, raw);
#endif
    } else {
        publish_generation_completed_event(ref, raw);
    }

    rac_llm_result_free(&raw);
    release_lifecycle_llm(&ref);
    if (out_rc) {
        *out_rc = RAC_SUCCESS;
    }
    return true;
}

}  // namespace rac::llm::tool_calling

#endif  // RAC_FEATURES_LLM_TOOL_CALLING_GENERATION_INTERNAL_H

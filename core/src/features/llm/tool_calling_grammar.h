/**
 * @file tool_calling_grammar.h
 * @brief TC-1: derives grammar-constrained-decoding specs for the tool-calling
 * run-loop from the live tool set + tool_choice policy.
 *
 * Two independent dialects because llamacpp and qhexrt read
 * rac_llm_options_t.grammar with incompatible conventions — see
 * tool_calling_generation_internal.h::GenerationState for the split and
 * engines/llamacpp/llamacpp_backend.cpp / engines/qhexrt/qhexrt_llm_ops.cpp
 * for how each engine consumes its dialect. Scoped to the default JSON
 * <tool_call>{"tool":...,"arguments":{...}}</tool_call> wire format
 * (tool_calling.cpp's TAG_DEFAULT_START path) — callers must leave this
 * empty for the LFM2 wire format, which keeps today's post-hoc validation.
 */

#ifndef RAC_FEATURES_LLM_TOOL_CALLING_GRAMMAR_H
#define RAC_FEATURES_LLM_TOOL_CALLING_GRAMMAR_H

#include <string>

#if defined(RAC_HAVE_PROTOBUF)
#include "tool_calling.pb.h"
#endif

namespace rac::llm::tool_calling {

#if defined(RAC_HAVE_PROTOBUF)

struct ToolCallGrammar {
    // llama.cpp dialect (raw GBNF, root rule name "root"). Empty = run
    // unconstrained on this engine.
    std::string gbnf;
    // qhexrt dialect (kind-prefixed spec: "toolcall:<names>" /
    // "toolcall_opt:<names>"). Empty = run unconstrained on this engine.
    std::string qhexrt;
};

// Builds the grammar pair that constrains the model to emit ONLY a
// tool-name-and-envelope-valid tool call from `tool_options.tools()` (or
// just `forced_tool_name` under TOOL_CHOICE_MODE_SPECIFIC). Tool argument
// *shapes* are left unconstrained (permissive JSON object) — full
// per-parameter JSON-Schema-driven argument grammar is separate follow-up
// work (see the source doc's gso-1/D02).
//
// Returns an all-empty ToolCallGrammar when tool_options.tools() is empty
// or tool_choice == NONE (matches today's unconstrained behavior).
//
// REQUIRED/SPECIFIC force a call only until one has been made
// (`a_call_was_made`): REQUIRED and SPECIFIC mean at least one call, not a
// call on every turn. Once a call has been made, follow-up turns get the
// optional-call (AUTO) form — `toolcall_opt:` on qhexrt, no GBNF on
// llama.cpp — so the model can answer in plain text while budget remains.
// SPECIFIC still narrows the name list to `forced_tool_name`, because the
// policy check rejects any call to another tool.
//
// `parallel` mirrors ToolCallingOptions.parallel_tool_calls: when true, the
// llama.cpp root rule accepts one-or-more back-to-back envelopes instead of
// exactly one, so a REQUIRED/SPECIFIC turn can still emit a genuine
// multi-call batch under grammar constraint (qhexrt's toolcall/toolcall_opt
// kinds already read one full generation as a unit and need no change).
ToolCallGrammar build_tool_call_grammar(const runanywhere::v1::ToolCallingOptions& tool_options,
                                        bool has_tool_choice,
                                        runanywhere::v1::ToolChoiceMode tool_choice,
                                        const std::string& forced_tool_name, bool parallel,
                                        bool a_call_was_made = false);

// Resolves the tool-call wire format when the caller left it UNSPECIFIED: the
// loaded model id decides the dialect (LiquidAI/LFM2 → LFM2, everything else →
// JSON). An explicit non-UNSPECIFIED `requested` is returned unchanged. This is
// the single place that repairs prompt + grammar + parser alignment for models
// whose native tool-call dialect isn't the JSON default (#607 shipped without
// per-model derivation, which garbled LFM2 tool calls).
runanywhere::v1::ToolCallFormatName resolve_tool_call_format_for_model(
    runanywhere::v1::ToolCallFormatName requested, const std::string& model_id);

#endif  // RAC_HAVE_PROTOBUF

}  // namespace rac::llm::tool_calling

#endif  // RAC_FEATURES_LLM_TOOL_CALLING_GRAMMAR_H

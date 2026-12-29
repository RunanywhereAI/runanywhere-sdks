/**
 * @file test_tool_calling_grammar.cpp
 * @brief TC-1: verifies build_tool_call_grammar() derives the correct
 * grammar dialect content for each tool_choice policy — a pure function
 * over ToolCallingOptions, so no mock LLM plugin / lifecycle is needed.
 */

#include <cstdio>
#include <cstring>
#include <string>

#if defined(RAC_HAVE_PROTOBUF)
#include "tool_calling.pb.h"

#include <vector>

#include "features/llm/tool_calling_generation_internal.h"
#include "features/llm/tool_calling_grammar.h"
#include "rac/features/llm/rac_tool_calling.h"
#include "rac/foundation/rac_proto_buffer.h"
#endif

namespace {

int test_count = 0;
int fail_count = 0;

#define CHECK(cond, label)                                                           \
    do {                                                                             \
        ++test_count;                                                                \
        if (!(cond)) {                                                               \
            ++fail_count;                                                            \
            std::fprintf(stderr, "  FAIL: %s (%s:%d)\n", label, __FILE__, __LINE__); \
        } else {                                                                     \
            std::fprintf(stdout, "  ok:   %s\n", label);                             \
        }                                                                            \
    } while (0)

#if defined(RAC_HAVE_PROTOBUF)

runanywhere::v1::ToolCallingOptions two_tool_options() {
    runanywhere::v1::ToolCallingOptions options;
    auto* a = options.add_tools();
    a->set_name("get_weather");
    a->set_description("Gets current weather");
    auto* b = options.add_tools();
    b->set_name("get_current_time");
    b->set_description("Gets current time");
    return options;
}

void test_none_tools_yields_empty_grammar() {
    runanywhere::v1::ToolCallingOptions empty_options;
    auto grammar = rac::llm::tool_calling::build_tool_call_grammar(
        empty_options, /*has_tool_choice=*/false, runanywhere::v1::TOOL_CHOICE_MODE_UNSPECIFIED,
        /*forced_tool_name=*/"", /*parallel=*/false);
    CHECK(grammar.gbnf.empty() && grammar.qhexrt.empty(), "empty tool set -> no grammar");

    auto options = two_tool_options();
    auto none_grammar = rac::llm::tool_calling::build_tool_call_grammar(
        options, /*has_tool_choice=*/true, runanywhere::v1::TOOL_CHOICE_MODE_NONE,
        /*forced_tool_name=*/"", /*parallel=*/false);
    CHECK(none_grammar.gbnf.empty() && none_grammar.qhexrt.empty(),
          "tool_choice=NONE -> no grammar");
}

void test_auto_leaves_gbnf_unconstrained_but_sets_qhexrt_opt() {
    auto options = two_tool_options();
    auto grammar = rac::llm::tool_calling::build_tool_call_grammar(
        options, /*has_tool_choice=*/false, runanywhere::v1::TOOL_CHOICE_MODE_AUTO,
        /*forced_tool_name=*/"", /*parallel=*/false);
    CHECK(grammar.gbnf.empty(), "AUTO -> llamacpp dialect left unconstrained");
    CHECK(grammar.qhexrt == "toolcall_opt:get_weather,get_current_time",
          "AUTO -> qhexrt dialect is toolcall_opt: with both names");
}

void test_required_constrains_both_dialects_over_all_names() {
    auto options = two_tool_options();
    auto grammar = rac::llm::tool_calling::build_tool_call_grammar(
        options, /*has_tool_choice=*/true, runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED,
        /*forced_tool_name=*/"", /*parallel=*/false);
    CHECK(grammar.qhexrt == "toolcall:get_weather,get_current_time",
          "REQUIRED -> qhexrt dialect is toolcall: with both names");

    CHECK(!grammar.gbnf.empty(), "REQUIRED -> llamacpp GBNF is non-empty");
    CHECK(grammar.gbnf.find("root ::= call\n") != std::string::npos,
          "REQUIRED without parallel -> root accepts exactly one call");
    CHECK(grammar.gbnf.find("<tool_call>{\\\"tool\\\":") != std::string::npos,
          "GBNF root matches the <tool_call>{\"tool\": envelope prefix");
    CHECK(grammar.gbnf.find("}</tool_call>") != std::string::npos,
          "GBNF root matches the }</tool_call> envelope suffix");
    CHECK(grammar.gbnf.find(R"("\"get_weather\"")") != std::string::npos,
          "GBNF tool-name alternation includes get_weather");
    CHECK(grammar.gbnf.find(R"("\"get_current_time\"")") != std::string::npos,
          "GBNF tool-name alternation includes get_current_time");
    CHECK(grammar.gbnf.find("object ::=") != std::string::npos,
          "GBNF appends the permissive JSON object production for arguments");
}

// Regression (CodeRabbit review on PR #574): when parallel_tool_calls is
// requested alongside REQUIRED/SPECIFIC, the GBNF root must accept ONE OR
// MORE back-to-back envelopes — otherwise the grammar itself caps the
// model at a single call regardless of what the caller asked for.
void test_parallel_required_gbnf_allows_repeated_calls() {
    auto options = two_tool_options();
    auto grammar = rac::llm::tool_calling::build_tool_call_grammar(
        options, /*has_tool_choice=*/true, runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED,
        /*forced_tool_name=*/"", /*parallel=*/true);
    CHECK(grammar.gbnf.find("root ::= call+\n") != std::string::npos,
          "REQUIRED with parallel -> root accepts one-or-more calls");
}

void test_specific_constrains_to_single_forced_name() {
    auto options = two_tool_options();
    auto grammar = rac::llm::tool_calling::build_tool_call_grammar(
        options, /*has_tool_choice=*/true, runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC,
        /*forced_tool_name=*/"get_weather", /*parallel=*/false);
    CHECK(grammar.qhexrt == "toolcall:get_weather",
          "SPECIFIC -> qhexrt dialect names only the forced tool");
    CHECK(grammar.gbnf.find(R"("\"get_weather\"")") != std::string::npos,
          "SPECIFIC GBNF includes the forced tool name");
    CHECK(grammar.gbnf.find(R"("\"get_current_time\"")") == std::string::npos,
          "SPECIFIC GBNF excludes the non-forced tool name");
}

// #1688: REQUIRED/SPECIFIC force a call only until one has been made. The
// follow-up turns use the optional-call (AUTO) grammar: toolcall_opt: on
// qhexrt, no GBNF on llama.cpp. SPECIFIC still narrows to the forced tool.
void test_forced_choice_relaxes_after_first_call() {
    auto options = two_tool_options();
    auto required = rac::llm::tool_calling::build_tool_call_grammar(
        options, /*has_tool_choice=*/true, runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED,
        /*forced_tool_name=*/"", /*parallel=*/false, /*a_call_was_made=*/true);
    CHECK(required.qhexrt == "toolcall_opt:get_weather,get_current_time",
          "REQUIRED after a call -> qhexrt optional dialect with both names");
    CHECK(required.gbnf.empty(), "REQUIRED after a call -> no GBNF");

    auto specific = rac::llm::tool_calling::build_tool_call_grammar(
        options, /*has_tool_choice=*/true, runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC,
        /*forced_tool_name=*/"get_weather", /*parallel=*/false, /*a_call_was_made=*/true);
    CHECK(specific.qhexrt == "toolcall_opt:get_weather",
          "SPECIFIC after a call -> qhexrt optional dialect narrowed to the forced tool");
    CHECK(specific.gbnf.empty(), "SPECIFIC after a call -> no GBNF");
}

// TC-2: rac_tool_call_parse_proto returns every envelope in one output when
// parallel_tool_calls is set, and only the first when it is not.
void test_parallel_parse_returns_all_envelopes() {
    const char* two_calls =
        "<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"location\":\"Ankara\"}}</tool_call>"
        "<tool_call>{\"tool\":\"get_current_time\",\"arguments\":{}}</tool_call>";

    const auto parse_with = [&](bool parallel) -> runanywhere::v1::ToolParseResult {
        runanywhere::v1::ToolParseRequest request;
        request.set_text(two_calls);
        request.mutable_options()->set_parallel_tool_calls(parallel);
        std::vector<uint8_t> bytes(request.ByteSizeLong());
        request.SerializeToArray(bytes.data(), static_cast<int>(bytes.size()));

        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        runanywhere::v1::ToolParseResult result;
        if (rac_tool_call_parse_proto(bytes.data(), bytes.size(), &out) == RAC_SUCCESS &&
            out.data != nullptr) {
            result.ParseFromArray(out.data, static_cast<int>(out.size));
        }
        rac_proto_buffer_free(&out);
        return result;
    };

    const auto serial = parse_with(false);
    CHECK(serial.tool_calls_size() == 1, "parallel off -> single call parsed (legacy behavior)");

    const auto parallel = parse_with(true);
    CHECK(parallel.tool_calls_size() == 2, "parallel on -> both envelopes parsed");
    if (parallel.tool_calls_size() == 2) {
        CHECK(parallel.tool_calls(0).name() == "get_weather", "first parallel call is get_weather");
        CHECK(parallel.tool_calls(1).name() == "get_current_time",
              "second parallel call is get_current_time");
    }
}

// Regression: a small model can stutter and repeat the SAME tool call
// verbatim several times in one turn instead of moving on. Without a
// dedup/stop guard, harvesting every envelope would treat the stutter as N
// legitimate parallel calls, burning the max_tool_calls budget on
// duplicates and starving the rest of the request.
void test_parallel_parse_stops_at_repeated_call() {
    const char* stuttered =
        "<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"location\":\"Ankara\"}}</tool_call>"
        "<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"location\":\"Ankara\"}}</tool_call>"
        "<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"location\":\"Ankara\"}}</tool_call>"
        "<tool_call>{\"tool\":\"get_current_time\",\"arguments\":{}}</tool_call>";

    runanywhere::v1::ToolParseRequest request;
    request.set_text(stuttered);
    request.mutable_options()->set_parallel_tool_calls(true);
    std::vector<uint8_t> bytes(request.ByteSizeLong());
    request.SerializeToArray(bytes.data(), static_cast<int>(bytes.size()));

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    runanywhere::v1::ToolParseResult result;
    if (rac_tool_call_parse_proto(bytes.data(), bytes.size(), &out) == RAC_SUCCESS &&
        out.data != nullptr) {
        result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    rac_proto_buffer_free(&out);

    CHECK(result.tool_calls_size() == 1,
          "repeated identical call stops harvesting at the first repeat, "
          "not the later distinct get_current_time call");
    if (result.tool_calls_size() >= 1) {
        CHECK(result.tool_calls(0).name() == "get_weather",
              "the single harvested call is the first (legitimate) occurrence");
    }
}

// Grammar lifetime is owned by tool_grammar_constrained_this_turn (RUN-80),
// not by unconditionally clearing on iteration > 1. Synthesis turns (a call
// was made and tools are not kept available) must drop the grammar so the
// model can produce a final natural-language answer; keep_tools_available
// must leave grammar live so a subsequent decision turn can still call.
void test_grammar_scoped_by_tools_live_predicate() {
    CHECK(rac::llm::tool_calling::tool_grammar_constrained_this_turn(
              /*none_veto=*/false, /*a_call_was_made=*/false, /*keep_tools_available=*/false),
          "first decision turn keeps grammar live");
    CHECK(!rac::llm::tool_calling::tool_grammar_constrained_this_turn(
              /*none_veto=*/false, /*a_call_was_made=*/true, /*keep_tools_available=*/false),
          "synthesis turn (call made, tools not kept) clears grammar");
    CHECK(rac::llm::tool_calling::tool_grammar_constrained_this_turn(
              /*none_veto=*/false, /*a_call_was_made=*/true, /*keep_tools_available=*/true),
          "keep_tools_available keeps grammar live after a call");
    CHECK(!rac::llm::tool_calling::tool_grammar_constrained_this_turn(
              /*none_veto=*/true, /*a_call_was_made=*/false, /*keep_tools_available=*/true),
          "tool_choice=NONE veto clears grammar");

    // generation_for_tool_step itself must NOT clear grammars — the loop owns
    // that decision via the predicate above.
    rac::llm::tool_calling::GenerationState base;
    base.grammar_gbnf = "root ::= \"<tool_call>...\"";
    base.grammar_qhexrt = "toolcall:get_weather";
    const auto second = rac::llm::tool_calling::generation_for_tool_step(
        base, /*iteration=*/2, /*has_tool_choice=*/true, runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED,
        runanywhere::v1::TOOL_CALL_FORMAT_NAME_JSON);
    CHECK(!second.grammar_gbnf.empty() && !second.grammar_qhexrt.empty(),
          "generation_for_tool_step preserves grammars; loop clears via predicate");
}

#endif  // RAC_HAVE_PROTOBUF

}  // namespace

int main() {
#if defined(RAC_HAVE_PROTOBUF)
    test_none_tools_yields_empty_grammar();
    test_auto_leaves_gbnf_unconstrained_but_sets_qhexrt_opt();
    test_required_constrains_both_dialects_over_all_names();
    test_parallel_required_gbnf_allows_repeated_calls();
    test_specific_constrains_to_single_forced_name();
    test_forced_choice_relaxes_after_first_call();
    test_grammar_scoped_by_tools_live_predicate();
    test_parallel_parse_stops_at_repeated_call();
    test_parallel_parse_returns_all_envelopes();
#else
    std::fprintf(stdout, "  skip: RAC_HAVE_PROTOBUF not defined\n");
#endif

    std::fprintf(stdout, "\n%d/%d checks passed\n", test_count - fail_count, test_count);
    return fail_count == 0 ? 0 : 1;
}

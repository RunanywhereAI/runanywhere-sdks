/**
 * @file test_llamacpp_decision_prompt.cpp
 * @brief The decision prompt the llama.cpp engine builds for Clef 2.
 *
 * Uses the template from the Clef 2 GGUF and a vocab-only file from the pinned
 * llama.cpp source, so it needs no weights. The expected text follows
 * encode_record() in Cloudflare's published joint_schema_model.py.
 */

#include "decision_prompt.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

// tokenizer.chat_template.systemone from ggml-org/Clef-2-GGUF.
const std::string kClef2Template =
    R"RAC({{ "<|im_start|>system\nRead the complete state and schema. Decide every field jointly. Each answer must be exactly one of that field's allowed options.<|im_end|>\n<|im_start|>user\nSTATE:\n" }})RAC"
    R"RAC({% if images %}{{ sep }}{% for image in images %}{{ image }}{% endfor %}{{ "\n" }})RAC"
    R"RAC({% endif %}{{ sep }})RAC"
    R"RAC({{ state if state is string else state | tojson(separators=[',', ':']) }}{{ sep }})RAC"
    R"RAC({{ "\n\nSCHEMA FIELDS:\n" }}{% for q in questions %}{{ sep }}{{ "\nFIELD " }})RAC"
    R"RAC({{ loop.index }}{{ "\nID: " }}{{ q.id }}{{ "\nTYPE: " }}{{ q.type }})RAC"
    R"RAC({{ "\nINSTRUCTION: " }}{{ sep }}{{ mark_question }})RAC"
    R"RAC({{ q.instructions if q.instructions is string else q.instructions | tojson(separators=[',', ':']) }})RAC"
    R"RAC({{ sep }}{{ "\nALLOWED OPTIONS:\n" }}{% for o in q.options %}{{ sep }}{{ "OPTION " }})RAC"
    R"RAC({{ loop.index }}{{ ": " }}{{ sep }}{{ mark_option }}{% set d = o.description %})RAC"
    R"RAC({% if q.type == 'noul' and d is none %})RAC"
    R"RAC({% set d = 'The proposition is true or the answer is yes.' if o.key == 'true' else 'The proposition is false or the answer is no.' %})RAC"
    R"RAC({% endif %})RAC"
    R"RAC({{ ({'option_id': o.key} if d is none else {'description': d, 'option_id': o.key}) | tojson(separators=[',', ':']) }})RAC"
    R"RAC({{ sep }}{{ "\n" }}{% endfor %}{{ sep }}{{ "END FIELD\n" }}{% endfor %}{{ sep }})RAC"
    R"RAC({{ "\n<|im_end|>\n<|im_start|>assistant\n<think>\n\n</think>\n\nJOINT SCHEMA DECISIONS:" }})RAC";

constexpr const char* kVocabFile = RAC_LLAMACPP_MODELS_DIR "/ggml-vocab-qwen35.gguf";

int failures = 0;

void expect_equal(const std::string& what, const std::string& actual, const std::string& expected) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL %s\n  expected: %s\n  actual:   %s\n", what.c_str(),
                     expected.c_str(), actual.c_str());
        ++failures;
    }
}

std::string span_text(const llama_vocab* vocab,
                      const runanywhere::decision_prompt::TaggedPrompt& prompt, int32_t span) {
    std::string text;
    for (size_t i = 0; i < prompt.tokens.size(); ++i) {
        if (prompt.token_spans[i] == span) {
            text += common_token_to_piece(vocab, prompt.tokens[i], true);
        }
    }
    return text;
}

void test_prompt(const llama_vocab* vocab) {
    const rac_decision_option_t teams[] = {{"shipping", nullptr}, {"billing", "Payments"}};
    const rac_decision_option_t yes_no[] = {{"false", nullptr}, {"true", nullptr}};
    const rac_decision_option_t levels[] = {{"0", "can wait"}, {"1", "right now"}};
    const rac_decision_question_t questions[] = {
        {"team", RAC_DECISION_QUESTION_CHOICE, "Which team?", teams, 2},
        {"refund", RAC_DECISION_QUESTION_NOUL, nullptr, yes_no, 2},
        {"urgency", RAC_DECISION_QUESTION_SCORE, "How urgent?", levels, 2},
    };
    const auto prompt =
        runanywhere::decision_prompt::build(kClef2Template, vocab, "Charged twice.", questions, 3);

    std::string text;
    for (const llama_token token : prompt.tokens) {
        text += common_token_to_piece(vocab, token, true);
    }
    expect_equal(
        "prompt", text,
        "<|im_start|>system\nRead the complete state and schema. Decide every field jointly. Each "
        "answer must be exactly one of that field's allowed options.<|im_end|>\n<|im_start|>user\n"
        "STATE:\nCharged twice.\n\nSCHEMA FIELDS:\n"
        "\nFIELD 1\nID: team\nTYPE: choice\nINSTRUCTION: Which team?\nALLOWED OPTIONS:\n"
        "OPTION 1: {\"description\":\"Payments\",\"option_id\":\"billing\"}\n"
        "OPTION 2: {\"option_id\":\"shipping\"}\nEND FIELD\n"
        // No instructions: the id stands in for them.
        "\nFIELD 2\nID: refund\nTYPE: noul\nINSTRUCTION: refund\nALLOWED OPTIONS:\n"
        "OPTION 1: {\"description\":\"The proposition is true or the answer is yes.\","
        "\"option_id\":\"true\"}\n"
        "OPTION 2: {\"description\":\"The proposition is false or the answer is no.\","
        "\"option_id\":\"false\"}\nEND FIELD\n"
        "\nFIELD 3\nID: urgency\nTYPE: score\nINSTRUCTION: How urgent?\nALLOWED OPTIONS:\n"
        "OPTION 1: {\"description\":\"can wait\",\"option_id\":\"0\"}\n"
        "OPTION 2: {\"description\":\"right now\",\"option_id\":\"1\"}\nEND FIELD\n"
        "\n<|im_end|>\n<|im_start|>assistant\n<think>\n\n</think>\n\nJOINT SCHEMA DECISIONS:");

    // One span per question and per option, in prompt order.
    const std::vector<std::pair<llama_pool_span_type, std::string>> spans = {
        {LLAMA_POOL_SPAN_TYPE_DECISION_QUESTION_CHOICE, "Which team?"},
        {LLAMA_POOL_SPAN_TYPE_DECISION_OPTION,
         "{\"description\":\"Payments\",\"option_id\":\"billing\"}"},
        {LLAMA_POOL_SPAN_TYPE_DECISION_OPTION, "{\"option_id\":\"shipping\"}"},
        {LLAMA_POOL_SPAN_TYPE_DECISION_QUESTION_NOUL, "refund"},
    };
    expect_equal("span count", std::to_string(prompt.span_types.size()), "9");
    for (size_t i = 0; i < spans.size() && i < prompt.span_types.size(); ++i) {
        const std::string name = "span " + std::to_string(i + 1);
        expect_equal(name, span_text(vocab, prompt, static_cast<int32_t>(i + 1)), spans[i].second);
        expect_equal(name + " type", std::to_string(prompt.span_types[i]),
                     std::to_string(spans[i].first));
    }

    // Scores come back in prompt order and must land on the caller's option order.
    std::string order;
    for (const int32_t index : prompt.option_request_index) {
        order += std::to_string(index);
    }
    expect_equal("option order", order, "101001");
}

}  // namespace

int main() {
    llama_backend_init();
    llama_model_params params = llama_model_default_params();
    params.vocab_only = true;
    llama_model* model = llama_model_load_from_file(kVocabFile, params);
    if (model == nullptr) {
        std::fprintf(stderr, "could not load %s\n", kVocabFile);
        return 1;
    }
    test_prompt(llama_model_get_vocab(model));
    llama_model_free(model);
    llama_backend_free();

    if (failures > 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("all decision prompt tests passed\n");
    return 0;
}

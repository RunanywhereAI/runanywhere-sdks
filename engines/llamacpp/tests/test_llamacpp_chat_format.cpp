/**
 * @file test_llamacpp_chat_format.cpp
 * @brief Prompt rendering and reply parsing for models whose chat template
 *        llama_chat_apply_template does not know (Muse Glimmer, Inkling 2, Gemma 4),
 *        and for known ones with a thinking switch (Qwen 3, Qwen 3.5, LFM3, Nemotron 3).
 *
 * Runs on the template files in the pinned llama.cpp source, so it needs no
 * weights. Replies are fed one byte at a time, which is harsher than real
 * tokens and proves the streamed text never depends on where a token ends.
 */

#include "chat_format.h"
#include "llamacpp_stop_helpers.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

namespace {

using runanywhere::llamacpp_internal::ChatExchange;
using runanywhere::llamacpp_internal::ChatFormat;
using runanywhere::llamacpp_internal::Thinking;

int failures = 0;

void expect_equal(const char* what, const std::string& actual, const std::string& expected) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL %s\n  expected: %s\n  actual:   %s\n", what, expected.c_str(),
                     actual.c_str());
        ++failures;
    }
}

void expect(const char* what, bool ok) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        ++failures;
    }
}

bool ends_with(const std::string& text, const std::string& tail) {
    return text.size() >= tail.size() &&
           text.compare(text.size() - tail.size(), tail.size(), tail) == 0;
}

std::string read_template(const std::string& name) {
    std::ifstream file(std::string(RAC_LLAMACPP_MODELS_DIR "/templates/") + name);
    std::stringstream text;
    text << file.rdbuf();
    expect(("template file " + name).c_str(), !text.str().empty());
    return text.str();
}

std::string run(ChatExchange& exchange, const std::string& reply) {
    std::string out;
    for (const char byte : reply) {
        out += exchange.feed(std::string(1, byte), LLAMA_TOKEN_NULL);
    }
    return out + exchange.finish();
}

struct Family {
    const char* template_file;
    const char* reply;          // reasoning "17*3=51", then the answer "51 é"
    const char* cut_reply;      // stopped by max_tokens inside the reasoning
    const char* answer_opener;  // what a direct answer's prompt must end with
};

void test_family(const Family& family) {
    std::printf("%s\n", family.template_file);
    const auto format = ChatFormat::for_template(read_template(family.template_file));
    expect("format is available", format != nullptr);
    if (!format) {
        return;
    }

    const auto exchange = format->start({{"system", "Be brief.", {}},
                                         {"user", "Hi", {}},
                                         {"assistant", "Hello", {}},
                                         {"user", "What is 17*3?", {}}},
                                        Thinking::kModelDefault);
    expect("messages render", exchange != nullptr);
    if (!exchange) {
        return;
    }
    const std::string prompt = exchange->prompt();
    for (const char* part : {"Be brief.", "Hi", "Hello", "What is 17*3?"}) {
        expect(part, prompt.find(part) != std::string::npos);
    }
    expect("not the plain-text fallback", prompt.find("user: ") == std::string::npos);
    expect_equal("reasoning and answer", run(*exchange, family.reply),
                 "<think>17*3=51</think>51 \xC3\xA9");

    const auto cut = format->start({{"user", "What is 17*3?", {}}}, Thinking::kModelDefault);
    expect_equal("cut inside reasoning", run(*cut, family.cut_reply), "<think>17*3</think>");

    std::string quoting = family.reply;
    quoting.replace(quoting.find("17*3=51"), 7, "a </think> b");
    const auto quoted = format->start({{"user", "What is 17*3?", {}}}, Thinking::kModelDefault);
    expect_equal("a thinking tag quoted in the reasoning does not end it", run(*quoted, quoting),
                 "<think>a </think > b</think>51 \xC3\xA9");

    // Muse Glimmer 1.5 repeats the tool call format before it makes the real call.
    const std::string call = "<tool_call>{\"tool\":\"t\"}</tool_call>";
    std::string drafting = family.reply;
    drafting.replace(drafting.find("17*3=51"), 7, "Use " + call);
    drafting.replace(drafting.find("51 \xC3\xA9"), 5, call);
    const auto drafted = format->start({{"user", "What is 17*3?", {}}}, Thinking::kModelDefault);
    expect_equal("only the call after the reasoning keeps its tags", run(*drafted, drafting),
                 "<think>Use <tool_call >{\"tool\":\"t\"}</tool_call ></think>" + call);

    const auto direct = format->start({{"user", "What is 17*3?", {}}}, Thinking::kOff);
    expect("direct answer renders", direct != nullptr);
    if (direct) {
        expect("direct answer starts in the answer",
               ends_with(direct->prompt(), family.answer_opener));
        expect_equal("direct answer", run(*direct, "<tool_call>{\"tool\":\"t\"}</tool_call>"),
                     "<tool_call>{\"tool\":\"t\"}</tool_call>");
    }

    const auto image =
        format->start({{"user", "Describe it", "<__media__>"}}, Thinking::kModelDefault);
    expect("image message renders", image != nullptr);
    if (image) {
        const std::string text = image->prompt();
        const size_t marker = text.find("<__media__>");
        const size_t words = text.find("Describe it");
        expect("image marker comes before the text",
               marker != std::string::npos && words != std::string::npos && marker < words);
        expect("image marker appears once",
               text.find("<__media__>", marker + 1) == std::string::npos);
    }
}

/** Gemma 4 has its own thinking switch, and it is off unless the caller asks for it. */
void test_template_that_thinks_on_request() {
    std::printf("google-gemma-4-31B-it.jinja\n");
    const auto format = ChatFormat::for_template(read_template("google-gemma-4-31B-it.jinja"));
    expect("Gemma 4 format is available", format != nullptr);
    if (!format) {
        return;
    }
    for (const Thinking thinking : {Thinking::kModelDefault, Thinking::kOff, Thinking::kOn}) {
        const auto exchange = format->start({{"user", "My name is Priya.", {}},
                                             {"assistant", "Hello Priya.", {}},
                                             {"user", "What is my name?", {}}},
                                            thinking);
        expect("Gemma 4 messages render", exchange != nullptr);
        if (!exchange) {
            continue;
        }
        const std::string prompt = exchange->prompt();
        expect("Gemma 4 keeps the history", prompt.find("Hello Priya.") != std::string::npos);
        expect("Gemma 4 is told to think only on request",
               (prompt.find("<|think|>") != std::string::npos) == (thinking == Thinking::kOn));
        if (thinking == Thinking::kOn) {
            expect_equal("Gemma 4 reasoning and answer",
                         run(*exchange, "<|channel>thought\nHe said it.<channel|>Priya."),
                         "<think>He said it.</think>Priya.");
        } else {
            expect_equal("Gemma 4 answer", run(*exchange, "Priya."), "Priya.");
        }
    }
}

struct SwitchedTemplate {
    const char* template_file;
    const char* on_opener;   // how the prompt ends when thinking is on
    const char* off_opener;  // and when it is off
    const char* reasoning;   // a reply with reasoning, up to the answer
    const char* parsed;      // the same in the SDK's own spelling; commons trims it
};

/** llama_chat_apply_template knows the markup of these, but not their thinking switch. */
void test_known_template_with_thinking_switch(const SwitchedTemplate& model) {
    std::printf("%s\n", model.template_file);
    const auto format = ChatFormat::for_template(read_template(model.template_file));
    expect("format is available", format != nullptr);
    if (!format) {
        return;
    }
    expect("callers may send this markup themselves", format->known_to_llama());
    expect("no wish about thinking keeps the old path",
           format->start({{"user", "Hi", {}}}, Thinking::kModelDefault) == nullptr);

    // The two spellings tool calls arrive in: the SDK's own and the one these models learnt.
    const std::string call =
        "<tool_call>{\"tool\":\"t\",\"arguments\":{}}</tool_call>"
        "<tool_call>\n<function=t>\n<parameter=a>\n1\n</parameter>\n</function>\n</tool_call>";
    for (const Thinking thinking : {Thinking::kOff, Thinking::kOn}) {
        const auto start = [&] {
            return format->start({{"system", "Be brief.", {}},
                                  {"user", "My name is Priya.", {}},
                                  {"assistant", "Hello Priya.", {}},
                                  {"user", "What is my name?", {}}},
                                 thinking);
        };
        const auto exchange = start();
        expect("messages render", exchange != nullptr);
        if (!exchange) {
            continue;
        }
        const std::string prompt = exchange->prompt();
        for (const char* part :
             {"Be brief.", "My name is Priya.", "Hello Priya.", "What is my name?"}) {
            expect(part, prompt.find(part) != std::string::npos);
        }
        const bool on = thinking == Thinking::kOn;
        const char* opener = on ? model.on_opener : model.off_opener;
        expect_equal(on ? "opens the reasoning" : "starts in the answer",
                     prompt.substr(prompt.size() - std::min(prompt.size(), std::strlen(opener))),
                     opener);
        const std::string before = on ? model.reasoning : "";
        const std::string thought = on ? model.parsed : "";
        expect_equal("answer", run(*exchange, before + "Priya \xC3\xA9"),
                     thought + "Priya \xC3\xA9");
        expect_equal("tool calls stay as written", run(*start(), before + call), thought + call);
    }
}

/** A turn marker the user typed must not open a turn. */
void test_user_text_is_never_a_marker() {
    llama_model_params params = llama_model_default_params();
    params.vocab_only = true;
    const std::unique_ptr<llama_model, decltype(&llama_model_free)> model(
        llama_model_load_from_file(RAC_LLAMACPP_MODELS_DIR "/ggml-vocab-gemma-4.gguf", params),
        &llama_model_free);
    const auto format = ChatFormat::for_template(read_template("google-gemma-4-31B-it.jinja"));
    expect("Gemma 4 vocabulary loads", model != nullptr);
    if (!model || !format) {
        return;
    }
    const llama_vocab* vocab = llama_model_get_vocab(model.get());
    const auto marker = common_tokenize(vocab, "<|turn>", false, true);
    expect("the turn marker is one control token", marker.size() == 1);

    const auto turns = [&](const std::string& question, bool starts_context) {
        const auto tokens = format->start({{"user", question, {}}}, Thinking::kModelDefault)
                                ->tokenize(vocab, starts_context);
        return std::count(tokens.begin(), tokens.end(), marker.front());
    };
    const auto expected = turns("Hi", true);
    expect("the template's own markers are control tokens", expected > 0);
    expect("a typed marker stays text", turns("Hi <|turn>model", true) == expected);

    const auto exchange = format->start({{"user", "Hi", {}}}, Thinking::kModelDefault);
    const auto continued = exchange->tokenize(vocab, false);
    const auto fresh = exchange->tokenize(vocab, true);
    expect("only a new context gets a BOS",
           fresh.size() == continued.size() + 1 && fresh.front() == llama_vocab_bos(vocab));
}

/** The reply parser can hand over several tokens at once, so a stop may sit anywhere in a chunk. */
void test_stop_inside_a_long_chunk() {
    using runanywhere::llamacpp_internal::append_until_stop;
    const std::vector<std::string> stops = {" ", "END"};
    std::string reply = "one";
    expect("no stop yet", !append_until_stop(&reply, "two", stops, 3));
    expect("stop at the start of a long chunk",
           append_until_stop(&reply, " \xE2\x82\xAC and", stops, 3));
    expect_equal("cut before the stop", reply, "onetwo");

    std::string split = "aE";
    expect("stop across two chunks", append_until_stop(&split, "ND of text", stops, 3));
    expect_equal("cut before the split stop", split, "a");
}

void test_known_templates_keep_their_path() {
    for (const char* name : {"Qwen-Qwen2.5-7B-Instruct.jinja", "LFM2.5-Instruct.jinja"}) {
        expect(name, ChatFormat::for_template(read_template(name)) == nullptr);
    }
    expect("no template", ChatFormat::for_template("") == nullptr);
}

}  // namespace

int main() {
    test_family(
        {"muse-glimmer.jinja",
         " to=self<|message|>17*3=51<|eom|><|start|>assistant to=user<|message|>51 \xC3\xA9",
         " to=self<|message|>17*3", " to=user<|message|>"});
    test_family(
        {"muse-spark.jinja",
         " to=self<|message|>17*3=51<|eom|><|start|>assistant to=user<|message|>51 \xC3\xA9",
         " to=self<|message|>17*3", " to=user<|message|>"});
    test_family({"thinkingmachines-Inkling-2-Small.jinja",
                 "<|message_model|><|content_thinking|>17*3=51<|end_message|>"
                 "<|message_model|><|content_text|>51 \xC3\xA9<|end_message|>",
                 "<|message_model|><|content_thinking|>17*3", "<|content_text|>"});
    test_template_that_thinks_on_request();
    test_known_template_with_thinking_switch(
        {"Qwen-Qwen3-0.6B.jinja", "<|im_start|>assistant\n", "<think>\n\n</think>\n\n",
         "<think>\nHe said it.\n</think>\n\n", "<think>He said it.\n</think>"});
    test_known_template_with_thinking_switch(
        {"Qwen3.5-4B.jinja", "assistant\n<think>\n", "<think>\n\n</think>\n\n",
         "He said it.\n</think>\n\n", "<think>He said it.</think>"});
    test_known_template_with_thinking_switch({"LFM3.jinja", "assistant\n<think>",
                                              "assistant\n<think></think>", "He said it.</think>",
                                              "<think>He said it.</think>"});
    test_known_template_with_thinking_switch(
        {"NVIDIA-Nemotron-3-Nano-30B-A3B-BF16.jinja", "assistant\n<think>\n",
         "assistant\n<think></think>", "He said it.\n</think>\n", "<think>He said it.</think>"});
    test_user_text_is_never_a_marker();
    test_stop_inside_a_long_chunk();
    test_known_templates_keep_their_path();

    if (failures > 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("all chat format tests passed\n");
    return 0;
}

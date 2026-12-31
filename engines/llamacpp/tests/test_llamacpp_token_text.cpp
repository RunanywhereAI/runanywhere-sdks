/**
 * @file test_llamacpp_token_text.cpp
 * @brief Which special tokens of a reply the caller gets to see.
 *
 * Runs on a vocab-only file in the pinned llama.cpp source, so it needs no weights.
 */

#include "llamacpp_token_text.h"

#include <cstdio>
#include <string>

using runanywhere::llamacpp_internal::is_tool_call_tag;
using runanywhere::llamacpp_internal::reply_token_text;

static int failures = 0;

static void expect(const char* what, bool ok) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        ++failures;
    }
}

int main() {
    expect("start tag of an LFM2 call", is_tool_call_tag("<|tool_call_start|>"));
    expect("end tag of an LFM2 call", is_tool_call_tag("<|tool_call_end|>"));
    expect("end of turn is no tool call tag", !is_tool_call_tag("<|im_end|>"));

    llama_backend_init();
    llama_model_params params = llama_model_default_params();
    params.vocab_only = true;
    llama_model* model =
        llama_model_load_from_file(RAC_LLAMACPP_MODELS_DIR "/ggml-vocab-qwen2.gguf", params);
    expect("vocab file", model != nullptr);
    if (model) {
        const llama_vocab* vocab = llama_model_get_vocab(model);
        std::string text;
        for (const llama_token token : common_tokenize(vocab, "<|im_start|>Hi, Zoe!<|im_end|>",
                                                       /*add_special=*/false,
                                                       /*parse_special=*/true)) {
            text += reply_token_text(vocab, token);
        }
        expect("other special tokens stay hidden", text == "Hi, Zoe!");
        llama_model_free(model);
    }
    llama_backend_free();

    std::printf("%s\n", failures == 0 ? "llamacpp_token_text: OK" : "llamacpp_token_text: FAILED");
    return failures == 0 ? 0 : 1;
}

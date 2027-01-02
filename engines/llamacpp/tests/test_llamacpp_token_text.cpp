/**
 * @file test_llamacpp_token_text.cpp
 * @brief Which special tokens of a reply the caller gets to see.
 *
 * Runs on a vocab-only file in the pinned llama.cpp source, so it needs no weights.
 */

#include "gguf.h"
#include "llamacpp_token_text.h"

#include <cstdio>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

using runanywhere::llamacpp_internal::reply_token_text;

static int failures = 0;

static void expect(const char* what, bool ok) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        ++failures;
    }
}

/** No vocab file in the llama.cpp source has the tags of an LFM2 call, so this writes the qwen2 one
 *  with the tags in place of two of its control tokens. `<|im_end|>` stays. */
static bool write_vocab_with_tool_tags(const std::string& path) {
    gguf_context* file = gguf_init_from_file(RAC_LLAMACPP_MODELS_DIR "/ggml-vocab-qwen2.gguf",
                                             {/*.no_alloc =*/true, /*.ctx =*/nullptr});
    if (!file) {
        return false;
    }
    const char* key = "tokenizer.ggml.tokens";
    const int64_t id = gguf_find_key(file, key);
    std::vector<std::string> tokens;
    for (size_t i = 0; i < gguf_get_arr_n(file, id); ++i) {
        const std::string token = gguf_get_arr_str(file, id, i);
        tokens.push_back(token == "<|endoftext|>"  ? "<|tool_call_start|>"
                         : token == "<|im_start|>" ? "<|tool_call_end|>"
                                                   : token);
    }
    std::vector<const char*> pointers;
    for (const std::string& token : tokens) {
        pointers.push_back(token.c_str());
    }
    gguf_set_arr_str(file, key, pointers.data(), pointers.size());
    const bool written = gguf_write_to_file(file, path.c_str(), /*only_meta=*/false);
    gguf_free(file);
    return written;
}

int main() {
    // Two runs at the same time must not share the file.
    const std::string name = "rac_vocab_" + std::to_string(std::random_device{}()) + ".gguf";
    const std::string path = (std::filesystem::temp_directory_path() / name).string();
    if (!write_vocab_with_tool_tags(path)) {
        std::fprintf(stderr, "FAIL write the vocab file\n");
        return 1;
    }

    llama_backend_init();
    llama_model_params params = llama_model_default_params();
    params.vocab_only = true;
    llama_model* model = llama_model_load_from_file(path.c_str(), params);
    expect("load the vocab file", model != nullptr);
    if (model) {
        const llama_vocab* vocab = llama_model_get_vocab(model);
        const std::string call = "<|tool_call_start|>[get_time()]<|tool_call_end|>";
        std::string text;
        for (const llama_token token : common_tokenize(vocab, call + "Hi, Zoe!<|im_end|>",
                                                       /*add_special=*/false,
                                                       /*parse_special=*/true)) {
            text += reply_token_text(vocab, token);
        }
        expect("the tags stay, the end of turn is hidden", text == call + "Hi, Zoe!");
        llama_model_free(model);
    }
    llama_backend_free();
    std::filesystem::remove(path);

    std::printf("%s\n", failures == 0 ? "llamacpp_token_text: OK" : "llamacpp_token_text: FAILED");
    return failures == 0 ? 0 : 1;
}

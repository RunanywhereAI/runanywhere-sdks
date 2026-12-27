/**
 * @file test_llamacpp_embedding_prefix.cpp
 * @brief The task prefixes the llama.cpp engine puts in front of texts to embed, and how a long
 *        text keeps its prefix in every window.
 */

#include "embedding_prefix.h"
#include "embedding_windows.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace {

using runanywhere::llamacpp_internal::embedding_windows;
using runanywhere::llamacpp_internal::tokenize_for_embedding;

constexpr size_t kWindowSize = 24;

/** The tokens as text, with the start and end tokens spelled out. */
std::string spell(const llama_vocab* vocabulary, const std::vector<llama_token>& tokens) {
    std::string text(4096, '\0');
    const int32_t length =
        llama_detokenize(vocabulary, tokens.data(), static_cast<int32_t>(tokens.size()),
                         text.data(), static_cast<int32_t>(text.size()), false, true);
    text.resize(length > 0 ? static_cast<size_t>(length) : 0);
    return text;
}

/** U+2581 is the tokenizer's own sign for a space, so it counts as one. */
std::string without_whitespace(std::string text) {
    const std::string sign = "\u2581";
    for (size_t at = text.find(sign); at != std::string::npos; at = text.find(sign)) {
        text.erase(at, sign.size());
    }
    std::erase_if(text, [](char c) { return c == ' ' || c == '\n'; });
    return text;
}

/**
 * Every window must have the tokens of prefix + piece as a text of its own, no piece may be empty,
 * and the pieces must give the text.
 */
bool keeps_prefix(const llama_vocab* vocabulary, const std::string& prefix, const std::string& text,
                  size_t window_size, size_t expected_windows = 0) {
    std::vector<llama_token> tokens;
    std::vector<std::vector<llama_token>> windows;
    if (tokenize_for_embedding(vocabulary, prefix + text, &tokens) != RAC_SUCCESS ||
        embedding_windows(vocabulary, prefix, text, tokens, window_size, SIZE_MAX, &windows) !=
            RAC_SUCCESS ||
        (expected_windows != 0 && windows.size() != expected_windows)) {
        return false;
    }
    const std::string start = "<bos>";
    const std::string end = "<eos>";
    std::string joined;
    for (const std::vector<llama_token>& window : windows) {
        const std::string spelled = spell(vocabulary, window);
        if (window.size() > window_size || !spelled.starts_with(start + prefix) ||
            !spelled.ends_with(end)) {
            std::fprintf(stderr, "  window: \"%s\"\n", spelled.c_str());
            return false;
        }
        const std::string content =
            spelled.substr(start.size(), spelled.size() - start.size() - end.size());
        const std::string piece = content.substr(prefix.size());
        std::vector<llama_token> alone;
        if (without_whitespace(piece).empty() ||
            tokenize_for_embedding(vocabulary, content, &alone) != RAC_SUCCESS || alone != window) {
            std::fprintf(stderr, "  not the tokens of its own text: \"%s\"\n", spelled.c_str());
            return false;
        }
        joined += piece;
    }
    return without_whitespace(joined) == without_whitespace(text);
}

/** Uses the tokenizer of Gemma 4, which splits these texts like EmbeddingGemma 2. */
int check_windows() {
    llama_model_kv_override overrides[2] = {};
    std::snprintf(overrides[0].key, sizeof(overrides[0].key), "tokenizer.ggml.add_eos_token");
    overrides[0].tag = LLAMA_KV_OVERRIDE_TYPE_BOOL;
    overrides[0].val_bool = true;
    llama_model_params params = llama_model_default_params();
    params.vocab_only = true;
    params.kv_overrides = overrides;
    llama_model* model =
        llama_model_load_from_file(RAC_LLAMACPP_MODELS_DIR "/ggml-vocab-gemma-4.gguf", params);
    if (model == nullptr) {
        std::fprintf(stderr, "FAIL cannot load the Gemma 4 vocabulary\n");
        return 1;
    }
    const llama_vocab* vocabulary = llama_model_get_vocab(model);
    const std::string prefix = "title: none | text: ";
    int failures = 0;

    // Digits are one token each and have no space of their own, words carry theirs, and the last
    // unit has characters of several tokens. One more unit each time moves the end of the text over
    // every place in the window.
    for (const std::string& unit :
         {std::string("7"), std::string("word "), std::string("ab 12 "), std::string("7 \n "),
          std::string("\U0001FAE8\u4F60"), std::string("ab\u2581")}) {
        std::string text;
        for (size_t repeat = 1; repeat <= 60; ++repeat) {
            text += unit;
            for (const char* ending : {"", " ", "\u2581", "end"}) {
                if (!keeps_prefix(vocabulary, prefix, text + ending, kWindowSize)) {
                    std::fprintf(stderr, "FAIL windows: \"%s\" x %zu + \"%s\"\n", unit.c_str(),
                                 repeat, ending);
                    ++failures;
                }
            }
        }
    }
    // The tokens of a text with a broken character do not spell it. Its windows keep the prefix
    // too.
    std::string broken;
    for (int repeat = 0; repeat < 60; ++repeat) {
        broken += "a\xFF";
    }
    std::vector<llama_token> broken_tokens;
    std::vector<std::vector<llama_token>> broken_windows;
    const bool split_broken =
        tokenize_for_embedding(vocabulary, prefix + broken, &broken_tokens) == RAC_SUCCESS &&
        embedding_windows(vocabulary, prefix, broken, broken_tokens, kWindowSize, SIZE_MAX,
                          &broken_windows) == RAC_SUCCESS;
    if (!split_broken || broken_windows.size() < 2 ||
        !std::ranges::all_of(broken_windows, [&](const std::vector<llama_token>& window) {
            const std::string spelled = spell(vocabulary, window);
            return window.size() <= kWindowSize && spelled.starts_with("<bos>" + prefix) &&
                   spelled.ends_with("<eos>");
        })) {
        std::fprintf(stderr, "FAIL a text with a broken character\n");
        ++failures;
    }
    // Digits that fill the first window, then a word that must join the space of the prefix, or
    // only a space, which must not become a window.
    const std::string full(503, '7');
    if (!keeps_prefix(vocabulary, prefix, full + "hello", 512, 2) ||
        !keeps_prefix(vocabulary, prefix, full + " ", 512, 1)) {
        std::fprintf(stderr, "FAIL the text after a full window\n");
        ++failures;
    }

    std::vector<llama_token> tokens;
    std::vector<std::vector<llama_token>> windows;
    const std::string digits(100, '7');
    const auto split = [&](const std::string& used_prefix, size_t window_size, size_t max_windows) {
        return tokenize_for_embedding(vocabulary, used_prefix + digits, &tokens) == RAC_SUCCESS &&
               embedding_windows(vocabulary, used_prefix, digits, tokens, window_size, max_windows,
                                 &windows) == RAC_SUCCESS;
    };
    const auto joined = [&] {
        std::vector<llama_token> all;
        for (const std::vector<llama_token>& window : windows) {
            all.insert(all.end(), window.begin(), window.end());
        }
        return all;
    };
    if (!split(prefix, kWindowSize, 1) || windows.size() != 1) {
        std::fprintf(stderr, "FAIL truncating must give one window\n");
        ++failures;
    }
    if (!split(prefix, 1000, SIZE_MAX) || windows.size() != 1 || windows[0] != tokens) {
        std::fprintf(stderr, "FAIL a text that fits must not change\n");
        ++failures;
    }
    if (!split("", kWindowSize, SIZE_MAX) || windows.size() < 2 || joined() != tokens) {
        std::fprintf(stderr, "FAIL without a prefix the tokens must be split as they are\n");
        ++failures;
    }
    if (!split(prefix, 4, SIZE_MAX) || joined() != tokens) {
        std::fprintf(stderr, "FAIL a prefix that fills the window must not be repeated\n");
        ++failures;
    }
    llama_model_free(model);
    return failures;
}

}  // namespace

int main() {
    struct Case {
        std::string_view architecture;
        int32_t input_type;
        std::string_view expected;
    };
    int failures = 0;
    for (const Case& c : {
             // google/embeddinggemma-2 and embeddinggemma-300m, config_sentence_transformers.json.
             Case{"gemma-embedding2", RAC_EMBEDDINGS_INPUT_TYPE_QUERY,
                  "task: search result | query: "},
             Case{"gemma-embedding2", RAC_EMBEDDINGS_INPUT_TYPE_DOCUMENT, "title: none | text: "},
             Case{"gemma-embedding2", RAC_EMBEDDINGS_INPUT_TYPE_UNSPECIFIED, ""},
             Case{"gemma-embedding", RAC_EMBEDDINGS_INPUT_TYPE_QUERY,
                  "task: search result | query: "},
             Case{"gemma-embedding", RAC_EMBEDDINGS_INPUT_TYPE_DOCUMENT, "title: none | text: "},
             Case{"bert", RAC_EMBEDDINGS_INPUT_TYPE_QUERY, ""},
             Case{"", RAC_EMBEDDINGS_INPUT_TYPE_DOCUMENT, ""},
         }) {
        const std::string_view actual =
            runanywhere::llamacpp_internal::embedding_prefix(c.architecture, c.input_type);
        if (actual != c.expected) {
            std::fprintf(stderr, "FAIL %.*s input_type=%d: \"%.*s\"\n",
                         static_cast<int>(c.architecture.size()), c.architecture.data(),
                         c.input_type, static_cast<int>(actual.size()), actual.data());
            ++failures;
        }
    }
    failures += check_windows();
    std::printf("test_llamacpp_embedding_prefix: %d failures\n", failures);
    return failures == 0 ? 0 : 1;
}

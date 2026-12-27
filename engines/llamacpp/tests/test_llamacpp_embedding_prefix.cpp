/**
 * @file test_llamacpp_embedding_prefix.cpp
 * @brief The task prefixes the llama.cpp engine puts in front of texts to embed, and how a long
 *        text keeps its prefix in every window.
 */

#include "embedding_prefix.h"

#include <cstdio>
#include <string_view>
#include <vector>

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

    using Windows = std::vector<std::vector<int32_t>>;
    struct WindowCase {
        const char* name;
        std::vector<int32_t> tokens;
        size_t lead;
        size_t window_size;
        Windows expected;
    };
    for (const WindowCase& c : {
             WindowCase{"fits in one window", {1, 2, 3, 4}, 2, 4, {{1, 2, 3, 4}}},
             WindowCase{"repeats the prefix", {1, 2, 3, 4, 5, 6, 7}, 2, 4,
                        {{1, 2, 3, 4}, {1, 2, 5, 6}, {1, 2, 7}}},
             WindowCase{"no prefix", {1, 2, 3, 4, 5}, 0, 2, {{1, 2}, {3, 4}, {5}}},
             WindowCase{"prefix fills the window", {1, 2, 3, 4}, 2, 2, {{1, 2}, {3, 4}}},
             WindowCase{"no tokens", {}, 0, 4, {}},
         }) {
        if (runanywhere::llamacpp_internal::embedding_windows(c.tokens, c.lead, c.window_size) !=
            c.expected) {
            std::fprintf(stderr, "FAIL windows: %s\n", c.name);
            ++failures;
        }
    }
    std::printf("test_llamacpp_embedding_prefix: %d failures\n", failures);
    return failures == 0 ? 0 : 1;
}

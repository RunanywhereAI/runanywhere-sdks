#ifndef RUNANYWHERE_LLAMACPP_EMBEDDING_PREFIX_H
#define RUNANYWHERE_LLAMACPP_EMBEDDING_PREFIX_H

/**
 * The text a search embedder was trained to see in front of a query and of a document.
 *
 * GGUF files do not carry it, so it is listed here by the file's `general.architecture`.
 * Only add an architecture whose models all share one pair, taken from the publisher's
 * config_sentence_transformers.json.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "rac/features/embeddings/rac_embeddings_types.h"

namespace runanywhere::llamacpp_internal {

/** Empty for other architectures, and when the caller did not say what the text is for. */
inline std::string_view embedding_prefix(std::string_view architecture, int32_t input_type) {
    if (architecture == "gemma-embedding" || architecture == "gemma-embedding2") {
        switch (input_type) {
            case RAC_EMBEDDINGS_INPUT_TYPE_QUERY:
                return "task: search result | query: ";
            case RAC_EMBEDDINGS_INPUT_TYPE_DOCUMENT:
                return "title: none | text: ";
            default:
                break;
        }
    }
    return {};
}

/**
 * Splits the tokens of one text into windows that are embedded on their own.
 *
 * Every window after the first starts with the first `lead` tokens again, so a long text keeps
 * its prefix throughout. A lead that would leave no room for text is not repeated.
 */
inline std::vector<std::vector<int32_t>> embedding_windows(const std::vector<int32_t>& tokens,
                                                           size_t lead, size_t window_size) {
    std::vector<std::vector<int32_t>> windows;
    if (window_size == 0) {
        return windows;
    }
    const size_t repeated = lead < window_size && lead <= tokens.size() ? lead : 0;
    for (size_t offset = 0; offset < tokens.size();) {
        std::vector<int32_t> window;
        if (offset > 0) {
            window.assign(tokens.begin(), tokens.begin() + static_cast<std::ptrdiff_t>(repeated));
        }
        const size_t count = std::min(window_size - window.size(), tokens.size() - offset);
        const auto first = tokens.begin() + static_cast<std::ptrdiff_t>(offset);
        window.insert(window.end(), first, first + static_cast<std::ptrdiff_t>(count));
        windows.push_back(std::move(window));
        offset += count;
    }
    return windows;
}

}  // namespace runanywhere::llamacpp_internal

#endif  // RUNANYWHERE_LLAMACPP_EMBEDDING_PREFIX_H

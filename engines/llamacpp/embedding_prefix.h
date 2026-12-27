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
 * Every window starts with the text's first `lead` tokens and ends with its last `trail` tokens, so
 * each piece of a long text has the prefix and the end token the model expects. If they would leave
 * no room for text, the tokens are split as they are.
 */
inline std::vector<std::vector<int32_t>> embedding_windows(const std::vector<int32_t>& tokens,
                                                           size_t lead, size_t trail,
                                                           size_t window_size) {
    if (tokens.empty() || window_size == 0) {
        return {};
    }
    if (tokens.size() <= window_size) {
        return {tokens};
    }
    if (lead + trail >= window_size) {
        lead = 0;
        trail = 0;
    }
    const auto text_begin = tokens.begin() + static_cast<std::ptrdiff_t>(lead);
    const auto text_end = tokens.end() - static_cast<std::ptrdiff_t>(trail);
    const auto room = static_cast<std::ptrdiff_t>(window_size - lead - trail);

    std::vector<std::vector<int32_t>> windows;
    for (auto piece = text_begin; piece != text_end;) {
        const auto piece_end = piece + std::min(room, text_end - piece);
        std::vector<int32_t> window(tokens.begin(), text_begin);
        window.insert(window.end(), piece, piece_end);
        window.insert(window.end(), text_end, tokens.end());
        windows.push_back(std::move(window));
        piece = piece_end;
    }
    return windows;
}

}  // namespace runanywhere::llamacpp_internal

#endif  // RUNANYWHERE_LLAMACPP_EMBEDDING_PREFIX_H

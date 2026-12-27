#ifndef RUNANYWHERE_LLAMACPP_EMBEDDING_PREFIX_H
#define RUNANYWHERE_LLAMACPP_EMBEDDING_PREFIX_H

/**
 * The text a search embedder was trained to see in front of a query and of a document.
 *
 * GGUF files do not carry it, so it is listed here by the file's `general.architecture`.
 * Only add an architecture whose models all share one pair, taken from the publisher's
 * config_sentence_transformers.json.
 */

#include <string_view>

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

}  // namespace runanywhere::llamacpp_internal

#endif  // RUNANYWHERE_LLAMACPP_EMBEDDING_PREFIX_H

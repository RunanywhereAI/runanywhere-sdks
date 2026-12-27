#ifndef RUNANYWHERE_LLAMACPP_EMBEDDING_WINDOWS_H
#define RUNANYWHERE_LLAMACPP_EMBEDDING_WINDOWS_H

/**
 * Splits a text that is longer than an embedder's window into windows that are embedded on their
 * own.
 */

#include <llama.h>

#include <cstddef>
#include <string>
#include <vector>

#include "rac/core/rac_error.h"

namespace runanywhere::llamacpp_internal {

/** The tokens of `text`, with the start and end tokens the vocabulary asks for. */
rac_result_t tokenize_for_embedding(const llama_vocab* vocabulary, const std::string& text,
                                    std::vector<llama_token>* output);

/**
 * Splits `tokens`, the tokens of `prefix` followed by a text, into windows of at most
 * `window_size` tokens. Stops after `max_windows` windows.
 *
 * With a prefix, every window reads as the start token, the whole prefix, a piece of the text and
 * the end token. Without one, or if the prefix leaves no room for text, the tokens are split as
 * they are.
 */
rac_result_t embedding_windows(const llama_vocab* vocabulary, const std::string& prefix,
                               const std::vector<llama_token>& tokens, size_t window_size,
                               size_t max_windows, std::vector<std::vector<llama_token>>* output);

}  // namespace runanywhere::llamacpp_internal

#endif  // RUNANYWHERE_LLAMACPP_EMBEDDING_WINDOWS_H

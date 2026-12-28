/**
 * @file embedding_windows.cpp
 * @brief Splits long texts into windows that keep the embedder's prefix and end token.
 */

#include "embedding_windows.h"

#include <algorithm>
#include <climits>
#include <string_view>
#include <utility>

namespace runanywhere::llamacpp_internal {
namespace {

constexpr const char* kWhitespace = " \t\r\n";

std::string token_text(const llama_vocab* vocabulary, llama_token token) {
    // A negative result is the size of a longer piece. The buffer is then not filled, so ask again.
    std::string piece(16, '\0');
    int32_t length = llama_token_to_piece(vocabulary, token, piece.data(),
                                          static_cast<int32_t>(piece.size()), 0, true);
    if (length < 0) {
        piece.resize(static_cast<size_t>(-length));
        length = llama_token_to_piece(vocabulary, token, piece.data(),
                                      static_cast<int32_t>(piece.size()), 0, true);
    }
    piece.resize(static_cast<size_t>(std::max(length, 0)));
    return piece;
}

/** The text with every U+2581, the tokenizer's own sign for a space, as the space it stands for. */
std::string with_plain_spaces(std::string text) {
    constexpr std::string_view kSpaceSign = "\xE2\x96\x81";
    for (size_t at = text.find(kSpaceSign); at != std::string::npos;
         at = text.find(kSpaceSign, at + 1)) {
        text.replace(at, kSpaceSign.size(), " ");
    }
    return text;
}

bool ends_character(const std::string& text, size_t end) {
    return end >= text.size() || (static_cast<unsigned char>(text[end]) & 0xC0) != 0x80;
}

/**
 * Where `text` can be cut, in rising order: the ends of its tokens that also end a character. If
 * the tokens do not spell the text, the ends of its characters.
 */
std::vector<size_t> cuts_of_text(const llama_vocab* vocabulary, const std::string& prefix,
                                 const std::string& text, const std::vector<llama_token>& tokens) {
    const std::string whole = prefix + text;
    std::vector<size_t> cuts;
    std::string spelled;
    const auto first = tokens.begin() + (llama_vocab_get_add_bos(vocabulary) ? 1 : 0);
    const auto last = tokens.end() - (llama_vocab_get_add_eos(vocabulary) ? 1 : 0);
    for (auto token = first; token < last; ++token) {
        spelled += token_text(vocabulary, *token);
        if (spelled.size() > prefix.size() && ends_character(whole, spelled.size())) {
            cuts.push_back(spelled.size() - prefix.size());
        }
    }
    if (spelled != whole) {
        cuts.clear();
        for (size_t end = 1; end <= text.size(); ++end) {
            if (ends_character(text, end)) {
                cuts.push_back(end);
            }
        }
    }
    return cuts;
}

/**
 * Tokenizes the prefix together with each piece of the text, so a window has the tokens that its
 * piece would have as a text of its own. Gives no windows if the prefix leaves no room for text.
 */
rac_result_t prefixed_windows(const llama_vocab* vocabulary, const std::string& prefix,
                              const std::string& text, const std::vector<llama_token>& tokens,
                              size_t window_size, size_t max_windows,
                              std::vector<std::vector<llama_token>>* output) {
    const std::vector<size_t> cuts = cuts_of_text(vocabulary, prefix, text, tokens);
    size_t begin = 0;
    auto next_cut = cuts.begin();
    while (next_cut != cuts.end() && output->size() < max_windows) {
        auto cut = next_cut +
                   std::min(cuts.end() - next_cut, static_cast<std::ptrdiff_t>(window_size)) - 1;
        std::vector<llama_token> window;
        while (true) {
            const rac_result_t rc = tokenize_for_embedding(
                vocabulary, prefix + text.substr(begin, *cut - begin), &window);
            if (rc != RAC_SUCCESS) {
                return rc;
            }
            if (window.size() <= window_size) {
                break;
            }
            if (cut == next_cut) {
                output->clear();
                return RAC_SUCCESS;
            }
            // One cut can take away several tokens, so do not go back more than halfway at once.
            const auto excess = static_cast<std::ptrdiff_t>(window.size() - window_size);
            cut -= std::min(excess, (cut - next_cut + 1) / 2);
        }
        output->push_back(std::move(window));
        // The prefix ends with a space, so the next piece must not start with one. If only
        // whitespace is left, there is nothing to embed.
        begin = text.find_first_not_of(kWhitespace, *cut);
        next_cut =
            begin == std::string::npos ? cuts.end() : std::upper_bound(cut, cuts.end(), begin);
    }
    return RAC_SUCCESS;
}

}  // namespace

rac_result_t tokenize_for_embedding(const llama_vocab* vocabulary, const std::string& text,
                                    std::vector<llama_token>* output) {
    if (text.size() > static_cast<size_t>(INT32_MAX)) {
        return RAC_ERROR_TEXT_TOO_LONG;
    }
    const auto text_length = static_cast<int32_t>(text.size());
    int32_t token_count =
        llama_tokenize(vocabulary, text.c_str(), text_length, nullptr, 0, true, true);
    if (token_count == INT32_MIN) {
        return RAC_ERROR_TEXT_TOO_LONG;
    }
    if (token_count < 0) {
        token_count = -token_count;
    }
    if (token_count <= 0) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    output->resize(static_cast<size_t>(token_count));
    const int32_t written = llama_tokenize(vocabulary, text.c_str(), text_length, output->data(),
                                           token_count, true, true);
    if (written <= 0 || written > token_count) {
        output->clear();
        return RAC_ERROR_INFERENCE_FAILED;
    }
    output->resize(static_cast<size_t>(written));
    return RAC_SUCCESS;
}

rac_result_t embedding_windows(const llama_vocab* vocabulary, const std::string& prefix,
                               const std::string& text, const std::vector<llama_token>& tokens,
                               size_t window_size, size_t max_windows,
                               std::vector<std::vector<llama_token>>* output) {
    output->clear();
    if (tokens.empty() || window_size == 0 || max_windows == 0) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (tokens.size() <= window_size) {
        output->push_back(tokens);
        return RAC_SUCCESS;
    }
    if (!prefix.empty()) {
        const rac_result_t rc = prefixed_windows(vocabulary, prefix, with_plain_spaces(text),
                                                 tokens, window_size, max_windows, output);
        if (rc != RAC_SUCCESS || !output->empty()) {
            return rc;
        }
    }
    for (auto piece = tokens.begin(); piece != tokens.end() && output->size() < max_windows;) {
        const auto piece_end =
            piece + std::min(static_cast<std::ptrdiff_t>(window_size), tokens.end() - piece);
        output->emplace_back(piece, piece_end);
        piece = piece_end;
    }
    return RAC_SUCCESS;
}

}  // namespace runanywhere::llamacpp_internal

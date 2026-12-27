/**
 * @file embedding_windows.cpp
 * @brief Splits long texts into windows that keep the embedder's prefix and end token.
 */

#include "embedding_windows.h"

#include <algorithm>
#include <climits>
#include <iterator>
#include <utility>

namespace runanywhere::llamacpp_internal {
namespace {

/** What each window has around its piece of the text. */
struct WindowFrame {
    /** The start token and the prefix without its last space. */
    std::vector<llama_token> lead;
    /** The prefix's last space, for a piece that does not start with one. */
    std::vector<llama_token> space;
    std::vector<llama_token> end;

    size_t size() const { return lead.size() + space.size() + end.size(); }
};

bool starts_with_space(const llama_vocab* vocabulary, llama_token token) {
    // A negative result is the size of a longer piece. The buffer is then not filled, so ask again.
    std::string piece(16, '\0');
    int32_t length = llama_token_to_piece(vocabulary, token, piece.data(),
                                          static_cast<int32_t>(piece.size()), 0, false);
    if (length < 0) {
        piece.resize(static_cast<size_t>(-length));
        length = llama_token_to_piece(vocabulary, token, piece.data(),
                                      static_cast<int32_t>(piece.size()), 0, false);
    }
    return length > 0 && piece.front() == ' ';
}

rac_result_t make_frame(const llama_vocab* vocabulary, const std::string& prefix,
                        const std::vector<llama_token>& tokens, WindowFrame* frame) {
    if (prefix.empty()) {
        return RAC_SUCCESS;
    }
    // The space at the end of the prefix becomes part of the first word, or a token of its own in
    // front of a digit. The prefix without it always has the same tokens.
    const std::string trimmed = prefix.substr(0, prefix.find_last_not_of(' ') + 1);
    const rac_result_t lead_rc = tokenize_for_embedding(vocabulary, trimmed, &frame->lead);
    if (lead_rc != RAC_SUCCESS) {
        return lead_rc;
    }
    std::vector<llama_token> whole;
    const rac_result_t whole_rc = tokenize_for_embedding(vocabulary, prefix, &whole);
    if (whole_rc != RAC_SUCCESS) {
        return whole_rc;
    }
    if (llama_vocab_get_add_eos(vocabulary)) {
        frame->end = {llama_vocab_eos(vocabulary)};
        frame->lead.pop_back();
        whole.pop_back();
    }
    const auto starts_with_lead = [&](const std::vector<llama_token>& other) {
        return other.size() >= frame->lead.size() &&
               std::equal(frame->lead.begin(), frame->lead.end(), other.begin());
    };
    if (!starts_with_lead(whole) || !starts_with_lead(tokens)) {
        return RAC_ERROR_INFERENCE_FAILED;
    }
    frame->space.assign(whole.begin() + std::ssize(frame->lead), whole.end());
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
                               const std::vector<llama_token>& tokens, size_t window_size,
                               size_t max_windows, std::vector<std::vector<llama_token>>* output) {
    output->clear();
    if (tokens.empty() || window_size == 0 || max_windows == 0) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (tokens.size() <= window_size) {
        output->push_back(tokens);
        return RAC_SUCCESS;
    }

    WindowFrame frame;
    const rac_result_t frame_rc = make_frame(vocabulary, prefix, tokens, &frame);
    if (frame_rc != RAC_SUCCESS) {
        return frame_rc;
    }
    if (frame.size() >= window_size) {
        frame = {};
    }

    auto piece = tokens.begin() + std::ssize(frame.lead);
    const auto text_end = tokens.end() - std::ssize(frame.end);
    while (piece != text_end && output->size() < max_windows) {
        std::vector<llama_token> window = frame.lead;
        if (!frame.space.empty() && !starts_with_space(vocabulary, *piece)) {
            window.insert(window.end(), frame.space.begin(), frame.space.end());
        }
        const auto room =
            static_cast<std::ptrdiff_t>(window_size - window.size()) - std::ssize(frame.end);
        const auto piece_end = piece + std::min<std::ptrdiff_t>(room, text_end - piece);
        window.insert(window.end(), piece, piece_end);
        window.insert(window.end(), frame.end.begin(), frame.end.end());
        output->push_back(std::move(window));
        piece = piece_end;
    }
    return RAC_SUCCESS;
}

}  // namespace runanywhere::llamacpp_internal

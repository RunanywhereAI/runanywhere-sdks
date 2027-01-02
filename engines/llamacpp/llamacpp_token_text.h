#ifndef RUNANYWHERE_LLAMACPP_TOKEN_TEXT_H
#define RUNANYWHERE_LLAMACPP_TOKEN_TEXT_H

/**
 * What the caller of the llama.cpp engine sees of one generated token when no
 * chat format parses the reply.
 */

#include "common.h"

#include <string>
#include <string_view>

namespace runanywhere::llamacpp_internal {

/** The tags around an LFM2 tool call. Commons finds the call by them. */
inline bool is_tool_call_tag(std::string_view text) {
    return text == "<|tool_call_start|>" || text == "<|tool_call_end|>";
}

/** Special tokens stay hidden, except the tags of a tool call: without them the call reads as
 *  ordinary text and the tool never runs. */
inline std::string reply_token_text(const llama_vocab* vocab, llama_token token) {
    if (llama_vocab_is_control(vocab, token)) {
        std::string text = common_token_to_piece(vocab, token, true);
        return is_tool_call_tag(text) ? text : std::string();
    }
    return common_token_to_piece(vocab, token, false);
}

}  // namespace runanywhere::llamacpp_internal

#endif  // RUNANYWHERE_LLAMACPP_TOKEN_TEXT_H

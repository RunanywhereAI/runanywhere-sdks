#ifndef RUNANYWHERE_LLAMACPP_CHAT_FORMAT_H
#define RUNANYWHERE_LLAMACPP_CHAT_FORMAT_H

/**
 * Chat formats that llama_chat_apply_template does not know.
 *
 * That function matches a fixed list of older templates. Newer models (Muse
 * Glimmer, Inkling 2) ship a Jinja template and answer in their own message
 * markup, so they need the template rendered and the reply parsed. llama.cpp's
 * `common` library does both; this unit turns its result into the text the rest
 * of the SDK already reads:
 *
 *   <think>reasoning</think>answer
 *
 * Tools are not passed to llama.cpp. Commons describes them in the prompt, and the
 * `<tool_call>` text the model writes is part of the answer.
 *
 * Nothing here needs a context or weights, so the tests run on template text.
 */

#include "chat.h"
#include "common.h"

#include <llama.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace runanywhere {
namespace llamacpp_internal {

struct ChatMessage {
    std::string role;
    std::string content;
    // Placed before the content when the message carries an image.
    std::string media_marker;
};

/** One request: the prompt to run, and the reply parser that belongs to it. */
class ChatExchange {
   public:
    ChatExchange(const common_chat_templates* templates, const llama_vocab* vocab,
                 const common_chat_templates_inputs& inputs);

    std::string prompt() const { return session_.prompt().str(); }

    /**
     * Tokens of prompt(). Turn markers count as control tokens only where the template
     * wrote them, so a marker typed by the user stays plain text.
     *
     * @param starts_context Add the vocabulary's BOS and EOS, as for a new context.
     */
    std::vector<llama_token> tokenize(const llama_vocab* vocab, bool starts_context) const;

    /** Extra stop strings the template asks for. */
    const std::vector<std::string>& stops() const { return session_.additional_stops(); }

    /** Add one raw token (special tokens rendered). Returns the new SDK text, often empty. */
    std::string feed(const std::string& piece, llama_token token);

    /** End of generation. Returns whatever is left. */
    std::string finish();

   private:
    std::string new_text(const common_chat_msg& message);

    common_chat_session session_;
    common_chat_input pending_;  // holds a character split across tokens
    std::size_t reasoning_sent_ = 0;
    std::size_t content_sent_ = 0;
    bool thinking_open_ = false;
};

class ChatFormat {
   public:
    /** Null when the model has no template, or llama_chat_apply_template can handle it. */
    static std::unique_ptr<ChatFormat> for_model(const llama_model* model);

    /** Same rule on template text alone. */
    static std::unique_ptr<ChatFormat> for_template(const std::string& source);

    /**
     * @param direct_answer Skip the reasoning phase and start in the answer. Needed when the
     *        caller turned thinking off, and when a grammar constrains the output: the grammar
     *        describes the answer, not the model's own markup around it.
     * @return Null when the template rejects the messages.
     */
    std::unique_ptr<ChatExchange> start(const std::vector<ChatMessage>& messages,
                                        bool direct_answer) const;

   private:
    ChatFormat(common_chat_templates_ptr templates, const llama_vocab* vocab,
               bool has_thinking_switch);

    common_chat_templates_ptr templates_;
    const llama_vocab* vocab_;
    bool has_thinking_switch_;
};

}  // namespace llamacpp_internal
}  // namespace runanywhere

#endif  // RUNANYWHERE_LLAMACPP_CHAT_FORMAT_H

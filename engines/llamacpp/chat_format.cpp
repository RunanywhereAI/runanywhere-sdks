#include "chat_format.h"

#include <exception>
#include <string_view>
#include <utility>

#include "features/common/utf8_stream_boundary.h"
#include "rac/core/rac_logger.h"

namespace runanywhere {
namespace llamacpp_internal {

namespace {

constexpr const char* kLogCategory = "LLM.LlamaCpp.Chat";

bool known_to_llama_chat_apply_template(const char* source) {
    const llama_chat_message probe{"user", "x"};
    try {
        return llama_chat_apply_template(source, &probe, 1, true, nullptr, 0) >= 0;
    } catch (const std::exception&) {
        return false;
    }
}

/** Same test llama.cpp's own parsers use to see whether a template can turn thinking off. */
bool has_thinking_switch(std::string_view source) {
    return source.find("enable_thinking") != std::string_view::npos;
}

common_chat_msg to_common(const ChatMessage& message) {
    common_chat_msg out;
    out.role = message.role;
    if (message.media_marker.empty()) {
        out.content = message.content;
        return out;
    }
    common_chat_msg_content_part media;
    media.type = "media_marker";
    media.text = message.media_marker;
    common_chat_msg_content_part text;
    text.type = "text";
    text.text = message.content;
    out.content_parts = {std::move(media), std::move(text)};
    return out;
}

/** Commons finds thinking and tool calls by their tags in the reply text. Reasoning that
 *  quotes one must not close its own block or run a call it only drafted, as Muse Glimmer
 *  does. `</think>` becomes `</think >`: what was already streamed stays a prefix. */
std::string without_reply_tags(std::string reasoning) {
    for (const std::string_view tag :
         {"<think>", "</think>", "<thinking>", "</thinking>", "<tool_call>", "</tool_call>",
          "<|tool_call_start|>", "<|tool_call_end|>"}) {
        for (size_t at = reasoning.find(tag); at != std::string::npos;
             at = reasoning.find(tag, at + tag.size())) {
            reasoning.insert(at + tag.size() - 1, 1, ' ');
        }
    }
    return reasoning;
}

}  // namespace

ChatExchange::ChatExchange(const common_chat_templates* templates, const llama_vocab* vocab,
                           const common_chat_templates_inputs& inputs)
    : session_(templates, vocab, inputs),
      // A direct answer starts after an empty reasoning block that is already in the prompt.
      reasoning_sent_(session_.msg().reasoning_content.size()),
      content_sent_(session_.msg().content.size()) {}

std::vector<llama_token> ChatExchange::tokenize(const llama_vocab* vocab,
                                                bool starts_context) const {
    std::vector<llama_token> tokens;
    if (starts_context && llama_vocab_get_add_bos(vocab)) {
        tokens.push_back(llama_vocab_bos(vocab));
    }
    for (const auto& part : session_.prompt().parts) {
        const auto piece = common_tokenize(vocab, part.text, /*add_special=*/false,
                                           /*parse_special=*/!part.is_input());
        tokens.insert(tokens.end(), piece.begin(), piece.end());
    }
    if (starts_context && llama_vocab_get_add_eos(vocab)) {
        tokens.push_back(llama_vocab_eos(vocab));
    }
    return tokens;
}

std::string ChatExchange::new_text(const common_chat_msg& message) {
    std::string out;
    const std::string reasoning = without_reply_tags(message.reasoning_content);
    if (reasoning.size() > reasoning_sent_) {
        if (!thinking_open_) {
            out += "<think>";
            thinking_open_ = true;
        }
        out += reasoning.substr(reasoning_sent_);
        reasoning_sent_ = reasoning.size();
    }
    if (message.content.size() > content_sent_) {
        if (thinking_open_) {
            out += "</think>";
            thinking_open_ = false;
        }
        out += message.content.substr(content_sent_);
        content_sent_ = message.content.size();
    }
    return out;
}

std::string ChatExchange::feed(const std::string& piece, llama_token token) {
    pending_.append(piece, token);
    if (rac::tokens::incomplete_utf8_tail(pending_.text) > 0) {
        return {};
    }
    const common_chat_input chunk = std::exchange(pending_, {});
    try {
        return new_text(session_.feed(chunk));
    } catch (const std::exception& e) {
        // The session keeps the raw text, so a later token can still complete the message.
        RAC_LOG_DEBUG(kLogCategory, "partial reply did not parse: %s", e.what());
        return {};
    }
}

std::string ChatExchange::finish() {
    std::string out;
    try {
        out = new_text(session_.finish(std::exchange(pending_, {})));
    } catch (const std::exception& e) {
        // Normal when max_tokens cut the reply; everything that parsed was already returned.
        RAC_LOG_DEBUG(kLogCategory, "reply ended early: %s", e.what());
    }
    if (thinking_open_) {
        out += "</think>";
        thinking_open_ = false;
    }
    return out;
}

ChatFormat::ChatFormat(common_chat_templates_ptr templates, const llama_vocab* vocab,
                       bool known_to_llama, bool has_thinking_switch)
    : templates_(std::move(templates)),
      vocab_(vocab),
      known_to_llama_(known_to_llama),
      has_thinking_switch_(has_thinking_switch) {}

std::unique_ptr<ChatFormat> ChatFormat::create(const llama_model* model, const char* source) {
    const bool known = known_to_llama_chat_apply_template(source);
    const bool thinking_switch = has_thinking_switch(source);
    if (known && !thinking_switch) {
        return nullptr;
    }
    try {
        return std::unique_ptr<ChatFormat>(
            new ChatFormat(common_chat_templates_init(model, model ? "" : source),
                           model ? llama_model_get_vocab(model) : nullptr, known, thinking_switch));
    } catch (const std::exception& e) {
        RAC_LOG_WARNING(kLogCategory, "chat template did not load: %s", e.what());
        return nullptr;
    }
}

std::unique_ptr<ChatFormat> ChatFormat::for_model(const llama_model* model) {
    const char* source = llama_model_chat_template(model, nullptr);
    return source ? create(model, source) : nullptr;
}

std::unique_ptr<ChatFormat> ChatFormat::for_template(const std::string& source) {
    return source.empty() ? nullptr : create(nullptr, source.c_str());
}

std::unique_ptr<ChatExchange> ChatFormat::start(const std::vector<ChatMessage>& messages,
                                                Thinking thinking) const {
    if (known_to_llama_ && thinking == Thinking::kModelDefault) {
        return nullptr;
    }
    common_chat_templates_inputs inputs;
    inputs.messages.reserve(messages.size() + 1);
    for (const auto& message : messages) {
        inputs.messages.push_back(to_common(message));
    }
    inputs.reasoning_format = COMMON_REASONING_FORMAT_AUTO;
    if (has_thinking_switch_) {
        inputs.enable_thinking = thinking != Thinking::kOff;
        if (thinking == Thinking::kModelDefault) {
            // llama.cpp would ask every template to think. Null leaves the template's own
            // default in place, which is off for Gemma 4.
            inputs.chat_template_kwargs["enable_thinking"] = "null";
        }
    } else if (thinking == Thinking::kOff) {
        // Continue after a blank reasoning block. The space matters: llama.cpp ignores an
        // empty message here.
        common_chat_msg blank;
        blank.role = "assistant";
        blank.reasoning_content = " ";
        inputs.messages.push_back(std::move(blank));
        inputs.continue_final_message = COMMON_CHAT_CONTINUATION_CONTENT;
        inputs.enable_thinking = false;
    }
    try {
        return std::make_unique<ChatExchange>(templates_.get(), vocab_, inputs);
    } catch (const std::exception& e) {
        RAC_LOG_WARNING(kLogCategory, "chat template rejected the messages: %s", e.what());
        return nullptr;
    }
}

}  // namespace llamacpp_internal
}  // namespace runanywhere

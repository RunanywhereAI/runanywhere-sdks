/**
 * @file tool_call_text_internal.h
 * @brief Finds the part of a model's reply in which a tool call counts.
 */

#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include "features/llm/llm_thinking_stream_internal.h"

namespace rac::llm::tool_calling {

namespace detail {

enum class ReplyMark { kNone, kReasoningOpens, kReasoningCloses, kToolCall };

struct ReplySpan {
    ReplyMark mark = ReplyMark::kNone;
    size_t begin = std::string::npos;
    size_t end = std::string::npos;
};

/** End of the tool call that opens at `begin`, or npos when the tag is only mentioned in
 *  prose, which shows as a second opening tag before any closing one. A call that was cut
 *  off, or whose closing tag was the stop sequence, runs to the end of the reply. */
inline size_t tool_call_end(const std::string& reply, size_t begin, const std::string& open,
                            const std::string& close) {
    const size_t closing = reply.find(close, begin);
    if (reply.find(open, begin + open.size()) < closing) {
        return std::string::npos;
    }
    return closing == std::string::npos ? reply.size() : closing + close.size();
}

/** The first thinking tag or complete tool call at or after `from`. */
inline ReplySpan next_span(const std::string& reply, size_t from,
                           const std::vector<ThinkingTagPair>& thinking_tags) {
    ReplySpan next;
    const auto consider = [&next](ReplyMark mark, size_t begin, size_t end) {
        if (begin < next.begin) {
            next = {mark, begin, end};
        }
    };
    for (const auto& tags : thinking_tags) {
        const size_t open = reply.find(tags.open, from);
        const size_t close = reply.find(tags.close, from);
        consider(ReplyMark::kReasoningOpens, open, open + tags.open.size());
        consider(ReplyMark::kReasoningCloses, close, close + tags.close.size());
    }
    static const std::vector<ThinkingTagPair> kToolCallTags = {
        {"<tool_call>", "</tool_call>"}, {"<|tool_call_start|>", "<|tool_call_end|>"}};
    for (const auto& tags : kToolCallTags) {
        for (size_t begin = reply.find(tags.open, from); begin < next.begin;
             begin = reply.find(tags.open, begin + tags.open.size())) {
            const size_t end = tool_call_end(reply, begin, tags.open, tags.close);
            if (end != std::string::npos) {
                consider(ReplyMark::kToolCall, begin, end);
            }
        }
    }
    return next;
}

}  // namespace detail

/**
 * The reply without its reasoning. A reasoning model can draft calls while it thinks
 * (Muse Glimmer repeats the whole `<tool_call>` format), and a draft must never run.
 * Tool calls are copied as they are, so a thinking tag inside an argument is kept.
 *
 * @param starts_in_reasoning The prompt already opened the reasoning. When that is not
 *        known, a closing tag that comes before any opening one shows the same thing.
 */
inline std::string tool_call_text(const std::string& reply,
                                  const std::vector<ThinkingTagPair>& thinking_tags,
                                  bool starts_in_reasoning) {
    std::string answer;
    bool in_reasoning = starts_in_reasoning;
    bool saw_thinking_tag = starts_in_reasoning;
    size_t at = 0;
    for (;;) {
        const detail::ReplySpan next = detail::next_span(reply, at, thinking_tags);
        const size_t text_end = std::min(next.begin, reply.size());
        if (!in_reasoning) {
            answer.append(reply, at, text_end - at);
        }
        switch (next.mark) {
            case detail::ReplyMark::kNone:
                return answer;
            case detail::ReplyMark::kToolCall:
                if (!in_reasoning) {
                    answer.append(reply, next.begin, next.end - next.begin);
                }
                break;
            case detail::ReplyMark::kReasoningOpens:
                in_reasoning = true;
                saw_thinking_tag = true;
                break;
            case detail::ReplyMark::kReasoningCloses:
                if (!saw_thinking_tag) {
                    answer.clear();
                }
                in_reasoning = false;
                saw_thinking_tag = true;
                break;
        }
        at = next.end;
    }
}

}  // namespace rac::llm::tool_calling

#ifndef RAC_FEATURES_LLM_TOOL_CALLING_KEY_REPAIR_INTERNAL_H
#define RAC_FEATURES_LLM_TOOL_CALLING_KEY_REPAIR_INTERNAL_H

#include <cctype>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <vector>

#include "features/llm/tool_calling_internal.h"
#include "features/llm/utf8_internal.h"

namespace rac::llm::tool_calling {

/**
 * Keys naming the tool, and keys holding its arguments, both matched
 * case-insensitively and tried in this order (`TOOL_NAME_KEYS` and
 * `ARGUMENT_KEYS` in tool_calling.cpp).
 */
inline constexpr const char* kToolNameKeys[] = {"tool",   "name",   "function", "func",
                                                "method", "action", "command",  nullptr};
inline constexpr const char* kArgumentKeys[] = {"arguments",  "args",  "params",
                                                "parameters", "input", nullptr};

inline bool is_argument_key(const std::string& key) {
    for (const char* const* alias = kArgumentKeys; *alias != nullptr; ++alias) {
        if (key == *alias) {
            return true;
        }
    }
    return false;
}

inline bool has_repaired_key_collision(const std::string& text, size_t* first_object_end = nullptr,
                                       bool check_encoded_arguments = true);
inline bool encoded_object_has_repaired_key_collision(const std::string& text);

// Decode a quoted string as the parser's extract_json_string
// does: an unknown escape stands for the character itself.
inline std::string decode_lenient_string(const std::string& quoted) {
    std::string value;
    for (size_t i = 1; i + 1 < quoted.size(); ++i) {
        char ch = quoted[i];
        if (ch == '\\') {
            ch = quoted[++i];
            ch = ch == 'n' ? '\n' : ch == 'r' ? '\r' : ch == 't' ? '\t' : ch;
        }
        value += ch;
    }
    return value;
}

// True when the value after the ':' at @p colon is an encoded object holding a collision.
inline bool string_value_has_repaired_key_collision(const std::string& text, size_t colon) {
    const size_t start = text.find_first_not_of(" \t\r\n", colon + 1);
    if (start == std::string::npos || text[start] != '"') {
        return false;
    }
    size_t end = start + 1;
    while (end < text.size() && text[end] != '"') {
        end += text[end] == '\\' ? 2 : 1;
    }
    if (end >= text.size()) {
        return false;
    }
    const std::string quoted = text.substr(start, end - start + 1);
    const std::string lenient = decode_lenient_string(quoted);
    if (encoded_object_has_repaired_key_collision(lenient)) {
        return true;
    }
    // A call that is valid JSON is written out again before the parser reads it.
    const auto value = nlohmann::json::parse(quoted, nullptr, false);
    if (!value.is_string()) {
        return false;
    }
    const std::string rewritten = decode_lenient_string(value.dump());
    return rewritten != lenient && encoded_object_has_repaired_key_collision(rewritten);
}

/**
 * True when one object in @p text has two keys that UTF-8 repair made equal.
 * @p text must come from sanitize_utf8() with a repair counter. Valid duplicate
 * keys keep their last-wins behavior.
 *
 * This looks only at the objects written in @p text. Which string is decoded
 * into further objects (string-encoded arguments) is the parser's decision, so
 * the parser calls this again on each string it decodes. The exception is the
 * values of argument keys, which are decoded one level so that a repeated key
 * can be checked.
 *
 * @param first_object_end When set, stop after the first object closes and
 *        report the offset past it (npos if it never closes).
 * @param check_encoded_arguments False inside a decoded string: the parser
 *        decodes one level only.
 */
inline bool has_repaired_key_collision(const std::string& text, size_t* first_object_end,
                                       bool check_encoded_arguments) {
    struct Key {
        bool repaired = false;
        // An argument alias whose string value holds a collision.
        bool collides_inside = false;
    };
    // One map per open object, by key without repair tags.
    // Only braces open and close an object, as in the parser, so a stray or
    // missing ']' cannot move a key out of the object the parser puts it in. A
    // backslash outside a string hides the next character from the parser too.
    std::vector<std::unordered_map<std::string, Key>> objects;
    if (first_object_end != nullptr) {
        *first_object_end = std::string::npos;
    }

    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '{') {
            objects.emplace_back();
        } else if (text[i] == '}') {
            if (objects.empty()) {
                continue;
            }
            objects.pop_back();
            if (first_object_end != nullptr && objects.empty()) {
                *first_object_end = i + 1;
                break;
            }
        } else if (text[i] == '\\') {
            ++i;
        } else if (text[i] == '"') {
            const size_t start = i++;
            for (; i < text.size(); ++i) {
                if (text[i] == '\\') {
                    ++i;
                } else if (text[i] == '"') {
                    break;
                }
            }
            if (i >= text.size()) {
                break;
            }
            size_t next = i + 1;
            while (next < text.size() && std::isspace(static_cast<unsigned char>(text[next]))) {
                ++next;
            }
            if (objects.empty() || next >= text.size() || text[next] != ':') {
                continue;
            }
            const std::string quoted = text.substr(start, i - start + 1);
            const auto key = nlohmann::json::parse(quoted, nullptr, false);
            const std::string tagged =
                key.is_string() ? key.get<std::string>() : decode_lenient_string(quoted);
            const std::string repaired = rac::llm::strip_utf8_repair_tags(tagged);
            const bool changed = repaired != tagged;
            // Last-wins drops an earlier "arguments" before the parser can see
            // it, so a repeated one is checked here, fail-closed.
            // The parser matches aliases in any case, so the spellings are one key.
            std::string lowered = repaired;
            for (char& ch : lowered) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            const bool argument = is_argument_key(lowered);
            const Key found{changed, argument && check_encoded_arguments &&
                                         string_value_has_repaired_key_collision(text, next)};
            const auto [entry, inserted] =
                objects.back().emplace(argument ? lowered : repaired, found);
            if (!inserted && (entry->second.repaired || changed || entry->second.collides_inside ||
                              found.collides_inside)) {
                return true;
            }
        }
    }
    return false;
}

/**
 * True when @p text is a string-encoded arguments object (it starts with '{'
 * after a byte-order mark and whitespace, as nlohmann reads it) holding a
 * collision.
 */
inline bool encoded_object_has_repaired_key_collision(const std::string& text) {
    size_t first = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first]))) {
        ++first;
    }
    return first < text.size() && text[first] == '{' &&
           has_repaired_key_collision(text, nullptr, false);
}

/**
 * True when the parser would reject @p call, one call's JSON as the model wrote
 * it, for keys that only UTF-8 repair made equal.
 */
inline bool call_has_repaired_key_collision(const std::string& call) {
    if (rac::llm::sanitize_utf8(call) == call) {
        return false;  // Nothing to repair, so repair cannot make two keys equal.
    }
    char* normalized = nullptr;
    const rac_result_t rc = rac_tool_call_normalize_json(call.c_str(), &normalized);
    rac_free(normalized);
    // Any failure means the call was not checked, so fail closed.
    return rc != RAC_SUCCESS;
}

/**
 * The same check across every `<tool_call>` envelope in a default-format
 * response, run before output is sanitized for the protobuf boundary. Under
 * `parallel_tool_calls` later envelopes are dispatched too.
 */
inline bool default_call_has_repaired_key_collision(const std::string& text) {
    constexpr const char* start_tag = "<tool_call>";
    constexpr const char* end_tag = "</tool_call>";
    const size_t start_tag_len = std::char_traits<char>::length(start_tag);
    const size_t end_tag_len = std::char_traits<char>::length(end_tag);
    size_t cursor = 0;
    for (;;) {
        const size_t start = text.find(start_tag, cursor);
        if (start == std::string::npos) {
            return false;
        }
        const size_t body = start + start_tag_len;
        const size_t end = text.find(end_tag, body);
        std::string call =
            text.substr(body, end == std::string::npos ? std::string::npos : end - body);
        if (end == std::string::npos) {
            // The parser ends an unterminated call at its closing brace.
            size_t object_end = std::string::npos;
            has_repaired_key_collision(call, &object_end);
            if (object_end != std::string::npos) {
                call.resize(object_end);
            }
        }
        if (call_has_repaired_key_collision(call)) {
            return true;
        }
        if (end == std::string::npos) {
            return false;  // Unterminated final envelope; nothing follows it.
        }
        cursor = end + end_tag_len;
    }
}

}  // namespace rac::llm::tool_calling

#endif  // RAC_FEATURES_LLM_TOOL_CALLING_KEY_REPAIR_INTERNAL_H

#ifndef RAC_FEATURES_LLM_TOOL_CALLING_KEY_REPAIR_INTERNAL_H
#define RAC_FEATURES_LLM_TOOL_CALLING_KEY_REPAIR_INTERNAL_H

#include <cctype>
#include <climits>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <vector>

#include "features/llm/utf8_internal.h"

namespace rac::llm::tool_calling {

/**
 * Keys naming the tool, and keys holding its arguments, both matched
 * case-insensitively and tried in this order. The parser (`TOOL_NAME_KEYS` and
 * `ARGUMENT_KEYS` in tool_calling.cpp) and the collision scan below read these
 * same tables, so the two cannot drift apart.
 */
inline constexpr const char* kToolNameKeys[] = {"tool",   "name",   "function", "func",
                                                "method", "action", "command",  nullptr};
inline constexpr const char* kArgumentKeys[] = {"arguments",  "args",  "params",
                                                "parameters", "input", nullptr};

namespace key_repair_detail {

/** Lowercases one ASCII byte. JSON keywords are ASCII, so no locale is needed. */
inline char ascii_lower(char ch) {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

/** Lowercased copy for case-insensitive keyword comparison. */
inline std::string ascii_lower(const std::string& value) {
    std::string lowered = value;
    for (char& ch : lowered) {
        ch = ascii_lower(ch);
    }
    return lowered;
}

/**
 * Rank of @p key in a null-terminated alias table, matched case-insensitively as
 * the parser does, or -1 when it is not an alias. The parser tries aliases in
 * table order, so the lowest rank present wins.
 */
inline int alias_rank(const char* const* table, const std::string& key) {
    const std::string lowered = ascii_lower(key);
    for (int i = 0; table[i] != nullptr; ++i) {
        if (lowered == table[i]) {
            return i;
        }
    }
    return -1;
}

/** Identifier bytes the normalizer quotes as an unquoted key (`is_key_char`). */
inline bool is_unquoted_key_char(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
           ch == '_';
}

/**
 * Mirror of the unquoted-key repair in rac_tool_call_normalize_json: after `{`
 * or `,`, skip spaces, tabs and newlines, then an identifier, then spaces and
 * tabs, then `:`. The parser then reads that key exactly like a quoted one.
 *
 * @param pos First byte after the `{` or `,`.
 * @return Index of the `:`, or npos when no unquoted key starts at @p pos.
 */
inline size_t unquoted_key_colon(const std::string& text, size_t pos, std::string* key) {
    size_t j = pos;
    while (j < text.size() && (text[j] == ' ' || text[j] == '\t' || text[j] == '\n')) {
        ++j;
    }
    const size_t key_start = j;
    while (j < text.size() && is_unquoted_key_char(text[j])) {
        ++j;
    }
    if (j == key_start || j >= text.size()) {
        return std::string::npos;
    }
    const size_t key_end = j;
    while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) {
        ++j;
    }
    if (j >= text.size() || text[j] != ':') {
        return std::string::npos;
    }
    *key = text.substr(key_start, key_end - key_start);
    return j;
}

/**
 * Mirror of the parser's find_matching_brace: @p start_pos must hold '{', braces
 * inside strings are ignored, and @p out_end receives the matching '}'. The
 * parser falls back to this when a <tool_call> has no closing tag.
 */
inline bool find_matching_brace_at(const std::string& text, size_t start_pos, size_t* out_end) {
    if (start_pos >= text.size() || text[start_pos] != '{') {
        return false;
    }
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (size_t i = start_pos; i < text.size(); ++i) {
        const char ch = text[i];
        if (escaped) {
            escaped = false;
            continue;
        }
        if (ch == '\\') {
            escaped = true;
            continue;
        }
        if (ch == '"') {
            in_string = !in_string;
            continue;
        }
        if (!in_string) {
            if (ch == '{') {
                ++depth;
            } else if (ch == '}') {
                --depth;
                if (depth == 0) {
                    *out_end = i;
                    return true;
                }
            }
        }
    }
    return false;
}

/** Appends one code point as UTF-8. */
inline void append_utf8(unsigned int codepoint, std::string* out) {
    if (codepoint < 0x80) {
        out->push_back(static_cast<char>(codepoint));
    } else if (codepoint < 0x800) {
        out->push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
        out->push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else if (codepoint < 0x10000) {
        out->push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
        out->push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else {
        out->push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
        out->push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
}

/** Reads four hex digits at @p pos of @p token. False when they are not hex. */
inline bool read_hex4(const std::string& token, size_t pos, unsigned int* out) {
    if (pos + 3 >= token.size()) {
        return false;
    }
    unsigned int value = 0;
    for (size_t i = 0; i < 4; ++i) {
        const char ch = token[pos + i];
        unsigned int digit = 0;
        if (ch >= '0' && ch <= '9') {
            digit = static_cast<unsigned int>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            digit = static_cast<unsigned int>(ch - 'a') + 10;
        } else if (ch >= 'A' && ch <= 'F') {
            digit = static_cast<unsigned int>(ch - 'A') + 10;
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }
    *out = value;
    return true;
}

/**
 * Decode one quoted JSON string token into the bytes the parser's JSON layer
 * sees. `\uXXXX` escapes are decoded (including surrogate pairs) because the
 * default-format envelope is re-serialized by nlohmann before extraction:
 * `\u007B` reaches the parser as `{`, so it has to reach the scan as `{` too or
 * the encoded object stays invisible. Malformed raw bytes are carried through
 * untouched, which is what keeps their repair provenance observable.
 *
 * @param token Quoted token, quotes included.
 */
inline std::string decode_json_string_token(const std::string& token) {
    std::string decoded;
    if (token.size() < 2) {
        return decoded;
    }
    const size_t last = token.size() - 2;  // last content byte
    decoded.reserve(last);
    for (size_t i = 1; i <= last; ++i) {
        const char ch = token[i];
        if (ch != '\\' || i + 1 > last) {
            decoded += ch;
            continue;
        }
        const char escaped = token[++i];
        switch (escaped) {
            case 'n':
                decoded += '\n';
                break;
            case 'r':
                decoded += '\r';
                break;
            case 't':
                decoded += '\t';
                break;
            case 'b':
                decoded += '\b';
                break;
            case 'f':
                decoded += '\f';
                break;
            case 'u': {
                unsigned int codepoint = 0;
                if (!read_hex4(token, i + 1, &codepoint)) {
                    decoded += escaped;  // Not a \u escape; keep the byte.
                    break;
                }
                i += 4;
                if (codepoint >= 0xD800 && codepoint <= 0xDBFF && i + 6 <= last &&
                    token[i + 1] == '\\' && token[i + 2] == 'u') {
                    unsigned int low = 0;
                    if (read_hex4(token, i + 3, &low) && low >= 0xDC00 && low <= 0xDFFF) {
                        codepoint = 0x10000 + ((codepoint - 0xD800) << 10) + (low - 0xDC00);
                        i += 6;
                    }
                }
                if (codepoint >= 0xD800 && codepoint <= 0xDFFF) {
                    // A lone surrogate is not representable; nlohmann replaces it
                    // with U+FFFD, so the scan has to see the same key.
                    codepoint = 0xFFFD;
                }
                append_utf8(codepoint, &decoded);
                break;
            }
            default:
                decoded += escaped;
                break;
        }
    }
    return decoded;
}

/**
 * The scan behind has_repaired_key_collision.
 *
 * @param root_is_data True for a decoded arguments object: its own keys are
 *        checked, but nothing inside it is a call the parser would unwrap.
 * @param strict_json False when the repaired text is not strict JSON. The
 *        parser's own extractor then reads it, with looser rules for escapes,
 *        brackets and missing values, so neither precedence nor the names found
 *        here are trusted: a collision under any argument alias rejects.
 */
inline bool scan_repaired_key_collision(const std::string& text, bool first_object_only,
                                        bool root_is_data, bool strict_json) {
    // Parser traversal levels, mirroring extract_tool_name_and_args. Only an
    // envelope or a tool_calls element that names its tool directly has its
    // string-encoded arguments decoded.
    enum class Nesting { kRoot, kEnvelope, kArrayElement, kData };
    constexpr int kAbsent = INT_MAX;
    struct Container {
        bool is_array = false;

        // Arrays: the root call's `tool_calls` array. The parser unwraps a lone
        // call, and several under parallel_tool_calls, so every element counts.
        bool elements_are_wrappers = false;
        // Arrays: a root array's elements. extract_json_value counts only
        // braces, so the parser reads top-level keys inside them just as it
        // does in the root object; nested arrays keep that level.
        bool elements_are_root_calls = false;
        bool element_names_call = false;
        bool element_collides = false;
        bool element_direct_names_call = false;
        bool element_direct_collides = false;
        bool element_has_envelope = false;
        bool element_envelope_collides = false;
        bool element_calls_collides = false;

        // Objects: the parser level this object is reached at, and the tool
        // alias it was reached through when it is an envelope.
        Nesting nesting = Nesting::kData;
        int envelope_alias = kAbsent;
        // Decoded key -> was the raw token changed by repair.
        std::unordered_map<std::string, bool> keys;
        // A tool alias holds a non-empty string: the object names its call
        // directly, which takes precedence over any envelope or tool_calls.
        bool names_call = false;
        // The lowest-ranked argument alias present (the one the parser reads),
        // and whether it is a string starting with '{' (after whitespace) whose
        // keys collide, whether or not it parses strictly.
        int args_alias = kAbsent;
        bool args_collide = false;
        // The lowest-ranked envelope that names a call, and its verdict.
        int envelope_match = kAbsent;
        bool envelope_collides = false;
        // A tool_calls element names a call, and whether one that does collides.
        bool calls_match = false;
        bool calls_collide = false;

        // A tool alias or `tool_calls` occurs more than once (case-insensitively,
        // as the parser matches them). Which occurrence the parser reads then
        // depends on the path: valid JSON goes through nlohmann, which keeps the
        // last (or, for case variants, the first in sorted order after dump),
        // while text with repaired unquoted keys goes straight to
        // extract_json_value, which takes the first. Such an object is settled
        // fail-closed: any call path in it that collides rejects the turn. An
        // ambiguous envelope may turn out to name no call, which leaves its
        // siblings to be read, so its parent is ambiguous too.
        unsigned tool_aliases_seen = 0;
        bool tool_calls_seen = false;
        bool ambiguous = false;
        bool any_envelope_collides = false;
    };
    std::vector<Container> containers;
    std::string last_key;  // last key parsed in the innermost object

    // Settle the innermost container once its whole body is known; the parser
    // decides precedence per object, and a direct name may follow an envelope.
    // Returns true when a call the parser would execute has colliding keys.
    auto close_innermost = [&]() -> bool {
        Container frame = std::move(containers.back());
        containers.pop_back();
        last_key.clear();
        Container* parent = containers.empty() ? nullptr : &containers.back();
        if (frame.is_array) {
            if (parent != nullptr && frame.elements_are_wrappers) {
                parent->calls_match = parent->calls_match || frame.element_names_call;
                parent->calls_collide = parent->calls_collide || frame.element_collides;
            }
            if (frame.elements_are_root_calls) {
                if (parent != nullptr) {
                    parent->element_direct_names_call =
                        parent->element_direct_names_call || frame.element_direct_names_call;
                    parent->element_direct_collides =
                        parent->element_direct_collides || frame.element_direct_collides;
                    parent->element_has_envelope =
                        parent->element_has_envelope || frame.element_has_envelope;
                    parent->element_envelope_collides =
                        parent->element_envelope_collides || frame.element_envelope_collides;
                    parent->element_calls_collides =
                        parent->element_calls_collides || frame.element_calls_collides;
                } else {
                    if (frame.element_direct_collides) {
                        return true;
                    }
                    if (frame.element_direct_names_call) {
                        return false;
                    }
                    if (frame.element_has_envelope) {
                        return frame.element_envelope_collides;
                    }
                    return frame.element_calls_collides;
                }
            }
            return false;
        }
        bool names_call = false;
        bool collides = false;
        if (frame.names_call) {
            // Top-level string arguments are wrapped as {"input": ...}, not decoded.
            names_call = true;
            collides = frame.nesting != Nesting::kRoot && frame.args_collide;
        } else if (frame.nesting != Nesting::kEnvelope && frame.envelope_match != kAbsent) {
            names_call = true;
            collides = frame.envelope_collides;
        } else if (frame.nesting == Nesting::kRoot && frame.calls_match) {
            names_call = true;
            collides = frame.calls_collide;
        }
        if (frame.ambiguous) {
            const bool direct_collides =
                frame.names_call && frame.nesting != Nesting::kRoot && frame.args_collide;
            collides = collides || direct_collides || frame.any_envelope_collides ||
                       (frame.nesting == Nesting::kRoot && frame.calls_collide);
        }
        switch (frame.nesting) {
            case Nesting::kRoot:
                if (parent != nullptr && parent->is_array && parent->elements_are_root_calls) {
                    if (frame.names_call) {
                        parent->element_direct_names_call = true;
                        parent->element_direct_collides =
                            parent->element_direct_collides || collides;
                    } else if (frame.envelope_match != kAbsent) {
                        parent->element_has_envelope = true;
                        parent->element_envelope_collides =
                            parent->element_envelope_collides || collides;
                    } else if (frame.calls_match) {
                        parent->element_calls_collides =
                            parent->element_calls_collides || collides;
                    }
                    return false;
                }
                return collides;
            case Nesting::kEnvelope:
                if (parent != nullptr) {
                    parent->ambiguous = parent->ambiguous || frame.ambiguous;
                }
                if (parent != nullptr && names_call) {
                    parent->any_envelope_collides = parent->any_envelope_collides || collides;
                    if (frame.envelope_alias < parent->envelope_match) {
                        parent->envelope_match = frame.envelope_alias;
                        parent->envelope_collides = collides;
                    }
                }
                return false;
            case Nesting::kArrayElement:
                if (parent != nullptr && names_call) {
                    parent->element_names_call = true;
                    parent->element_collides = parent->element_collides || collides;
                }
                return false;
            case Nesting::kData:
                return false;
        }
        return false;
    };

    // Record a key of the innermost object. Returns true on a repaired collision.
    auto add_key = [&](const std::string& key, bool changed) -> bool {
        Container& frame = containers.back();
        const auto [entry, inserted] = frame.keys.emplace(key, changed);
        if (!inserted && (entry->second || changed)) {
            return true;
        }
        last_key = key;
        const int tool_rank = alias_rank(kToolNameKeys, key);
        if (tool_rank >= 0) {
            const unsigned bit = 1u << tool_rank;
            frame.ambiguous = frame.ambiguous || (frame.tool_aliases_seen & bit) != 0;
            frame.tool_aliases_seen |= bit;
        } else if (ascii_lower(key) == "tool_calls") {
            frame.ambiguous = frame.ambiguous || frame.tool_calls_seen;
            frame.tool_calls_seen = true;
        }
        // Only a lower-ranked alias resets the verdict; a repeat of the selected
        // alias is scanned again and can only set it, so a collision in any
        // occurrence stays (fail-closed for the same first-or-last reason).
        const int rank = alias_rank(kArgumentKeys, key);
        if (rank >= 0 && rank < frame.args_alias) {
            frame.args_alias = rank;
            frame.args_collide = false;
        }
        return false;
    };

    // After `{` or `,` in an object, take an unquoted key the normalizer would
    // quote. Returns true on a repaired collision; advances @p i to its `:`.
    auto take_unquoted_key = [&](size_t* i) -> bool {
        std::string key;
        const size_t colon = unquoted_key_colon(text, *i + 1, &key);
        if (colon == std::string::npos) {
            return false;
        }
        *i = colon;
        return add_key(key, false);
    };

    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '{') {
            Container frame;
            if (containers.empty()) {
                frame.nesting = root_is_data ? Nesting::kData : Nesting::kRoot;
            } else {
                Container& parent = containers.back();
                if (parent.is_array) {
                    if (parent.elements_are_wrappers) {
                        frame.nesting = Nesting::kArrayElement;
                    } else if (parent.elements_are_root_calls) {
                        frame.nesting = Nesting::kRoot;
                    } else {
                        frame.nesting = Nesting::kData;
                    }
                } else {
                    const int alias = alias_rank(kToolNameKeys, last_key);
                    if ((parent.nesting == Nesting::kRoot ||
                         parent.nesting == Nesting::kArrayElement) &&
                        alias >= 0) {
                        frame.nesting = Nesting::kEnvelope;
                        frame.envelope_alias = alias;
                    }
                }
            }
            containers.push_back(std::move(frame));
            last_key.clear();
            if (take_unquoted_key(&i)) {
                return true;
            }
        } else if (text[i] == '}') {
            if (!containers.empty() && !containers.back().is_array) {
                if (close_innermost()) {
                    return true;
                }
                if (first_object_only && containers.empty()) {
                    break;
                }
            }
        } else if (text[i] == '[') {
            Container frame;
            frame.is_array = true;
            // Only the root call's own `tool_calls` array is unwrapped; one
            // nested inside object-valued arguments is data.
            frame.elements_are_wrappers =
                !containers.empty() && !containers.back().is_array &&
                containers.back().nesting == Nesting::kRoot &&
                ascii_lower(last_key) == "tool_calls";
            if (containers.empty()) {
                frame.elements_are_root_calls = !root_is_data;
            } else if (containers.back().is_array) {
                frame.elements_are_root_calls = containers.back().elements_are_root_calls;
            }
            containers.push_back(std::move(frame));
            last_key.clear();
        } else if (text[i] == ']') {
            if (!containers.empty() && containers.back().is_array) {
                if (close_innermost()) {
                    return true;
                }
            }
            last_key.clear();
        } else if (text[i] == ',') {
            if (!containers.empty() && !containers.back().is_array && take_unquoted_key(&i)) {
                return true;
            }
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
            if (containers.empty() || containers.back().is_array) {
                continue;
            }
            const std::string raw = text.substr(start, i - start + 1);
            if (next < text.size() && text[next] == ':') {
                const std::string repaired = rac::llm::sanitize_utf8(raw);
                const auto key = nlohmann::json::parse(repaired, nullptr, false);
                if (!key.is_string()) {
                    last_key.clear();
                    continue;
                }
                if (add_key(key.get<std::string>(), raw != repaired)) {
                    return true;
                }
                continue;
            }
            // A string in value position.
            Container& frame = containers.back();
            if (alias_rank(kToolNameKeys, last_key) >= 0 && raw.size() > 2) {
                frame.names_call = true;
            }
            // Only the argument alias the parser reads (any alias when the text is
            // not strict JSON), inside an object whose string arguments it decodes,
            // carries keys of its own. Scan whenever the decoded text starts with
            // '{' (after a byte-order mark and whitespace), strict or not:
            // extract_json_string tolerates escapes such as \b or \f that nlohmann
            // rejects, so skipping on parse failure can miss a collision the parser
            // later executes (fail closed).
            const int rank = alias_rank(kArgumentKeys, last_key);
            if ((frame.nesting == Nesting::kEnvelope || frame.nesting == Nesting::kArrayElement) &&
                rank >= 0 && (rank == frame.args_alias || !strict_json)) {
                const std::string decoded = decode_json_string_token(raw);
                // nlohmann skips one leading byte-order mark, then whitespace.
                size_t first = decoded.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
                while (first < decoded.size() &&
                       std::isspace(static_cast<unsigned char>(decoded[first]))) {
                    ++first;
                }
                if (first < decoded.size() && decoded[first] == '{' &&
                    scan_repaired_key_collision(decoded, false, true, true)) {
                    if (!strict_json) {
                        return true;
                    }
                    frame.args_collide = true;
                }
            }
            last_key.clear();
        }
    }
    // A truncated call is settled as if it closed here, so an unterminated
    // envelope cannot hide a collision.
    while (!containers.empty()) {
        if (close_innermost()) {
            return true;
        }
    }
    return false;
}

}  // namespace key_repair_detail

/**
 * Inspect raw string tokens before repair erases their provenance. Only strings
 * followed by ':' are keys (plus the unquoted `key:` the normalizer quotes);
 * braces inside strings never change object scope. Valid duplicate keys keep
 * their existing last-wins behavior, except that a repeated tool alias,
 * `tool_calls` or argument alias is settled fail-closed: the parser reads the
 * last occurrence of valid JSON but the first after unquoted-key repair, so a
 * collision in any occurrence it could read rejects the turn.
 *
 * A string value is scanned recursively only where the parser itself decodes
 * one, following extract_tool_name_and_args: the argument alias it reads (the
 * lowest-ranked one present) in an envelope or `tool_calls` element that
 * names its tool directly, when the decoded text starts with '{' (after a
 * byte-order mark and whitespace), whether or not it parses strictly. A direct
 * name takes precedence over an envelope, an envelope over `tool_calls`, so each
 * object is settled when it closes. That holds only for strict JSON; in any
 * other text a collision under any argument alias of an envelope or element
 * rejects the turn. The decoded arguments are data: their own keys are checked,
 * but nothing inside them is unwrapped. Object-valued arguments pass through
 * unchanged, so JSON text nested inside ordinary tool data is data, not keys,
 * and must not be rejected.
 */
inline bool has_repaired_key_collision(const std::string& text, bool first_object_only = false) {
    const std::string repaired = rac::llm::sanitize_utf8(text);
    if (repaired == text) {
        return false;  // Nothing was repaired, so repair cannot make two keys equal.
    }
    return key_repair_detail::scan_repaired_key_collision(text, first_object_only, false,
                                                          nlohmann::json::accept(repaired));
}

/**
 * Generation must check before sanitizing output for the protobuf boundary.
 * Every default envelope the parser would extract is scanned, not just the
 * first: with `parallel_tool_calls` later envelopes are dispatched too, and
 * their colliding keys must not be repaired out of sight before parsing.
 *
 * Each pass mirrors parse_default_format: the body runs to the closing tag, or
 * to the brace-matched `}` when the closing tag is missing, and the text
 * around the call is concatenated and trimmed to become the next pass's input.
 * A later call can therefore appear without its own closing tag, or under a
 * `<tool_call>` tag that only exists once an earlier call's text is removed.
 */
inline bool default_call_has_repaired_key_collision(const std::string& text) {
    if (rac::llm::sanitize_utf8(text) == text) {
        return false;
    }
    constexpr const char* start_tag = "<tool_call>";
    constexpr const char* end_tag = "</tool_call>";
    const size_t start_tag_len = std::char_traits<char>::length(start_tag);
    const size_t end_tag_len = std::char_traits<char>::length(end_tag);
    std::string remaining = text;
    for (;;) {
        const size_t start = remaining.find(start_tag);
        if (start == std::string::npos) {
            return false;
        }
        const size_t body = start + start_tag_len;
        const size_t end = remaining.find(end_tag, body);
        size_t call_end = 0;
        std::string call_body;
        if (end != std::string::npos) {
            call_body = remaining.substr(body, end - body);
            call_end = end + end_tag_len;
        } else {
            size_t brace_end = 0;
            if (!key_repair_detail::find_matching_brace_at(remaining, body, &brace_end)) {
                // The parser stops at a tag it cannot close; scan what follows
                // fail-closed, as an unterminated final envelope.
                return has_repaired_key_collision(remaining.substr(body), true);
            }
            call_body = remaining.substr(body, brace_end - body + 1);
            call_end = brace_end + 1;
        }
        if (has_repaired_key_collision(call_body, true)) {
            return true;
        }
        std::string next = remaining.substr(0, start);
        next.append(remaining, call_end, std::string::npos);
        // trim_whitespace in tool_calling.cpp trims these four bytes.
        size_t first = 0;
        size_t last = next.size();
        while (first < last && (next[first] == ' ' || next[first] == '\t' ||
                                next[first] == '\n' || next[first] == '\r')) {
            ++first;
        }
        while (last > first && (next[last - 1] == ' ' || next[last - 1] == '\t' ||
                                next[last - 1] == '\n' || next[last - 1] == '\r')) {
            --last;
        }
        remaining = next.substr(first, last - first);
    }
}

}  // namespace rac::llm::tool_calling

#endif  // RAC_FEATURES_LLM_TOOL_CALLING_KEY_REPAIR_INTERNAL_H

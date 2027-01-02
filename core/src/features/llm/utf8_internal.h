#ifndef RAC_FEATURES_LLM_UTF8_INTERNAL_H
#define RAC_FEATURES_LLM_UTF8_INTERNAL_H

#include <cstddef>
#include <random>
#include <string>

#include "features/common/utf8_decode.h"

namespace rac::llm {

// Preserve valid Unicode and replace each invalid byte with U+FFFD. Model output
// can end mid-character at max_tokens; repair it before parsing JSON or writing
// proto string fields. Validity rules and replacement live in
// features/common/utf8_decode.h.
//
// With @p repairs, every replacement is also followed by a tag holding its
// ordinal, so two keys that differed only in invalid bytes stay distinct until
// the caller has checked them. strip_utf8_repair_tags() removes the tags.
//
// The tag carries a random per-process value, so model text cannot spell it,
// raw or escaped.
inline const std::string& utf8_repair_tag() {
    static const std::string tag = [] {
        std::random_device random;
        return "\xF4\x8F\xBF\xBD" + std::to_string(random()) + "-" + std::to_string(random()) +
               "\xF4\x8F\xBF\xBD";  // U+10FFFD around the value
    }();
    return tag;
}

inline std::string sanitize_utf8(const std::string& in, std::size_t* repairs = nullptr) {
    if (repairs == nullptr) {
        return rac::utf8::replace_invalid(in);
    }
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0;
    while (i < in.size()) {
        const std::size_t len = rac::utf8::sequence_length(in, i);
        if (len > 0) {
            out.append(in, i, len);
            i += len;
        } else {
            out.append("\xEF\xBF\xBD");
            out.append(utf8_repair_tag());
            out.append(std::to_string(++*repairs));
            out.append(utf8_repair_tag());
            ++i;
        }
    }
    return out;
}

inline std::string strip_utf8_repair_tags(const std::string& in) {
    const std::string& tag = utf8_repair_tag();
    std::string out;
    out.reserve(in.size());
    std::size_t copied = 0;
    for (std::size_t open = in.find(tag); open != std::string::npos; open = in.find(tag, copied)) {
        const std::size_t close = in.find(tag, open + tag.size());
        if (close == std::string::npos) {
            break;
        }
        out.append(in, copied, open - copied);
        copied = close + tag.size();
    }
    out.append(in, copied, std::string::npos);
    return out;
}

}  // namespace rac::llm

#endif  // RAC_FEATURES_LLM_UTF8_INTERNAL_H

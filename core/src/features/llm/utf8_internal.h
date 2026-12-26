#ifndef RAC_FEATURES_LLM_UTF8_INTERNAL_H
#define RAC_FEATURES_LLM_UTF8_INTERNAL_H

#include <cstddef>
#include <string>

#include "features/common/utf8_decode.h"

namespace rac::llm {

// Preserve valid Unicode and replace each invalid byte with U+FFFD. Model output
// can end mid-character at max_tokens; repair it before parsing JSON or writing
// proto string fields. Validity rules live in features/common/utf8_decode.h.
inline std::string sanitize_utf8(const std::string& in) {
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
            ++i;
        }
    }
    return out;
}

}  // namespace rac::llm

#endif  // RAC_FEATURES_LLM_UTF8_INTERNAL_H

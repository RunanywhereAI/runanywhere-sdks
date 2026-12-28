#ifndef RAC_FEATURES_LLM_UTF8_INTERNAL_H
#define RAC_FEATURES_LLM_UTF8_INTERNAL_H

#include <cstddef>
#include <string>

#include "features/common/utf8_decode.h"

namespace rac::llm {

// Preserve valid Unicode and replace each invalid byte with U+FFFD. Model output
// can end mid-character at max_tokens; repair it before parsing JSON or writing
// proto string fields. Validity rules and replacement live in
// features/common/utf8_decode.h.
inline std::string sanitize_utf8(const std::string& in) {
    return rac::utf8::replace_invalid(in);
}

}  // namespace rac::llm

#endif  // RAC_FEATURES_LLM_UTF8_INTERNAL_H

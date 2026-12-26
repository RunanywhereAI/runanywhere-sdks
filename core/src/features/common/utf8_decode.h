#ifndef RAC_FEATURES_COMMON_UTF8_DECODE_H
#define RAC_FEATURES_COMMON_UTF8_DECODE_H

#include <cstddef>
#include <string>

namespace rac {
namespace utf8 {

// Length of the well-formed UTF-8 sequence that starts at text[i], or 0 when
// the bytes there are not one: a stray continuation byte, an overlong form
// (0xC0, 0xC1, 0xE0 0x80..0x9F, 0xF0 0x80..0x8F), a UTF-16 surrogate
// (0xED 0xA0..0xBF), a value above U+10FFFF (0xF4 0x90.., 0xF5..0xFF), or a
// sequence cut short. These are the RFC 3629 rules; each caller decides what
// to do with a 0 (replace the byte, skip it) and how many bytes to keep.
inline std::size_t sequence_length(const std::string& text, std::size_t i) {
    const std::size_t n = text.size();
    if (i >= n) {
        return 0;
    }
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    std::size_t len = 0;
    if (lead < 0x80) {
        return 1;
    } else if (lead >= 0xC2 && lead <= 0xDF) {
        len = 2;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        len = 3;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        len = 4;
    } else {
        return 0;
    }
    if (len > n - i) {
        return 0;
    }
    for (std::size_t k = 1; k < len; ++k) {
        if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80) {
            return 0;
        }
    }
    const unsigned char second = static_cast<unsigned char>(text[i + 1]);
    if ((lead == 0xE0 && second < 0xA0) || (lead == 0xED && second > 0x9F) ||
        (lead == 0xF0 && second < 0x90) || (lead == 0xF4 && second > 0x8F)) {
        return 0;
    }
    return len;
}

// Preserve valid Unicode and replace each byte that does not start a well-formed
// sequence with U+FFFD. Model output can end mid-character at max_tokens; repair
// it before parsing JSON or writing proto string fields.
inline std::string replace_invalid(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0;
    while (i < in.size()) {
        const std::size_t len = sequence_length(in, i);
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

}  // namespace utf8
}  // namespace rac

#endif  // RAC_FEATURES_COMMON_UTF8_DECODE_H

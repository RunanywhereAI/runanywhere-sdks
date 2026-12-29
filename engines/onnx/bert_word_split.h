#ifndef RAC_ENGINES_ONNX_BERT_WORD_SPLIT_H
#define RAC_ENGINES_ONNX_BERT_WORD_SPLIT_H

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "features/common/utf8_decode.h"

namespace runanywhere {
namespace rag {
namespace bert {

struct CodePointRange {
    char32_t first, last;
};

template <std::size_t N>
bool in_ranges(char32_t c, const CodePointRange (&ranges)[N]) {
    return std::any_of(std::begin(ranges), std::end(ranges),
                       [c](const CodePointRange& r) { return c >= r.first && c <= r.last; });
}

inline bool is_space(char32_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0xA0 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F ||
           c == 0x205F || c == 0x3000;
}

// Control and format characters, plus accents and vowel marks written as separate characters.
inline bool is_ignored(char32_t c) {
    static constexpr CodePointRange kRanges[] = {
        {0x00, 0x1F},     {0x7F, 0x9F},     {0xAD, 0xAD},     {0x300, 0x36F},   {0x591, 0x5BD},
        {0x5BF, 0x5BF},   {0x5C1, 0x5C2},   {0x5C4, 0x5C5},   {0x5C7, 0x5C7},   {0x610, 0x61A},
        {0x61C, 0x61C},   {0x64B, 0x65F},   {0x670, 0x670},   {0x900, 0x902},   {0x93A, 0x93A},
        {0x93C, 0x93C},   {0x941, 0x948},   {0x94D, 0x94D},   {0x951, 0x957},   {0x962, 0x963},
        {0xE31, 0xE31},   {0xE34, 0xE3A},   {0xE47, 0xE4E},   {0x200B, 0x200F}, {0x202A, 0x202E},
        {0x2060, 0x206F}, {0x3099, 0x309A}, {0xFE00, 0xFE0F}, {0xFEFF, 0xFEFF}, {0xFFFD, 0xFFFD},
    };
    return in_ranges(c, kRanges);
}

inline bool is_punctuation(char32_t c) {
    static constexpr CodePointRange kRanges[] = {
        {0x21, 0x2F},     {0x3A, 0x40},     {0x5B, 0x60},     {0x7B, 0x7E},     {0xA1, 0xA1},
        {0xA7, 0xA7},     {0xAB, 0xAB},     {0xB6, 0xB7},     {0xBB, 0xBB},     {0xBF, 0xBF},
        {0x37E, 0x37E},   {0x387, 0x387},   {0x589, 0x58A},   {0x5BE, 0x5BE},   {0x5F3, 0x5F4},
        {0x60C, 0x60D},   {0x61B, 0x61B},   {0x61D, 0x61F},   {0x66A, 0x66D},   {0x6D4, 0x6D4},
        {0x964, 0x965},   {0x970, 0x970},   {0x2010, 0x2027}, {0x2030, 0x2043}, {0x2045, 0x2051},
        {0x2053, 0x205E}, {0x3001, 0x3003}, {0x3008, 0x3011}, {0x3014, 0x301F}, {0x3030, 0x3030},
        {0x30FB, 0x30FB}, {0xFF01, 0xFF03}, {0xFF05, 0xFF0A}, {0xFF0C, 0xFF0F}, {0xFF1A, 0xFF1B},
        {0xFF1F, 0xFF20}, {0xFF3B, 0xFF3D}, {0xFF3F, 0xFF3F}, {0xFF5B, 0xFF5B}, {0xFF5D, 0xFF5D},
        {0xFF5F, 0xFF65},
    };
    return in_ranges(c, kRanges);
}

inline bool is_cjk_ideograph(char32_t c) {
    static constexpr CodePointRange kRanges[] = {
        {0x3400, 0x4DBF},
        {0x4E00, 0x9FFF},
        {0xF900, 0xFAFF},
        {0x20000, 0x2FA1F},
    };
    return in_ranges(c, kRanges);
}

// Lower-cases a letter and drops its accent or voicing mark.
inline char32_t fold(char32_t c) {
    // U+00C0 to U+017F
    static constexpr char16_t kLatin[] =
        u"aaaaaa\u00E6ceeeeiiii\u00F0nooooo\u00D7\u00F8uuuuy\u00FE\u00DF"
        u"aaaaaa\u00E6ceeeeiiii\u00F0nooooo\u00F7\u00F8uuuuy\u00FEy"
        u"aaaaaaccccccccdd\u0111\u0111eeeeeeeeeegggggggghh\u0127\u0127iiiiiiiii\u0131"
        u"\u0133\u0133jjkk\u0138llllll\u0140\u0140\u0142\u0142nnnnnn\u0149\u014B\u014B"
        u"oooooo\u0153\u0153rrrrrrsssssssstttt\u0167\u0167uuuuuuuuuuuuwwyyyzzzzzz\u017F";
    static_assert(std::size(kLatin) - 1 == 0x180 - 0xC0);
    // Letters outside the ranges below: Latin, Greek, Cyrillic, Arabic, Devanagari, kana.
    static constexpr struct {
        char32_t from, to;
    } kLetters[] = {
        {0x1A0, 'o'},   {0x1A1, 'o'},   {0x1AF, 'u'},   {0x1B0, 'u'},     {0x218, 's'},
        {0x219, 's'},   {0x21A, 't'},   {0x21B, 't'},   {0x386, 0x3B1},   {0x388, 0x3B5},
        {0x389, 0x3B7}, {0x38A, 0x3B9}, {0x38C, 0x3BF}, {0x38E, 0x3C5},   {0x38F, 0x3C9},
        {0x390, 0x3B9}, {0x3AA, 0x3B9}, {0x3AB, 0x3C5}, {0x3AC, 0x3B1},   {0x3AD, 0x3B5},
        {0x3AE, 0x3B7}, {0x3AF, 0x3B9}, {0x3B0, 0x3C5}, {0x3CA, 0x3B9},   {0x3CB, 0x3C5},
        {0x3CC, 0x3BF}, {0x3CD, 0x3C5}, {0x3CE, 0x3C9}, {0x400, 0x435},   {0x401, 0x435},
        {0x403, 0x433}, {0x407, 0x456}, {0x40C, 0x43A}, {0x40D, 0x438},   {0x40E, 0x443},
        {0x419, 0x438}, {0x439, 0x438}, {0x450, 0x435}, {0x451, 0x435},   {0x453, 0x433},
        {0x457, 0x456}, {0x45C, 0x43A}, {0x45D, 0x438}, {0x45E, 0x443},   {0x490, 0x491},
        {0x622, 0x627}, {0x623, 0x627}, {0x624, 0x648}, {0x625, 0x627},   {0x626, 0x64A},
        {0x958, 0x915}, {0x959, 0x916}, {0x95A, 0x917}, {0x95B, 0x91C},   {0x95C, 0x921},
        {0x95D, 0x922}, {0x95E, 0x92B}, {0x95F, 0x92F}, {0x3094, 0x3046}, {0x30F4, 0x30A6},
    };

    if (c < 0x80) {
        return c >= 'A' && c <= 'Z' ? c + 0x20 : c;
    }
    if (c >= 0xC0 && c <= 0x17F) {
        return kLatin[c - 0xC0];
    }
    if (c >= 0x1EA0 && c <= 0x1EF9) {  // Vietnamese
        return c < 0x1EB8   ? 'a'
               : c < 0x1EC8 ? 'e'
               : c < 0x1ECC ? 'i'
               : c < 0x1EE4 ? 'o'
               : c < 0x1EF2 ? 'u'
                            : 'y';
    }
    for (const auto& letter : kLetters) {
        if (letter.from == c) {
            return letter.to;
        }
    }
    if ((c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F)) {
        return c + 0x20;
    }
    if (c >= 0x402 && c <= 0x40F) {
        return c + 0x50;
    }
    if (c >= 0x304C && c <= 0x30FE) {
        // Hiragana and katakana have the same layout, 0x60 apart.
        const char32_t kana = c >= 0x30A0 ? c - 0x60 : c;
        if ((kana >= 0x304C && kana <= 0x3062 && kana % 2 == 0) || kana == 0x3065 ||
            kana == 0x3067 || kana == 0x3069) {
            return c - 1;
        }
        if (kana >= 0x3070 && kana <= 0x307D) {
            return c - (kana - 0x306F) % 3;
        }
    }
    return c;
}

inline void append_utf8(std::string& out, char32_t c) {
    const auto tail = [c](int shift) { return static_cast<char>(0x80 | ((c >> shift) & 0x3F)); };
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += {static_cast<char>(0xC0 | (c >> 6)), tail(0)};
    } else if (c < 0x10000) {
        out += {static_cast<char>(0xE0 | (c >> 12)), tail(6), tail(0)};
    } else {
        out += {static_cast<char>(0xF0 | (c >> 18)), tail(12), tail(6), tail(0)};
    }
}

/**
 * Splits text the way BERT's uncased tokenizer does before WordPiece: lower case, no accents,
 * and every punctuation mark and CJK ideograph as a word of its own. The vocabulary was built
 * from this split, so a different one gives the model other tokens than it was trained on.
 */
inline std::vector<std::string> split_words(const std::string& text) {
    std::vector<std::string> words;
    std::string current;
    const auto end_word = [&] {
        if (!current.empty()) {
            words.push_back(std::exchange(current, {}));
        }
    };

    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t len = rac::utf8::sequence_length(text, i);
        if (len == 0) {
            ++i;  // not UTF-8
            continue;
        }
        char32_t c = static_cast<unsigned char>(text[i]);
        if (len > 1) {
            c &= 0x7F >> len;
            for (std::size_t k = 1; k < len; ++k) {
                c = (c << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
            }
        }
        i += len;

        if (is_space(c)) {
            end_word();
        } else if (is_punctuation(c) || is_cjk_ideograph(c)) {
            end_word();
            append_utf8(current, c);
            end_word();
        } else if (c >= 0xAC00 && c <= 0xD7A3) {
            // The vocabulary holds Korean as single letters (jamo), not as syllables.
            const char32_t syllable = c - 0xAC00;
            append_utf8(current, 0x1100 + syllable / 588);
            append_utf8(current, 0x1161 + syllable % 588 / 28);
            if (syllable % 28 != 0) {
                append_utf8(current, 0x11A7 + syllable % 28);
            }
        } else if (!is_ignored(c)) {
            append_utf8(current, fold(c));
        }
    }
    end_word();
    return words;
}

}  // namespace bert
}  // namespace rag
}  // namespace runanywhere

#endif  // RAC_ENGINES_ONNX_BERT_WORD_SPLIT_H

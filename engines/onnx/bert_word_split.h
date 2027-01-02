#ifndef RAC_ENGINES_ONNX_BERT_WORD_SPLIT_H
#define RAC_ENGINES_ONNX_BERT_WORD_SPLIT_H

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "features/common/utf8_decode.h"

namespace runanywhere::rag::bert {

// The tables follow Hugging Face's tokenizers library, not the latest Unicode. Its data is older,
// so U+061D or U+08D3 count as letters. They cover the BMP, apart from the CJK compatibility
// ideographs. `ranges` holds the first and last character of each range.
inline bool in_ranges(char32_t c, std::u32string_view ranges) {
    const auto it = std::lower_bound(ranges.begin(), ranges.end(), c);
    return it != ranges.end() && (*it == c || (it - ranges.begin()) % 2 == 1);
}

// Control, format and private use characters, plus accents and vowel marks (category Mn).
inline bool is_ignored(char32_t c) {
    static constexpr std::u32string_view kRanges =
        U"\u00AD\u00AD\u0300\u036F\u0483\u0487\u0591\u05C7\u0600\u0605\u0610\u061C\u064B\u065F"
        U"\u0670\u0670\u06D6\u06DD\u06DF\u06E4\u06E7\u06E8\u06EA\u06ED\u070F\u070F\u0711\u0711"
        U"\u0730\u074A\u07A6\u07B0\u07EB\u07F3\u0816\u0819\u081B\u0823\u0825\u0827\u0829\u082D"
        U"\u0859\u085B\u08E3\u0902\u093A\u093A\u093C\u093C\u0941\u0948\u094D\u094D\u0951\u0957"
        U"\u0962\u0963\u0981\u0981\u09BC\u09BC\u09C1\u09C4\u09CD\u09CD\u09E2\u09E3\u0A01\u0A02"
        U"\u0A3C\u0A3C\u0A41\u0A51\u0A70\u0A71\u0A75\u0A82\u0ABC\u0ABC\u0AC1\u0AC8\u0ACD\u0ACD"
        U"\u0AE2\u0AE3\u0B01\u0B01\u0B3C\u0B3C\u0B3F\u0B3F\u0B41\u0B44\u0B4D\u0B56\u0B62\u0B63"
        U"\u0B82\u0B82\u0BC0\u0BC0\u0BCD\u0BCD\u0C00\u0C00\u0C3E\u0C40\u0C46\u0C56\u0C62\u0C63"
        U"\u0C81\u0C81\u0CBC\u0CBC\u0CBF\u0CBF\u0CC6\u0CC6\u0CCC\u0CCD\u0CE2\u0CE3\u0D01\u0D01"
        U"\u0D41\u0D44\u0D4D\u0D4D\u0D62\u0D63\u0DCA\u0DCA\u0DD2\u0DD6\u0E31\u0E31\u0E34\u0E3A"
        U"\u0E47\u0E4E\u0EB1\u0EB1\u0EB4\u0EBC\u0EC8\u0ECD\u0F18\u0F19\u0F35\u0F35\u0F37\u0F37"
        U"\u0F39\u0F39\u0F71\u0F7E\u0F80\u0F87\u0F8D\u0FBC\u0FC6\u0FC6\u102D\u1030\u1032\u1037"
        U"\u1039\u103A\u103D\u103E\u1058\u1059\u105E\u1060\u1071\u1074\u1082\u1082\u1085\u1086"
        U"\u108D\u108D\u109D\u109D\u135D\u135F\u1712\u1714\u1732\u1733\u1752\u1753\u1772\u1773"
        U"\u17B4\u17B5\u17B7\u17BD\u17C6\u17C6\u17C9\u17D3\u17DD\u17DD\u180B\u180E\u18A9\u18A9"
        U"\u1920\u1922\u1927\u1928\u1932\u1932\u1939\u193B\u1A17\u1A18\u1A1B\u1A1B\u1A56\u1A56"
        U"\u1A58\u1A60\u1A62\u1A62\u1A65\u1A6C\u1A73\u1A7F\u1AB0\u1ABD\u1B00\u1B03\u1B34\u1B34"
        U"\u1B36\u1B3C\u1B42\u1B42\u1B6B\u1B73\u1B80\u1B81\u1BA2\u1BA5\u1BA8\u1BA9\u1BAB\u1BAD"
        U"\u1BE6\u1BE6\u1BE8\u1BE9\u1BED\u1BED\u1BEF\u1BF1\u1C2C\u1C33\u1C36\u1C37\u1CD0\u1CE0"
        U"\u1CE2\u1CE8\u1CED\u1CED\u1CF4\u1CF4\u1CF8\u1CF9\u1DC0\u1DFF\u200B\u202E\u2060\u206F"
        U"\u20D0\u20DC\u20E1\u20E1\u20E5\u20F0\u2CEF\u2CF1\u2D7F\u2D7F\u2DE0\u2DFF\u302A\u302D"
        U"\u3099\u309A\uA66F\uA66F\uA674\uA67D\uA69E\uA69F\uA6F0\uA6F1\uA802\uA802\uA806\uA806"
        U"\uA80B\uA80B\uA825\uA826\uA8C4\uA8C4\uA8E0\uA8F1\uA926\uA92D\uA947\uA951\uA980\uA982"
        U"\uA9B3\uA9B3\uA9B6\uA9B9\uA9BC\uA9BC\uA9E5\uA9E5\uAA29\uAA2E\uAA31\uAA32\uAA35\uAA36"
        U"\uAA43\uAA43\uAA4C\uAA4C\uAA7C\uAA7C\uAAB0\uAAB0\uAAB2\uAAB4\uAAB7\uAAB8\uAABE\uAABF"
        U"\uAAC1\uAAC1\uAAEC\uAAED\uAAF6\uAAF6\uABE5\uABE5\uABE8\uABE8\uABED\uABED\uFB1E\uFB1E"
        U"\uFE00\uFE2F\uFEFF\uFEFF\uFFF9\uFFFB\uFFFD\uFFFD";
    return c < 0x20 || (c >= 0x7F && c <= 0x9F) || (c >= 0xE000 && c <= 0xF8FF) || c >= 0xE0000 ||
           in_ranges(c, kRanges);
}

// ASCII symbols and category P.
inline bool is_punctuation(char32_t c) {
    static constexpr std::u32string_view kRanges =
        U"!/:@[`{~\u00A1\u00A1\u00A7\u00A7\u00AB\u00AB\u00B6\u00B7\u00BB\u00BB\u00BF\u00BF"
        U"\u055A\u055F\u0589\u058A\u05BE\u05BE\u05C0\u05C0\u05C3\u05C3\u05C6\u05C6\u05F3\u05F4"
        U"\u0609\u060A\u060C\u060D\u061B\u061B\u061E\u061F\u066A\u066D\u06D4\u06D4\u0700\u070D"
        U"\u07F7\u07F9\u0830\u083E\u085E\u085E\u0964\u0965\u0970\u0970\u0AF0\u0AF0\u0DF4\u0DF4"
        U"\u0E4F\u0E4F\u0E5A\u0E5B\u0F04\u0F12\u0F14\u0F14\u0F3A\u0F3D\u0F85\u0F85\u0FD0\u0FD4"
        U"\u0FD9\u0FDA\u104A\u104F\u10FB\u10FB\u1360\u1368\u1400\u1400\u166E\u166E\u169B\u169C"
        U"\u16EB\u16ED\u1735\u1736\u17D4\u17D6\u17D8\u17DA\u1800\u180A\u1944\u1945\u1A1E\u1A1F"
        U"\u1AA0\u1AA6\u1AA8\u1AAD\u1B5A\u1B60\u1BFC\u1BFF\u1C3B\u1C3F\u1C7E\u1C7F\u1CC0\u1CC7"
        U"\u1CD3\u1CD3\u2010\u2027\u2030\u2043\u2045\u2051\u2053\u205E\u207D\u207E\u208D\u208E"
        U"\u2308\u230B\u2768\u2775\u27C5\u27C6\u27E6\u27EF\u2983\u2998\u29D8\u29DB\u29FC\u29FD"
        U"\u2CF9\u2CFC\u2CFE\u2CFF\u2D70\u2D70\u2E00\u2E2E\u2E30\u2E42\u3001\u3003\u3008\u3011"
        U"\u3014\u301F\u3030\u3030\u303D\u303D\u30A0\u30A0\u30FB\u30FB\uA4FE\uA4FF\uA60D\uA60F"
        U"\uA673\uA673\uA67E\uA67E\uA6F2\uA6F7\uA874\uA877\uA8CE\uA8CF\uA8F8\uA8FA\uA8FC\uA8FC"
        U"\uA92E\uA92F\uA95F\uA95F\uA9C1\uA9CD\uA9DE\uA9DF\uAA5C\uAA5F\uAADE\uAADF\uAAF0\uAAF1"
        U"\uABEB\uABEB\uFD3E\uFD3F\uFE10\uFE19\uFE30\uFE61\uFE63\uFE63\uFE68\uFE68\uFE6A\uFE6B"
        U"\uFF01\uFF03\uFF05\uFF0A\uFF0C\uFF0F\uFF1A\uFF1B\uFF1F\uFF3D\uFF3F\uFF3F\uFF5B\uFF5B"
        U"\uFF5D\uFF5D\uFF5F\uFF65";
    return in_ranges(c, kRanges);
}

inline bool is_cjk_ideograph(char32_t c) {
    return (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) ||
           (c >= 0xF900 && c <= 0xFAFF) || (c >= 0x20000 && c <= 0x2FA1F);
}

// Lower-cases a letter and drops its accent or voicing mark. Every kind of space becomes ' '.
inline char32_t fold(char32_t c) {
    // Base letters of U+00C0 to U+024F, then U+1E00 to U+1EFF. A dot: not an ASCII letter.
    static constexpr std::u32string_view kLatin =
        U"aaaaaa.ceeeeiiii.nooooo..uuuuy..aaaaaa.ceeeeiiii.nooooo..uuuuy.yaaaaaaccccccccdd..eeeeee"
        U"eeeegggggggghh..iiiiiiiii...jjkk.llllll....nnnnnn...oooooo..rrrrrrsssssssstttt..uuuuuuuu"
        U"uuuuwwyyyzzzzzz.................................oo.............uu......................."
        U".....aaiioouuuuuuuuuu.aaaa....ggkkoooo..j...gg..nnaa....aaaaeeeeiiiioooorrrruuuusstt..hh"
        U"......aaeeooooooooyy............................aabbbbbbccddddddddddeeeeeeeeeeffgghhhhhh"
        U"hhhhiiiikkkkkkllllllllmmmmmmnnnnnnnnoooooooopppprrrrrrrrssssssssssttttttttuuuuuuuuuuvvvv"
        U"wwwwwwwwwwxxxxyyzzzzzzhtwy......aaaaaaaaaaaaaaaaaaaaaaaaeeeeeeeeeeeeeeeeiiiioooooooooooo"
        U"oooooooooooouuuuuuuuuuuuuuyyyyyyyy......";
    // Groups of characters that all become the first one of their group.
    static constexpr std::u32string_view kGroups =
        U"| \u00A0\u1680\u2000\u2001\u2002\u2003\u2004\u2005\u2006\u2007\u2008\u2009\u200A\u2028"
        U"\u2029\u202F\u205F\u3000|;\u037E|<\u226E|=\u2260|>\u226F|`\u1FEF|a\u212B|k\u212A|\u00A8"
        U"\u0385\u1FC1\u1FED\u1FEE|\u00B4\u1FFD|\u00B7\u0387|\u00DF\u1E9E|\u00E6\u00C6\u01E2\u01E3"
        U"\u01FC\u01FD|\u00F0\u00D0|\u00F8\u00D8\u01FE\u01FF|\u00FE\u00DE|\u0111\u0110|\u0127"
        U"\u0126|\u0133\u0132|\u0140\u013F|\u0142\u0141|\u014B\u014A|\u0153\u0152|\u0167\u0166"
        U"|\u017F\u1E9B|\u0180\u0243|\u0183\u0182|\u0185\u0184|\u0188\u0187|\u018C\u018B|\u0192"
        U"\u0191|\u0195\u01F6|\u0199\u0198|\u019A\u023D|\u019E\u0220|\u01A3\u01A2|\u01A5\u01A4"
        U"|\u01A8\u01A7|\u01AD\u01AC|\u01B4\u01B3|\u01B6\u01B5|\u01B9\u01B8|\u01BD\u01BC|\u01BF"
        U"\u01F7|\u01C6\u01C4\u01C5|\u01C9\u01C7\u01C8|\u01CC\u01CA\u01CB|\u01DD\u018E|\u01E5"
        U"\u01E4|\u01F3\u01F1\u01F2|\u021D\u021C|\u0223\u0222|\u0225\u0224|\u023C\u023B|\u023F"
        U"\u2C7E|\u0240\u2C7F|\u0242\u0241|\u0250\u2C6F|\u0251\u2C6D|\u0252\u2C70|\u0253\u0181"
        U"|\u0254\u0186|\u0256\u0189|\u0257\u018A|\u0259\u018F|\u025B\u0190|\u025C\uA7AB|\u0260"
        U"\u0193|\u0261\uA7AC|\u0263\u0194|\u0265\uA78D|\u0266\uA7AA|\u0268\u0197|\u0269\u0196"
        U"|\u026A\uA7AE|\u026B\u2C62|\u026C\uA7AD|\u026F\u019C|\u0271\u2C6E|\u0272\u019D|\u0275"
        U"\u019F|\u027D\u2C64|\u0280\u01A6|\u0282\uA7C5|\u0283\u01A9|\u0287\uA7B1|\u0288\u01AE"
        U"|\u0289\u0244|\u028A\u01B1|\u028B\u01B2|\u028C\u0245|\u0292\u01B7\u01EE\u01EF|\u029D"
        U"\uA7B2|\u029E\uA7B0|\u02B9\u0374|\u03B1\u0386\u03AC|\u03B5\u0388\u03AD\u1F73\u1FC8\u1FC9"
        U"|\u03B7\u0389\u03AE\u1F75|\u03B8\u03F4|\u03B9\u038A\u0390\u03AA\u03AF\u03CA\u1FBE|\u03BF"
        U"\u038C\u03CC\u1F78\u1F79\u1FF8\u1FF9|\u03C1\u1FE4\u1FE5\u1FEC|\u03C5\u038E\u03AB\u03B0"
        U"\u03CB\u03CD\u1F7A\u1F7B|\u03C9\u038F\u03CE\u1F7C\u1F7D\u2126|\u03D2\u03D3\u03D4|\u03D7"
        U"\u03CF|\u03F2\u03F9|\u03F3\u037F|\u03F8\u03F7|\u03FB\u03FA|\u0433\u0403\u0453|\u0435"
        U"\u0400\u0401\u0450\u0451\u04D6\u04D7|\u0436\u04C1\u04C2\u04DC\u04DD|\u0437\u04DE\u04DF"
        U"|\u0438\u040D\u0419\u0439\u045D|\u043A\u040C\u045C|\u043E\u04E6\u04E7|\u0443\u040E\u045E"
        U"|\u0447\u04F4\u04F5|\u044B\u04F8\u04F9|\u044D\u04EC\u04ED|\u0456\u0407\u0457|\u0475"
        U"\u0476\u0477|\u04CF\u04C0|\u04D9\u04DA\u04DB|\u04E9\u04EA\u04EB|\u05D0\uFB2E\uFB2F"
        U"|\u05D1\uFB4C|\u05D5\uFB4B|\u05D9\uFB1D|\u05DB\uFB4D|\u05E4\uFB4E|\u05F2\uFB1F|\u0627"
        U"\u0622\u0623\u0625|\u0648\u0624|\u064A\u0626|\u06C1\u06C2|\u06D2\u06D3|\u06D5\u06C0"
        U"|\u091C\u095B|\u0921\u095C|\u0922\u095D|\u0928\u0929|\u092B\u095E|\u092F\u095F|\u0930"
        U"\u0931|\u0933\u0934|\u09A1\u09DC|\u09A2\u09DD|\u09AF\u09DF|\u0A16\u0A59|\u0A17\u0A5A"
        U"|\u0A1C\u0A5B|\u0A2B\u0A5E|\u0A32\u0A33|\u0A38\u0A36|\u0B21\u0B5C|\u0B22\u0B5D|\u0B47"
        U"\u0B48|\u0CC2\u0CCA|\u0CD5\u0CC0\u0CC7|\u0CD6\u0CC8|\u0DD9\u0DDA|\u0F40\u0F69|\u0F42"
        U"\u0F43|\u0F4C\u0F4D|\u0F51\u0F52|\u0F56\u0F57|\u0F5B\u0F5C|\u1025\u1026|\u1B35\u1B3B"
        U"\u1B3D\u1B43|\u1D79\uA77D|\u1D7D\u2C63|\u1D8E\uA7C6|\u1FBF\u1FCD\u1FCE\u1FCF|\u1FFE"
        U"\u1FDD\u1FDE\u1FDF|\u214E\u2132|\u2184\u2183|\u2190\u219A|\u2192\u219B|\u2194\u21AE"
        U"|\u21D0\u21CD|\u21D2\u21CF|\u21D4\u21CE|\u2203\u2204|\u2208\u2209|\u220B\u220C|\u2223"
        U"\u2224|\u2225\u2226|\u223C\u2241|\u2243\u2244|\u2245\u2247|\u2248\u2249|\u224D\u226D"
        U"|\u2261\u2262|\u2264\u2270|\u2265\u2271|\u2272\u2274|\u2273\u2275|\u2276\u2278|\u2277"
        U"\u2279|\u227A\u2280|\u227B\u2281|\u227C\u22E0|\u227D\u22E1|\u2282\u2284|\u2283\u2285"
        U"|\u2286\u2288|\u2287\u2289|\u2291\u22E2|\u2292\u22E3|\u22A2\u22AC|\u22A8\u22AD|\u22A9"
        U"\u22AE|\u22AB\u22AF|\u2ADD\u2ADC|\u2C61\u2C60|\u2C65\u023A|\u2C66\u023E|\u2C73\u2C72"
        U"|\u2C76\u2C75|\u2CEC\u2CEB|\u2CEE\u2CED|\u2CF3\u2CF2|\u3008\u2329|\u3009\u232A|\u3046"
        U"\u3094|\u306F\u3070\u3071|\u3072\u3073\u3074|\u3075\u3076\u3077|\u3078\u3079\u307A"
        U"|\u307B\u307C\u307D|\u309D\u309E|\u30A6\u30F4|\u30CF\u30D0\u30D1|\u30D2\u30D3\u30D4"
        U"|\u30D5\u30D6\u30D7|\u30D8\u30D9\u30DA|\u30DB\u30DC\u30DD|\u30FD\u30FE|\uA77A\uA779"
        U"|\uA77C\uA77B|\uA78C\uA78B|\uA791\uA790|\uA793\uA792|\uA794\uA7C4|\uA7C8\uA7C7|\uA7CA"
        U"\uA7C9|\uA7F6\uA7F5|\uAB53\uA7B3";
    // Step, first, last, target. With step 0 the whole run becomes the target, else every
    // `step`th letter from the first one on moves by the same distance.
    static constexpr std::u32string_view kRuns =
        U"|1\u03FD\u03FF\u037B|1\u0958\u095A\u0915|0\u04D0\u04D3\u0430|0\u04E2\u04E5\u0438"
        U"|1\u22EA\u22ED\u22B2|1\u30F7\u30FA\u30EF|0\uFB2A\uFB2D\u05E9|2\u1EFA\u1EFE\u1EFB"
        U"|1\u1F72\u1F76\u03B5|2\u1F73\u1F77\u03B5|2\u2C67\u2C6B\u2C68|2\u3065\u3069\u3064"
        U"|2\u30C5\u30C9\u30C4|0\u04EE\u04F3\u0443|1\u13F0\u13F5\u13F8|2\u0370\u0376\u0371"
        U"|2\u0246\u024E\u0247|2\uA77E\uA786\uA77F|2\uA7D0\uA7D8\uA7D1|2\u04C3\u04CD\u04C4"
        U"|0\u1FC2\u1FCC\u03B7|0\u1FF2\u1FFC\u03C9|0\u1FD0\u1FDB\u03B9|0\u1FE0\u1FEB\u03C5"
        U"|2\uA722\uA72E\uA723|1\u0402\u040F\u0452|0\u1F10\u1F1D\u03B5|0\u1F40\u1F4D\u03BF"
        U"|0\u1F20\u1F2F\u03B7|0\u1F30\u1F3F\u03B9|0\u1F50\u1F5F\u03C5|0\u1F60\u1F6F\u03C9"
        U"|0\u1F90\u1F9F\u03B7|0\u1FA0\u1FAF\u03C9|1\u2160\u216F\u2170|2\u03D8\u03EE\u03D9"
        U"|2\u304C\u3062\u304B|2\u30AC\u30C2\u30AB|1\u0391\u03A9\u03B1|1\u24B6\u24CF\u24D0"
        U"|1\uFF21\uFF3A\uFF41|2\uA680\uA69A\uA681|1\uFB30\uFB4A\u05D0|1\u0410\u042F\u0430"
        U"|2\u0460\u0480\u0461|1\u0531\u0556\u0561|2\uA640\uA66C\uA641|2\uA796\uA7C2\uA797"
        U"|1\u10A0\u10CD\u2D00|1\u1C90\u1CBF\u10D0|1\u2C00\u2C2F\u2C30|2\u048A\u04BE\u048B"
        U"|2\uA732\uA76E\uA733|1\u13A0\u13EF\uAB70|2\u04D4\u052E\u04D5|2\u2C80\u2CE2\u2C81"
        U"|0\u1F00\u1FBC\u03B1";

    if (c < 0x80) {
        return c >= 'A' && c <= 'Z' ? c + 0x20 : c;
    }
    const bool extended = c >= 0x1E00 && c <= 0x1EFF;
    if (extended || (c >= 0xC0 && c <= 0x24F)) {
        const char32_t letter = kLatin[extended ? c - 0x1E00 + 0x190 : c - 0xC0];
        if (letter != U'.') {
            return letter;
        }
    }
    const auto i = kGroups.find(c);
    if (i != kGroups.npos) {
        return kGroups[kGroups.rfind(U'|', i) + 1];
    }
    for (std::size_t run = 0; run < kRuns.size(); run += 5) {
        const char32_t step = kRuns[run + 1] - U'0', first = kRuns[run + 2];
        if (c >= first && c <= kRuns[run + 3] && (step == 0 || (c - first) % step == 0)) {
            return kRuns[run + 4] + (step == 0 ? 0 : c - first);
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

// Vowel signs and letters made of two characters: appends both and returns true.
inline bool append_two_parts(std::string& out, char32_t c) {
    static constexpr std::u32string_view kParts =
        U"\u09CB\u09C7\u09BE\u09CC\u09C7\u09D7\u0B4B\u0B47\u0B3E\u0B4C\u0B47\u0B57\u0B94\u0B92"
        U"\u0BD7\u0BCA\u0BC6\u0BBE\u0BCB\u0BC7\u0BBE\u0BCC\u0BC6\u0BD7\u0CCB\u0CC2\u0CD5\u0D4A"
        U"\u0D46\u0D3E\u0D4B\u0D47\u0D3E\u0D4C\u0D46\u0D57\u0DDC\u0DD9\u0DCF\u0DDD\u0DD9\u0DCF"
        U"\u0DDE\u0DD9\u0DDF\u1B06\u1B05\u1B35\u1B08\u1B07\u1B35\u1B0A\u1B09\u1B35\u1B0C\u1B0B"
        U"\u1B35\u1B0E\u1B0D\u1B35\u1B12\u1B11\u1B35\u1B40\u1B3E\u1B35\u1B41\u1B3F\u1B35";
    const auto i = kParts.find(c);
    if (i == kParts.npos || i % 3 != 0) {
        return false;
    }
    append_utf8(out, kParts[i + 1]);
    append_utf8(out, kParts[i + 2]);
    return true;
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

        if (!is_cjk_ideograph(c)) {
            c = fold(c);
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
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
        } else if (!is_ignored(c) && !append_two_parts(current, c)) {
            append_utf8(current, c);
        }
    }
    end_word();
    return words;
}

}  // namespace runanywhere::rag::bert

#endif  // RAC_ENGINES_ONNX_BERT_WORD_SPLIT_H

#ifndef RAC_FEATURES_COMMON_UTF8_STREAM_BOUNDARY_H
#define RAC_FEATURES_COMMON_UTF8_STREAM_BOUNDARY_H

#include <string>

#include "features/common/utf8_decode.h"

namespace rac {
namespace tokens {

// Number of trailing bytes that form a valid but unfinished RFC 3629 sequence.
// A trailing byte that cannot start a well-formed character (0xC0, 0xC1,
// 0xF5..0xFF) or a second byte outside the lead's narrower range is not held:
// feed() hands those bytes on so the caller replaces them with U+FFFD instead
// of dropping them at the end of the stream.
inline size_t incomplete_utf8_tail(const std::string& text) {
    const size_t n = text.size();
    const size_t limit = n < 3 ? n : 3;
    for (size_t back = 1; back <= limit; ++back) {
        const unsigned char c = static_cast<unsigned char>(text[n - back]);
        if ((c & 0xC0) == 0x80)
            continue;
        size_t need = 0;
        if (c >= 0xC2 && c <= 0xDF)
            need = 2;
        else if (c >= 0xE0 && c <= 0xEF)
            need = 3;
        else if (c >= 0xF0 && c <= 0xF4)
            need = 4;
        else
            return 0;
        if (back >= need)
            return 0;
        if (back >= 2) {
            const unsigned char second = static_cast<unsigned char>(text[n - back + 1]);
            if ((c == 0xE0 && second < 0xA0) || (c == 0xED && second > 0x9F) ||
                (c == 0xF0 && second < 0x90) || (c == 0xF4 && second > 0x8F)) {
                return 0;
            }
        }
        return back;
    }
    return 0;
}

class Utf8Assembler {
   public:
    const std::string& feed(const std::string& chunk) {
        out_.clear();
        pending_ += chunk;
        const size_t hold = incomplete_utf8_tail(pending_);
        if (pending_.size() > hold) {
            out_.assign(pending_, 0, pending_.size() - hold);
            pending_.erase(0, pending_.size() - hold);
        }
        return out_;
    }

    const std::string& flush() {
        out_.clear();
        const size_t hold = incomplete_utf8_tail(pending_);
        if (pending_.size() > hold) {
            out_.assign(pending_, 0, pending_.size() - hold);
        }
        pending_.clear();
        return out_;
    }

   private:
    std::string pending_;
    std::string out_;
};

// Feed `chunk` to the assembler and replace any byte that cannot be part of a
// well-formed character, so a chunk handed to a callback or a proto string field
// is valid UTF-8. Bytes of a character split across chunks stay in the assembler
// until the rest arrives.
inline std::string feed_valid_utf8(Utf8Assembler& assembler, const std::string& chunk) {
    return rac::utf8::replace_invalid(assembler.feed(chunk));
}

}  // namespace tokens
}  // namespace rac

#endif

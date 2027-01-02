#ifndef RUNANYWHERE_LLAMACPP_STOP_HELPERS_H
#define RUNANYWHERE_LLAMACPP_STOP_HELPERS_H

/**
 * Shared stop-sequence helpers for the llama.cpp engine. The text decode loop
 * handles built-in and chat-template stops. Caller-supplied stops are collected
 * and enforced separately by the LLM and VLM C APIs.
 */

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace runanywhere {
namespace llamacpp_internal {

/**
 * Find the earliest stop in the decode window, or std::string::npos if none matched.
 */
inline std::size_t find_first_stop_sequence(const std::string& window,
                                            const std::vector<std::string>& stops) {
    std::size_t earliest = std::string::npos;
    for (const auto& stop_seq : stops) {
        const std::size_t pos = window.find(stop_seq);
        if (pos != std::string::npos && (earliest == std::string::npos || pos < earliest)) {
            earliest = pos;
        }
    }
    return earliest;
}

/**
 * Maximum number of bytes to reserve when looking for a split stop.
 */
inline std::size_t max_stop_length(const std::vector<std::string>& stops) {
    std::size_t m = 0;
    for (const auto& s : stops) {
        if (s.size() > m) {
            m = s.size();
        }
    }
    return m;
}

/**
 * After checking for complete stops, retain the longest suffix that could
 * still become a stop as more text arrives.
 */
inline std::size_t partial_stop_length(const std::string& window,
                                       const std::vector<std::string>& stops) {
    std::size_t hold = 0;
    for (const auto& stop : stops) {
        if (stop.empty()) {
            continue;
        }
        const auto limit = std::min(window.size(), stop.size() - 1);
        for (auto len = limit; len > hold; --len) {
            if (window.compare(window.size() - len, len, stop, 0, len) == 0) {
                hold = len;
                break;
            }
        }
    }
    return hold;
}

/**
 * Append a chunk of any size to the reply and cut the reply before the first stop
 * sequence. Scans only the chunk and the bytes before it that a stop could start in.
 * Returns true when a stop sequence was found.
 */
inline bool append_until_stop(std::string* reply, const std::string& chunk,
                              const std::vector<std::string>& stops, std::size_t max_stop_len) {
    const std::size_t scan_start = reply->size() > max_stop_len ? reply->size() - max_stop_len : 0;
    reply->append(chunk);
    const std::size_t found = find_first_stop_sequence(reply->substr(scan_start), stops);
    if (found == std::string::npos) {
        return false;
    }
    reply->resize(scan_start + found);
    return true;
}

}  // namespace llamacpp_internal
}  // namespace runanywhere

#endif  // RUNANYWHERE_LLAMACPP_STOP_HELPERS_H

#ifndef RUNANYWHERE_LLAMACPP_STOP_HELPERS_H
#define RUNANYWHERE_LLAMACPP_STOP_HELPERS_H

/**
 * Shared caller-stop-sequence helpers for the llama.cpp engine.
 *
 * The inner generation loops (engines/llamacpp/llamacpp_backend.cpp) only honour
 * a built-in static stop list, so caller-supplied stops (passed via
 * rac_llm_options_t / rac_vlm_options_t) are enforced at the C-API boundary in
 * rac_llm_llamacpp.cpp and rac_vlm_llamacpp.cpp. These window-scanning
 * helpers are shared here so the LLM and VLM stop-enforcement paths share one definition.
 *
 * Collecting the stops out of the (differently-typed) option structs stays in
 * each TU — only these option-struct-agnostic string helpers are shared.
 */

#include <cstddef>
#include <string>
#include <vector>

namespace runanywhere {
namespace llamacpp_internal {

/**
 * Find the earliest occurrence of any caller-supplied stop sequence in the
 * decode window. Returns std::string::npos when no stop sequence is matched.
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
 * Compute the longest length across all caller-supplied stop sequences so the
 * scan window can be trimmed to that horizon without losing potential matches.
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

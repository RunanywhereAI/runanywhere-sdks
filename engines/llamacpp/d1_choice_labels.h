#ifndef RUNANYWHERE_LLAMACPP_D1_CHOICE_LABELS_H
#define RUNANYWHERE_LLAMACPP_D1_CHOICE_LABELS_H

#include <cctype>
#include <cstddef>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

namespace runanywhere::llamacpp_internal {

/**
 * One label per option of a choice question, in the order of `keys`.
 *
 * The keys are the labels when every one is a single letter and no two are equal. Otherwise every
 * option gets its positional label, so that two options can never share one.
 */
inline std::vector<std::string> choice_labels(const std::vector<std::string>& keys) {
    std::set<std::string> letters;
    for (const std::string& key : keys) {
        if (key.size() == 1 && std::isalpha(static_cast<unsigned char>(key[0]))) {
            letters.insert(key);
        }
    }
    if (letters.size() == keys.size()) {
        return keys;
    }
    std::vector<std::string> labels;
    for (size_t index = 0; index < keys.size(); ++index) {
        if (keys.size() <= 26) {
            labels.emplace_back(1, static_cast<char>('A' + index));
        } else {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "%02zu", index);
            labels.emplace_back(buf);
        }
    }
    return labels;
}

}  // namespace runanywhere::llamacpp_internal

#endif  // RUNANYWHERE_LLAMACPP_D1_CHOICE_LABELS_H

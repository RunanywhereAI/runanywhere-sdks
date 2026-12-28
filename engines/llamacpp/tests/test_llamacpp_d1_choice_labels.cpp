/**
 * @file test_llamacpp_d1_choice_labels.cpp
 * @brief The labels the llama.cpp engine gives the options of a d1 choice question.
 */

#include "d1_choice_labels.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

using runanywhere::llamacpp_internal::choice_labels;

int failures = 0;

std::string join(const std::vector<std::string>& values) {
    std::string out;
    for (const std::string& value : values) {
        out += "[" + value + "]";
    }
    return out;
}

void expect_labels(const char* what, const std::vector<std::string>& keys,
                   const std::vector<std::string>& expected) {
    const std::vector<std::string> actual = choice_labels(keys);
    if (actual != expected) {
        std::fprintf(stderr, "FAIL %s\n  expected: %s\n  actual:   %s\n", what,
                     join(expected).c_str(), join(actual).c_str());
        ++failures;
    }
}

}  // namespace

int main() {
    expect_labels("distinct single letters", {"y", "B", "q"}, {"y", "B", "q"});
    expect_labels("letters differing in case", {"a", "A"}, {"a", "A"});
    expect_labels("no single letters", {"billing", "technical", "7"}, {"A", "B", "C"});
    expect_labels("mixed keys that collide", {"B", "technical"}, {"A", "B"});
    expect_labels("duplicated letters", {"C", "C"}, {"A", "B"});

    std::vector<std::string> many(27, "option");
    many[0] = "B";
    std::vector<std::string> numbered;
    for (int i = 0; i < 27; ++i) {
        numbered.push_back((i < 10 ? "0" : "") + std::to_string(i));
    }
    expect_labels("more than 26 options", many, numbered);

    std::printf("test_llamacpp_d1_choice_labels: %d failures\n", failures);
    return failures == 0 ? 0 : 1;
}

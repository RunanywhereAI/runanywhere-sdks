/**
 * @file test_json_schema_to_gbnf.cpp
 * @brief Characterization tests for commons-owned JSON Schema → GBNF + repair.
 */

#include <cstdio>
#include <cstring>
#include <string>

#include "features/llm/json_schema_to_gbnf_internal.h"

namespace {

#define ASSERT_TRUE(cond)                                                                 \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "ASSERT FAIL @ %s:%d: " #cond "\n", __FILE__, __LINE__); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

#define ASSERT_SUBSTR(haystack, needle)                                                         \
    do {                                                                                        \
        if ((haystack).find(needle) == std::string::npos) {                                     \
            std::fprintf(stderr, "ASSERT FAIL @ %s:%d: '%s' not found in '%.200s'\n", __FILE__, \
                         __LINE__, (needle), (haystack).c_str());                               \
            return 1;                                                                           \
        }                                                                                       \
    } while (0)

int test_object_schema_compiles() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(rac::llm::json_schema_to_gbnf(
        R"({"type":"object","properties":{"name":{"type":"string"},"age":{"type":"integer"}}})",
        &grammar, &error));
    ASSERT_TRUE(error.empty());
    ASSERT_SUBSTR(grammar, "root ::=");
    ASSERT_SUBSTR(grammar, "obj0 ::=");
    ASSERT_SUBSTR(grammar, "integer ::=");
    ASSERT_SUBSTR(grammar, "string ::=");
    return 0;
}

int test_invalid_json_fails() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(!rac::llm::json_schema_to_gbnf("{not-json", &grammar, &error));
    ASSERT_TRUE(!error.empty());
    return 0;
}

int test_max_items_nested_optional_tails() {
    std::string grammar;
    ASSERT_TRUE(rac::llm::json_schema_to_gbnf(
        R"({"type":"array","items":{"type":"string"},"maxItems":2})", &grammar, nullptr));
    ASSERT_SUBSTR(grammar, "arr0t1 ::=");
    ASSERT_SUBSTR(grammar, "arr0t2 ::=");
    ASSERT_SUBSTR(grammar, "arr0 ::= \"[\" ws ( arr0t2 )? ws \"]\"");
    return 0;
}

int test_max_items_at_limit_is_accepted() {
    const std::string limit = std::to_string(rac::llm::kMaxArrayItemRules);
    std::string grammar;
    std::string error;
    ASSERT_TRUE(rac::llm::json_schema_to_gbnf(
        R"({"type":"array","items":{"type":"string"},"maxItems":)" + limit + "}", &grammar,
        &error));
    ASSERT_TRUE(error.empty());
    ASSERT_SUBSTR(grammar, ("arr0t" + limit + " ::=").c_str());
    ASSERT_SUBSTR(grammar, ("arr0 ::= \"[\" ws ( arr0t" + limit + " )? ws \"]\"").c_str());
    return 0;
}

int test_max_items_above_limit_fails() {
    const std::string over = std::to_string(rac::llm::kMaxArrayItemRules + 1);
    const std::string expected = "maxItems " + over;
    std::string grammar;
    std::string error;
    ASSERT_TRUE(!rac::llm::json_schema_to_gbnf(
        R"({"type":"array","items":{"type":"string"},"maxItems":)" + over + "}", &grammar,
        &error));
    ASSERT_SUBSTR(error, expected.c_str());
    ASSERT_SUBSTR(error, std::to_string(rac::llm::kMaxArrayItemRules).c_str());
    return 0;
}

int test_very_large_max_items_fails() {
    const char* schemas[] = {
        R"({"type":"array","maxItems":1000000000})",
        R"({"type":"array","maxItems":2147483648})",
        R"({"type":"array","maxItems":18446744073709551615})",
        R"({"type":"array","maxItems":1e300})",
        R"({"type":"array","maxItems":-2147483649})",
        R"({"type":"array","maxItems":-1e300})",
        R"({"type":"object","properties":{"tags":{"type":"array",)"
        R"("items":{"type":"string"},"maxItems":999999999}}})",
    };
    for (const char* schema : schemas) {
        std::string grammar;
        std::string error;
        ASSERT_TRUE(!rac::llm::json_schema_to_gbnf(schema, &grammar, &error));
        ASSERT_SUBSTR(error, "maxItems");
    }
    return 0;
}

int test_nested_array_max_items_share_the_limit() {
    const std::string limit = std::to_string(rac::llm::kMaxArrayItemRules);
    const std::string under = std::to_string(rac::llm::kMaxArrayItemRules - 1);

    std::string grammar;
    ASSERT_TRUE(rac::llm::json_schema_to_gbnf(
        R"({"type":"array","maxItems":1,"items":{"type":"array","maxItems":)" + under +
            R"(,"items":{"type":"string"}}})",
        &grammar, nullptr));

    std::string error;
    ASSERT_TRUE(!rac::llm::json_schema_to_gbnf(
        R"({"type":"array","maxItems":1,"items":{"type":"array","maxItems":)" + limit +
            R"(,"items":{"type":"string"}}})",
        &grammar, &error));
    ASSERT_SUBSTR(error, "across arrays");
    ASSERT_SUBSTR(error, limit.c_str());
    return 0;
}

int test_unsupported_schema_types_fail() {
    const char* schemas[] = {
        R"({"type":["string","null"]})",
        R"({"type":null})",
        R"({"type":7})",
        R"({"type":false})",
        R"({"type":{}})",
        R"({"type":"object","properties":{"name":{"type":["string","null"]}}})",
    };
    for (const char* schema : schemas) {
        std::string grammar;
        std::string error;
        ASSERT_TRUE(!rac::llm::json_schema_to_gbnf(schema, &grammar, &error));
        ASSERT_TRUE(!error.empty());
    }
    return 0;
}

int test_anyof_schema_still_compiles() {
    std::string grammar;
    ASSERT_TRUE(rac::llm::json_schema_to_gbnf(R"({"anyOf":[{"type":"string"},{"type":"null"}]})",
                                              &grammar, nullptr));
    ASSERT_SUBSTR(grammar, "root ::= any0");
    ASSERT_SUBSTR(grammar, "any0 ::= string | \"null\"");
    return 0;
}

int test_string_rule_is_strict_json() {
    std::string grammar;
    ASSERT_TRUE(rac::llm::json_schema_to_gbnf(R"({"type":"string"})", &grammar, nullptr));
    // Control characters are excluded, and \uXXXX is accepted unless it is a lone surrogate.
    ASSERT_SUBSTR(
        grammar,
        "string ::= \"\\\"\" ( [^\"\\\\\\x00-\\x1f] | \"\\\\\" ( [\"\\\\/bfnrt] | \"u\" ( "
        "( [0-9a-cA-CefEF] [0-9a-fA-F] | [dD] [0-7] ) [0-9a-fA-F] [0-9a-fA-F] | "
        "[dD] [89abAB] [0-9a-fA-F] [0-9a-fA-F] \"\\\\u\" [dD] [c-fC-F] [0-9a-fA-F] "
        "[0-9a-fA-F] ) ) )* \"\\\"\"");
    return 0;
}

int test_property_names_are_json_escaped() {
    std::string grammar;
    // Property `say "hi"` must be matched as the JSON text "say \"hi\"".
    ASSERT_TRUE(rac::llm::json_schema_to_gbnf(
        R"({"type":"object","properties":{"say \"hi\"":{"type":"integer"}}})", &grammar, nullptr));
    ASSERT_SUBSTR(grammar, "\"{\" ws \"\\\"say \\\\\\\"hi\\\\\\\"\\\"\" ws \":\" ws integer");

    // Property `a\b` must be matched as the JSON text "a\\b".
    ASSERT_TRUE(rac::llm::json_schema_to_gbnf(
        R"({"type":"object","properties":{"a\\b":{"type":"integer"}}})", &grammar, nullptr));
    ASSERT_SUBSTR(grammar, "\"{\" ws \"\\\"a\\\\\\\\b\\\"\" ws \":\" ws integer");

    // Property `a<newline>b` must be matched as the JSON text "a\nb".
    ASSERT_TRUE(rac::llm::json_schema_to_gbnf(
        R"({"type":"object","properties":{"a\nb":{"type":"integer"}}})", &grammar, nullptr));
    ASSERT_SUBSTR(grammar, "\"{\" ws \"\\\"a\\\\nb\\\"\" ws \":\" ws integer");

    // Plain and non-ASCII names are written as before.
    ASSERT_TRUE(
        rac::llm::json_schema_to_gbnf(R"({"type":"object","properties":{"name":{"type":"integer"},)"
                                      R"("café":{"type":"integer"}}})",
                                      &grammar, nullptr));
    ASSERT_SUBSTR(grammar, "\"\\\"name\\\"\" ws \":\" ws integer");
    ASSERT_SUBSTR(grammar, "\"\\\"caf\xc3\xa9\\\"\" ws \":\" ws integer");
    return 0;
}

int test_repair_prompt_is_deterministic() {
    const std::string prompt = rac::llm::structured_output_repair_prompt(
        "Extract the person", "{\"name\":1}",
        R"({"type":"object","properties":{"name":{"type":"string"}}})");
    ASSERT_SUBSTR(prompt, "Extract the person");
    ASSERT_SUBSTR(prompt, "Previous invalid answer: {\"name\":1}");
    ASSERT_SUBSTR(prompt, "Reply again with ONLY JSON");
    return 0;
}

}  // namespace

int main() {
    struct Case {
        const char* name;
        int (*fn)();
    } cases[] = {
        {"object_schema_compiles", test_object_schema_compiles},
        {"invalid_json_fails", test_invalid_json_fails},
        {"max_items_nested_optional_tails", test_max_items_nested_optional_tails},
        {"max_items_at_limit_is_accepted", test_max_items_at_limit_is_accepted},
        {"max_items_above_limit_fails", test_max_items_above_limit_fails},
        {"very_large_max_items_fails", test_very_large_max_items_fails},
        {"nested_array_max_items_share_the_limit", test_nested_array_max_items_share_the_limit},
        {"unsupported_schema_types_fail", test_unsupported_schema_types_fail},
        {"anyof_schema_still_compiles", test_anyof_schema_still_compiles},
        {"string_rule_is_strict_json", test_string_rule_is_strict_json},
        {"property_names_are_json_escaped", test_property_names_are_json_escaped},
        {"repair_prompt_is_deterministic", test_repair_prompt_is_deterministic},
    };

    int failed = 0;
    const int count = static_cast<int>(sizeof(cases) / sizeof(cases[0]));
    for (const auto& test_case : cases) {
        std::printf("[json_schema_to_gbnf] %s ... ", test_case.name);
        std::fflush(stdout);
        const int rc = test_case.fn();
        if (rc == 0) {
            std::printf("OK\n");
        } else {
            std::printf("FAIL\n");
            ++failed;
        }
    }
    std::printf("\n[json_schema_to_gbnf] %d/%d passed\n", count - failed, count);
    return failed == 0 ? 0 : 1;
}

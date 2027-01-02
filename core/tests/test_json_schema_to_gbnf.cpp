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
            std::fprintf(stderr, "ASSERT FAIL @ %s:%d: %s\n", __FILE__, __LINE__, #cond); \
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
        R"({"type":"array","items":{"type":"string"},"maxItems":)" + over + "}", &grammar, &error));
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

bool compile(const std::string& schema, std::string* grammar, std::string* error) {
    grammar->clear();
    error->clear();
    return rac::llm::json_schema_to_gbnf(schema, grammar, error);
}

size_t count_of(const std::string& haystack, const std::string& needle) {
    size_t count = 0;
    for (size_t pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + needle.size())) {
        ++count;
    }
    return count;
}

const char* kPersonDefs =
    R"("$defs":{"Person":{"type":"object","properties":{"name":{"type":"string"}},)"
    R"("required":["name"]}})";

int test_root_ref_to_object_compiles_to_object() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(
        compile(std::string(R"({"$ref":"#/$defs/Person",)") + kPersonDefs + "}", &grammar, &error));
    ASSERT_SUBSTR(grammar, "root ::= ref0\n");
    ASSERT_SUBSTR(grammar, "ref0 ::= obj1\n");
    ASSERT_SUBSTR(grammar, R"(obj1 ::= "{" ws "\"name\"" ws ":" ws string ws "}")");
    return 0;
}

int test_definitions_and_escaped_pointers_resolve() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"$ref":"#/definitions/a~1b","definitions":{"a/b":{"type":"integer"}}})",
                        &grammar, &error));
    ASSERT_SUBSTR(grammar, "root ::= ref0\n");
    ASSERT_SUBSTR(grammar, "ref0 ::= integer\n");
    return 0;
}

int test_repeated_ref_shares_one_rule() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"type":"object","properties":{"home":{"$ref":"#/$defs/A"},)"
                        R"("work":{"$ref":"#/$defs/A"}},"$defs":{"A":{"type":"string"}}})",
                        &grammar, &error));
    ASSERT_TRUE(count_of(grammar, "ref1 ::=") == 1);
    ASSERT_TRUE(count_of(grammar, "ws ref1") == 2);
    ASSERT_TRUE(grammar.find("ref2") == std::string::npos);
    return 0;
}

int test_recursive_ref_through_array_compiles() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"$ref":"#/$defs/Node","$defs":{"Node":{"type":"object","properties":)"
                        R"({"children":{"type":"array","items":{"$ref":"#/$defs/Node"}}}}}})",
                        &grammar, &error));
    ASSERT_SUBSTR(grammar, "ref0 ::= obj1\n");
    ASSERT_SUBSTR(grammar, R"(arr2 ::= "[" ws ( ref0 ( ws "," ws ref0 )* )? ws "]")");
    return 0;
}

int test_recursive_ref_with_a_way_out_compiles() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"$ref":"#/$defs/N","$defs":{"N":{"type":"object","properties":)"
                        R"({"next":{"anyOf":[{"$ref":"#/$defs/N"},{"type":"null"}]}}}}})",
                        &grammar, &error));
    ASSERT_SUBSTR(grammar, R"(any2 ::= ref0 | "null")");
    return 0;
}

int test_recursion_without_finite_instance_fails() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(!compile(R"({"$ref":"#/$defs/N","$defs":{"N":{"type":"object","properties":)"
                         R"({"next":{"$ref":"#/$defs/N"}}}}})",
                         &grammar, &error));
    ASSERT_SUBSTR(error, "no finite instance");
    return 0;
}

int test_reference_cycle_without_input_fails() {
    const char* schemas[] = {
        R"({"$ref":"#"})",
        R"({"anyOf":[{"$ref":"#"},{"type":"string"}]})",
        R"({"$ref":"#/$defs/a","$defs":{"a":{"$ref":"#/$defs/b"},"b":{"$ref":"#/$defs/a"}}})",
    };
    for (const char* schema : schemas) {
        std::string grammar;
        std::string error;
        ASSERT_TRUE(!compile(schema, &grammar, &error));
        ASSERT_SUBSTR(error, "consumes no input");
    }
    return 0;
}

int test_unusable_refs_fail() {
    struct {
        const char* schema;
        const char* error;
    } cases[] = {
        {R"({"$ref":"https://example.com/person.json"})", "not a local reference"},
        {R"({"$ref":"person.json#/Person"})", "not a local reference"},
        {R"({"$ref":"#/$defs/missing"})", "does not resolve"},
        {R"({"$ref":7})", "$ref must be a string"},
        {R"({"$ref":"#/$defs/none","$defs":{"none":false}})", "false schema"},
    };
    for (const auto& c : cases) {
        std::string grammar;
        std::string error;
        ASSERT_TRUE(!compile(c.schema, &grammar, &error));
        ASSERT_SUBSTR(error, c.error);
    }
    return 0;
}

int test_oneof_compiles_to_alternation() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"oneOf":[{"type":"object","properties":{"a":{"type":"string"}}},)"
                        R"({"type":"object","properties":{"b":{"type":"integer"}}}]})",
                        &grammar, &error));
    ASSERT_SUBSTR(grammar, "root ::= one0\n");
    ASSERT_SUBSTR(grammar, "one0 ::= obj1 | obj2");
    return 0;
}

int test_allof_merges_object_branches() {
    const std::string expected = R"(obj0 ::= "{" ws "\"age\"" ws ":" ws integer ws "," ws )"
                                 R"("\"name\"" ws ":" ws string ws "}")";
    const std::string age = R"("properties":{"age":{"type":"integer"}},"required":["age"])";
    const std::string schemas[] = {
        std::string(R"({"allOf":[{"$ref":"#/$defs/Person"},{)") + age + "}]," + kPersonDefs + "}",
        // Sibling constraints next to $ref narrow it the same way.
        std::string(R"({"$ref":"#/$defs/Person",)") + age + "," + kPersonDefs + "}",
    };
    for (const auto& schema : schemas) {
        std::string grammar;
        std::string error;
        ASSERT_TRUE(compile(schema, &grammar, &error));
        ASSERT_SUBSTR(grammar, "root ::= obj0\n");
        ASSERT_SUBSTR(grammar, expected.c_str());
    }
    return 0;
}

int test_allof_combines_shared_properties() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"allOf":[{"type":"object","properties":{"n":{"type":"number"}}},)"
                        R"({"properties":{"n":{"type":"integer"}}}]})",
                        &grammar, &error));
    ASSERT_SUBSTR(grammar, R"(obj0 ::= "{" ws "\"n\"" ws ":" ws integer ws "}")");
    return 0;
}

int test_allof_that_cannot_be_intersected_fails() {
    const char* schemas[] = {
        R"({"allOf":[{"type":"string"},{"type":"integer"}]})",
        R"({"allOf":[{"enum":["a"]},{"enum":["b"]}]})",
        R"({"allOf":[]})",
        R"({"allOf":[{"type":"string"},false]})",
        R"({"$ref":"#/$defs/a","minLength":1,"$defs":{"a":{"$ref":"#","maxLength":3}}})",
    };
    for (const char* schema : schemas) {
        std::string grammar;
        std::string error;
        ASSERT_TRUE(!compile(schema, &grammar, &error));
        ASSERT_TRUE(!error.empty());
    }
    return 0;
}

int test_untyped_schemas_infer_their_shape() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"properties":{"ok":{"type":"boolean"}}})", &grammar, &error));
    ASSERT_SUBSTR(grammar, R"(obj0 ::= "{" ws "\"ok\"" ws ":" ws boolean ws "}")");

    ASSERT_TRUE(compile(R"({"items":{"type":"integer"}})", &grammar, &error));
    ASSERT_SUBSTR(grammar, "root ::= arr0\n");
    return 0;
}

int test_unconstrained_schemas_accept_any_value() {
    for (const char* schema : {"{}", "true", R"({"description":"anything"})"}) {
        std::string grammar;
        std::string error;
        ASSERT_TRUE(compile(schema, &grammar, &error));
        ASSERT_SUBSTR(grammar, "root ::= jvalue\n");
        ASSERT_SUBSTR(grammar,
                      R"(jvalue ::= jobject | jarray | string | number | boolean | "null")");
        ASSERT_SUBSTR(grammar, "jobject ::=");
        ASSERT_SUBSTR(grammar, "jarray ::=");
        ASSERT_SUBSTR(grammar, "ws ::=");
        ASSERT_SUBSTR(grammar, "number ::=");
    }
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"type":"array"})", &grammar, &error));
    ASSERT_SUBSTR(grammar, R"(arr0 ::= "[" ws ( jvalue ( ws "," ws jvalue )* )? ws "]")");
    return 0;
}

int test_inexpressible_schemas_fail_instead_of_becoming_strings() {
    struct {
        const char* schema;
        const char* error;
    } cases[] = {
        {R"({"type":"date"})", "unsupported type"},
        {"false", "false schema"},
        {R"({"type":"object","properties":{"name":"string"}})", "must be an object or a boolean"},
    };
    for (const auto& c : cases) {
        std::string grammar;
        std::string error;
        ASSERT_TRUE(!compile(c.schema, &grammar, &error));
        ASSERT_SUBSTR(error, c.error);
    }
    return 0;
}

int test_deep_nesting_fails() {
    std::string schema;
    for (int i = 0; i < 200; ++i) {
        schema += R"({"type":"array","items":)";
    }
    schema += R"({"type":"string"})";
    schema += std::string(200, '}');
    std::string grammar;
    std::string error;
    ASSERT_TRUE(!compile(schema, &grammar, &error));
    ASSERT_SUBSTR(error, "depth");
    return 0;
}

int test_false_branches_are_skipped() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(
        compile(R"({"oneOf":[false,{"type":"string"},false,{"type":"null"}]})", &grammar, &error));
    ASSERT_SUBSTR(grammar, R"(one0 ::= string | "null")");
    ASSERT_TRUE(!compile(R"({"anyOf":[false,false]})", &grammar, &error));
    ASSERT_SUBSTR(error, "anyOf has no branch");
    return 0;
}

int test_percent_encoded_pointer_resolves() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"$ref":"#/%24defs/A%20B","$defs":{"A B":{"type":"boolean"}}})",
                        &grammar, &error));
    ASSERT_SUBSTR(grammar, "ref0 ::= boolean\n");
    ASSERT_TRUE(!compile(R"({"$ref":"#/%2"})", &grammar, &error));
    ASSERT_SUBSTR(error, "percent escape");
    return 0;
}

int test_recursive_ref_with_value_only_siblings_stays_shared() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"$ref":"#/$defs/N","$defs":{"N":{"type":"object","properties":{)"
                        R"("kids":{"type":"array","items":{"$ref":"#/$defs/N","minProperties":1,)"
                        R"("description":"child"}}}}}})",
                        &grammar, &error));
    ASSERT_TRUE(count_of(grammar, "ref0 ::=") == 1);
    ASSERT_SUBSTR(grammar, R"(arr2 ::= "[" ws ( ref0 ( ws "," ws ref0 )* )? ws "]")");
    return 0;
}

int test_alternatives_keep_their_siblings() {
    std::string grammar;
    std::string error;
    // allOf with an anyOf branch: the other branch's object applies to it.
    ASSERT_TRUE(compile(R"({"allOf":[{"type":"object","properties":{"a":{"type":"integer"}},)"
                        R"("required":["a"]},{"anyOf":[{"type":"object",)"
                        R"("properties":{"b":{"type":"integer"}},"required":["b"]}]}]})",
                        &grammar, &error));
    ASSERT_SUBSTR(grammar, R"(obj1 ::= "{" ws "\"a\"" ws ":" ws integer ws "," ws "\"b\"")");

    // $ref with an anyOf sibling: the target's properties reach every branch.
    ASSERT_TRUE(compile(R"({"$ref":"#/$defs/O","anyOf":[{"properties":{"x":{"type":"integer"}}},)"
                        R"({"properties":{"y":{"type":"boolean"}}}],)"
                        R"("$defs":{"O":{"type":"object","properties":{"id":{"type":"string"}}}}})",
                        &grammar, &error));
    ASSERT_SUBSTR(grammar, R"("\"id\"" ws ":" ws string ws "," ws "\"x\"" ws ":" ws integer)");
    ASSERT_SUBSTR(grammar, R"("\"id\"" ws ":" ws string ws "," ws "\"y\"" ws ":" ws boolean)");

    // anyOf and oneOf together: both hold.
    ASSERT_TRUE(compile(R"({"anyOf":[{"type":"string"},{"type":"integer"}],)"
                        R"("oneOf":[{"type":"integer"},{"type":"null"}]})",
                        &grammar, &error));
    ASSERT_SUBSTR(grammar, "one2 ::= integer\n");
    ASSERT_SUBSTR(grammar, "any0 ::= one2\n");
    return 0;
}

int test_repeated_allof_references_stay_linear() {
    // D_i = allOf [D_(i-1), D_(i-1)]: expanding every reference would collect
    // 2^24 copies of D0.
    std::string schema = R"({"allOf":[{"$ref":"#/$defs/D24"}],"$defs":{"D0":{"type":"string"})";
    for (int i = 1; i <= 24; ++i) {
        const std::string prev = "{\"$ref\":\"#/$defs/D" + std::to_string(i - 1) + "\"}";
        schema += ",\"D" + std::to_string(i) + "\":{\"allOf\":[" + prev + "," + prev + "]}";
    }
    schema += "}}";
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(schema, &grammar, &error));
    ASSERT_SUBSTR(grammar, "root ::= string\n");
    return 0;
}

int test_values_narrow_each_other() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"allOf":[{"const":1},{"enum":[1,2]}]})", &grammar, &error));
    ASSERT_SUBSTR(grammar, "const0 ::= \"1\"");
    ASSERT_TRUE(compile(R"({"type":"string","enum":["a",1,"b"]})", &grammar, &error));
    ASSERT_SUBSTR(grammar, R"(enum0 ::= "\"a\"" | "\"b\"")");
    ASSERT_TRUE(
        compile(R"({"allOf":[{"enum":["a","b","c"]},{"enum":["c","b"]}]})", &grammar, &error));
    ASSERT_SUBSTR(grammar, R"(enum0 ::= "\"b\"" | "\"c\"")");
    return 0;
}

int test_schemas_that_admit_no_value_fail() {
    const char* schemas[] = {
        R"({"allOf":[{"const":1},{"enum":[2]}]})",
        R"({"allOf":[{"type":"string"},{"const":1}]})",
        R"({"$ref":"#/$defs/one","enum":[2],"$defs":{"one":{"const":1}}})",
        R"({"type":"integer","enum":["a"]})",
        R"({"enum":[]})",
        R"({"anyOf":[{"type":"string","const":1},false]})",
    };
    for (const char* schema : schemas) {
        std::string grammar;
        std::string error;
        ASSERT_TRUE(!compile(schema, &grammar, &error));
        ASSERT_TRUE(!error.empty());
    }
    return 0;
}

int test_branches_that_admit_no_value_are_dropped() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(
        compile(R"({"anyOf":[{"type":"string","const":1},{"type":"integer"}]})", &grammar, &error));
    ASSERT_SUBSTR(grammar, "any0 ::= integer\n");

    // The dropped branch's rules, including its reference rule, are taken
    // back, so the kept branch builds its own instead of naming a missing one.
    ASSERT_TRUE(compile(R"({"anyOf":[{"type":"object","properties":{"r":{"$ref":"#/$defs/R"},)"
                        R"("bad":{"type":"string","const":1}}},{"type":"object",)"
                        R"("properties":{"r":{"$ref":"#/$defs/R"}}}],)"
                        R"("$defs":{"R":{"type":"integer"}}})",
                        &grammar, &error));
    ASSERT_SUBSTR(grammar, "ref3 ::= integer\n");
    ASSERT_TRUE(grammar.find("ref1") == std::string::npos);
    return 0;
}

int test_empty_compositions_and_types_fail() {
    struct {
        const char* schema;
        const char* error;
    } cases[] = {
        {R"({"anyOf":[]})", "anyOf requires a nonempty array"},
        {R"({"oneOf":[]})", "oneOf requires a nonempty array"},
        {R"({"anyOf":{}})", "anyOf requires a nonempty array"},
        {R"({"type":""})", "unsupported type \"\""},
    };
    for (const auto& c : cases) {
        std::string grammar;
        std::string error;
        ASSERT_TRUE(!compile(c.schema, &grammar, &error));
        ASSERT_SUBSTR(error, c.error);
    }
    return 0;
}

int test_string_rule_matches_json_strings() {
    std::string grammar;
    std::string error;
    ASSERT_TRUE(compile(R"({"type":"string"})", &grammar, &error));
    // No raw control characters, and \u escapes with four hex digits.
    ASSERT_SUBSTR(grammar, R"([^"\\\x00-\x1F])");
    ASSERT_SUBSTR(grammar, R"("u" [0-9a-fA-F] [0-9a-fA-F] [0-9a-fA-F] [0-9a-fA-F])");
    return 0;
}

int test_schema_root_follows_root_ref() {
    const auto document = nlohmann::json::parse(
        R"({"$ref":"#/$defs/A","$defs":{"A":{"$ref":"#/$defs/L"},"L":{"type":"array"}}})");
    ASSERT_TRUE(rac::llm::json_schema_root(document) == document["$defs"]["L"]);

    const auto with_type = nlohmann::json::parse(
        R"({"$ref":"#/$defs/L","type":"object","$defs":{"L":{"type":"array"}}})");
    ASSERT_TRUE(&rac::llm::json_schema_root(with_type) == &with_type);

    const auto remote = nlohmann::json::parse(R"({"$ref":"https://example.com/s.json"})");
    ASSERT_TRUE(&rac::llm::json_schema_root(remote) == &remote);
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
        {"root_ref_to_object_compiles_to_object", test_root_ref_to_object_compiles_to_object},
        {"definitions_and_escaped_pointers_resolve", test_definitions_and_escaped_pointers_resolve},
        {"repeated_ref_shares_one_rule", test_repeated_ref_shares_one_rule},
        {"recursive_ref_through_array_compiles", test_recursive_ref_through_array_compiles},
        {"recursive_ref_with_a_way_out_compiles", test_recursive_ref_with_a_way_out_compiles},
        {"recursion_without_finite_instance_fails", test_recursion_without_finite_instance_fails},
        {"reference_cycle_without_input_fails", test_reference_cycle_without_input_fails},
        {"unusable_refs_fail", test_unusable_refs_fail},
        {"oneof_compiles_to_alternation", test_oneof_compiles_to_alternation},
        {"allof_merges_object_branches", test_allof_merges_object_branches},
        {"allof_combines_shared_properties", test_allof_combines_shared_properties},
        {"allof_that_cannot_be_intersected_fails", test_allof_that_cannot_be_intersected_fails},
        {"untyped_schemas_infer_their_shape", test_untyped_schemas_infer_their_shape},
        {"unconstrained_schemas_accept_any_value", test_unconstrained_schemas_accept_any_value},
        {"inexpressible_schemas_fail_instead_of_becoming_strings",
         test_inexpressible_schemas_fail_instead_of_becoming_strings},
        {"deep_nesting_fails", test_deep_nesting_fails},
        {"false_branches_are_skipped", test_false_branches_are_skipped},
        {"percent_encoded_pointer_resolves", test_percent_encoded_pointer_resolves},
        {"recursive_ref_with_value_only_siblings_stays_shared",
         test_recursive_ref_with_value_only_siblings_stays_shared},
        {"alternatives_keep_their_siblings", test_alternatives_keep_their_siblings},
        {"repeated_allof_references_stay_linear", test_repeated_allof_references_stay_linear},
        {"values_narrow_each_other", test_values_narrow_each_other},
        {"schemas_that_admit_no_value_fail", test_schemas_that_admit_no_value_fail},
        {"branches_that_admit_no_value_are_dropped", test_branches_that_admit_no_value_are_dropped},
        {"empty_compositions_and_types_fail", test_empty_compositions_and_types_fail},
        {"string_rule_matches_json_strings", test_string_rule_matches_json_strings},
        {"schema_root_follows_root_ref", test_schema_root_follows_root_ref},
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

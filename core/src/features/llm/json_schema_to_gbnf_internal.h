#ifndef RAC_FEATURES_LLM_JSON_SCHEMA_TO_GBNF_INTERNAL_H
#define RAC_FEATURES_LLM_JSON_SCHEMA_TO_GBNF_INTERNAL_H

#include <string>

namespace rac::llm {

// Upper bound on the array item rules a single schema may generate. An array
// with maxItems N emits N rules and nested arrays add to the total, so a
// larger maxItems, or arrays whose maxItems sum above this bound, fail
// compilation instead of allocating an unbounded grammar.
inline constexpr int kMaxArrayItemRules = 256;

// Compile a JSON Schema document (UTF-8) to a llama.cpp-style GBNF grammar.
// Supports the same subset as bindings/python/runanywhere/grammar.py /
// bindings/electron/src/grammar.ts: object/array/string/number/integer/
// boolean/null/enum/const/anyOf plus maxItems via nested optional tails, up
// to kMaxArrayItemRules array item rules per schema. Returns false on invalid
// JSON, unsupported value types, or a maxItems value that goes over the
// limit; *out_error is a short reason.
bool json_schema_to_gbnf(const std::string& schema_json, std::string* out_grammar,
                         std::string* out_error = nullptr);

// One-retry repair prompt shared by every SDK generateStructured(mode=repair).
std::string structured_output_repair_prompt(const std::string& original_prompt,
                                            const std::string& invalid_output,
                                            const std::string& schema_json);

}  // namespace rac::llm

#endif  // RAC_FEATURES_LLM_JSON_SCHEMA_TO_GBNF_INTERNAL_H

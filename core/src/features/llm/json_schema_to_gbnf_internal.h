#ifndef RAC_FEATURES_LLM_JSON_SCHEMA_TO_GBNF_INTERNAL_H
#define RAC_FEATURES_LLM_JSON_SCHEMA_TO_GBNF_INTERNAL_H

#include <nlohmann/json.hpp>
#include <string>

namespace rac::llm {

// Upper bound on the array item rules a single schema may generate. An array
// with maxItems N emits N rules and nested arrays add to the total, so a
// larger maxItems, or arrays whose maxItems sum above this bound, fail
// compilation instead of allocating an unbounded grammar.
inline constexpr int kMaxArrayItemRules = 256;

// Compile a JSON Schema document (UTF-8) to a llama.cpp-style GBNF grammar.
// Supports object/array/string/number/integer/boolean/null/enum/const, maxItems
// via nested optional tails (up to kMaxArrayItemRules item rules per schema),
// and the composition keywords:
// - anyOf, and oneOf as the same alternation (exclusivity is left to the
//   validator, since a grammar cannot express it);
// - allOf, by merging its branches: properties and required are combined, and
//   type, const, enum, anyOf and oneOf must agree;
// - local $ref ("#" or "#/..." pointers, e.g. into $defs or definitions). Each
//   target compiles to one shared rule, so recursive schemas become recursive
//   rules. Siblings of $ref that change the grammar (type, properties,
//   items, ...) are merged as in allOf; other siblings are ignored.
// A schema with `properties` and no type is an object, one with `items` is an
// array, and `{}`, `true` or a missing `items` accept any JSON value. Siblings
// of anyOf/oneOf that shape the value apply to every branch, and branches
// that admit no value are dropped. const, enum and type narrow each other.
// Keywords that only narrow a value (pattern, minimum, ...) are not compiled.
// Returns false, with a short reason in *out_error, on invalid JSON, an
// unsupported, empty or non-string type, a non-local or unresolvable $ref, an
// empty anyOf/oneOf, a schema that admits no value (the false schema, an allOf
// whose type or const values conflict, const/enum/type with nothing in
// common), a recursion the decoder could never finish, or a schema over the
// size limits.
bool json_schema_to_gbnf(const std::string& schema_json, std::string* out_grammar,
                         std::string* out_error = nullptr);

// The schema `document` describes at its root: follows a root-level local
// $ref, and chains of them, the way json_schema_to_gbnf does, so callers that
// pick a prompt shape agree with the grammar. Returns `document` itself when
// its root has no $ref, has shape siblings, or does not resolve.
const nlohmann::json& json_schema_root(const nlohmann::json& document);

// One-retry repair prompt shared by every SDK generateStructured(mode=repair).
std::string structured_output_repair_prompt(const std::string& original_prompt,
                                            const std::string& invalid_output,
                                            const std::string& schema_json);

}  // namespace rac::llm

#endif  // RAC_FEATURES_LLM_JSON_SCHEMA_TO_GBNF_INTERNAL_H

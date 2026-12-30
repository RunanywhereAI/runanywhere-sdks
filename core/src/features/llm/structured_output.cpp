/**
 * @file structured_output.cpp
 * @brief LLM Structured Output JSON Parsing Implementation
 *
 * C++ port of Swift's StructuredOutputHandler.swift from:
 * Sources/RunAnywhere/Features/LLM/StructuredOutput/StructuredOutputHandler.swift
 *
 * IMPORTANT: This is a direct translation of the Swift implementation.
 * Do NOT add features not present in the Swift code.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "features/llm/json_schema_to_gbnf_internal.h"
#include "features/llm/llm_thinking_tags_internal.h"
#include "features/llm/rac_llm_lifecycle_bridge.h"
#include "features/llm/structured_output_internal.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_platform_adapter.h"
#include "rac/features/llm/rac_llm_service.h"
#include "rac/features/llm/rac_llm_structured_output.h"
#include "rac/features/llm/rac_llm_thinking.h"
#include "rac/foundation/rac_proto_adapters.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "structured_output.pb.h"
#endif

using nlohmann::json;

// =============================================================================
// HELPER FUNCTIONS
// =============================================================================

/**
 * @brief Trim whitespace from the beginning and end of a string
 *
 * @param str Input string
 * @param out_start Output: Start position after leading whitespace
 * @param out_end Output: End position before trailing whitespace (exclusive)
 */
static void trim_whitespace(const char* str, size_t* out_start, size_t* out_end) {
    size_t len = strlen(str);
    size_t start = 0;
    size_t end = len;

    // Skip leading whitespace
    while (start < len &&
           (str[start] == ' ' || str[start] == '\t' || str[start] == '\n' || str[start] == '\r')) {
        start++;
    }

    // Skip trailing whitespace
    while (end > start && (str[end - 1] == ' ' || str[end - 1] == '\t' || str[end - 1] == '\n' ||
                           str[end - 1] == '\r')) {
        end--;
    }

    *out_start = start;
    *out_end = end;
}

static char* dup_owned_string(const std::string& value) {
    char* copy = static_cast<char*>(malloc(value.size() + 1));
    if (!copy) {
        return nullptr;
    }
    memcpy(copy, value.c_str(), value.size() + 1);
    return copy;
}

static bool parse_json_value(const char* text, json* out_value) {
    if (!text || !out_value) {
        return false;
    }
    json parsed = json::parse(text, nullptr, false);
    if (parsed.is_discarded()) {
        return false;
    }
    *out_value = std::move(parsed);
    return true;
}

static std::string validation_errors_to_json(const std::vector<std::string>& errors) {
    json arr = json::array();
    for (const auto& error : errors) {
        arr.push_back(error);
    }
    return arr.dump();
}

static std::string json_type_name(const json& value) {
    if (value.is_object()) {
        return "object";
    }
    if (value.is_array()) {
        return "array";
    }
    if (value.is_string()) {
        return "string";
    }
    if (value.is_boolean()) {
        return "boolean";
    }
    if (value.is_number_integer()) {
        return "integer";
    }
    if (value.is_number()) {
        return "number";
    }
    if (value.is_null()) {
        return "null";
    }
    return "unknown";
}

static bool json_matches_schema_type(const json& value, const std::string& type) {
    if (type == "object") {
        return value.is_object();
    }
    if (type == "array") {
        return value.is_array();
    }
    if (type == "string") {
        return value.is_string();
    }
    if (type == "boolean") {
        return value.is_boolean();
    }
    if (type == "integer") {
        return value.is_number_integer();
    }
    if (type == "number") {
        return value.is_number();
    }
    if (type == "null") {
        return value.is_null();
    }
    return true;
}

// Shared across branches so repeated references cannot expand exponentially.
// Count each occurrence independently to retain oneOf multiplicity.
struct ReferenceBudget {
    // Limit stack use independently of total work across sibling branches.
    static constexpr size_t max_depth = 128;
    size_t remaining = 4096;
    bool exhausted = false;
};

// Follow local references within this document. Keep the original schema
// on a broken or cyclic chain, and retain each link for sibling constraints.
static std::vector<const json*> root_schemas(ReferenceBudget& budget, const json& document,
                                             const json& start) {
    std::vector<const json*> chain{&start};
    while (chain.back()->contains("$ref")) {
        if (!budget.remaining) {
            budget.exhausted = true;
            return {&start};
        }
        --budget.remaining;
        const auto& ref = chain.back()->at("$ref");
        if (!ref.is_string() || ref.get_ref<const std::string&>().compare(0, 2, "#/") != 0) {
            return {&start};
        }
        try {
            const auto& target = document.at(json::json_pointer(ref.get<std::string>().substr(1)));
            if ((!target.is_object() && !target.is_boolean()) ||
                std::find(chain.begin(), chain.end(), &target) != chain.end()) {
                return {&start};
            }
            chain.push_back(&target);
        } catch (const json::exception&) {
            return {&start};
        }
    }
    return chain;
}

// Keep integer bounds exact even when a double cannot represent them (above 2^53).
static int compare_numbers(const json& a, const json& b) {
    if (a.is_number_float() && b.is_number_float())
        return (a > b) - (a < b);
    if (a.is_number_float())
        return -compare_numbers(b, a);
    if (b.is_number_float()) {
        const double d = b.get<double>();
        // Check the conversion range before truncating toward zero.
        if (d < -0x1p63)
            return 1;
        if (d >= 0x1p64)
            return -1;
        const json whole = d < 0 ? json(static_cast<json::number_integer_t>(d))
                                 : json(static_cast<json::number_unsigned_t>(d));
        const int order = compare_numbers(a, whole);
        if (order || d == std::trunc(d))
            return order;
        return d < 0 ? 1 : -1;
    }
    const bool negative_a = !a.is_number_unsigned() && a.get<json::number_integer_t>() < 0;
    const bool negative_b = !b.is_number_unsigned() && b.get<json::number_integer_t>() < 0;
    if (negative_a != negative_b)
        return negative_a ? -1 : 1;
    const auto left = a.get<json::number_unsigned_t>();
    const auto right = b.get<json::number_unsigned_t>();
    return (left > right) - (left < right);
}

static void validate_json_against_schema(ReferenceBudget& budget, size_t depth,
                                         const json& document, const json& value,
                                         const json& schema, const std::string& path,
                                         std::vector<std::string>* errors,
                                         bool* unsupported = nullptr, bool resolved_ref = false,
                                         std::vector<const json*> ancestors = {}) {
    if (depth >= ReferenceBudget::max_depth)
        budget.exhausted = true;
    if (budget.exhausted)
        return;
    if (!resolved_ref && schema.contains("$ref")) {
        const auto roots = root_schemas(budget, document, schema);
        if (budget.exhausted)
            return;
        for (const auto* part : roots) {
            if (part->is_boolean()) {
                if (!part->get<bool>())
                    errors->push_back(path + " is rejected by the false schema");
                return;
            }
            if (std::find(ancestors.begin(), ancestors.end(), part) != ancestors.end()) {
                if (unsupported)
                    *unsupported = true;
                errors->push_back("Cyclic scalar schema reference");
                return;
            }
            if (part == &schema && roots.size() == 1)
                break;  // Keep legacy behavior for a broken or cyclic reference.
            validate_json_against_schema(budget, depth + 1, document, value, *part, path, errors,
                                         unsupported, true, ancestors);
            if (budget.exhausted)
                return;
        }
        if (roots.size() > 1)
            return;
    }
    if (!schema.is_object()) {
        return;
    }

    const auto type_it = schema.find("type");
    if (type_it != schema.end()) {
        bool type_ok = true;
        std::string expected_type;
        if (type_it->is_string()) {
            expected_type = type_it->get<std::string>();
            type_ok = json_matches_schema_type(value, expected_type);
        } else if (type_it->is_array()) {
            type_ok = false;
            for (const auto& candidate : *type_it) {
                if (candidate.is_string()) {
                    const std::string candidate_type = candidate.get<std::string>();
                    if (json_matches_schema_type(value, candidate_type)) {
                        type_ok = true;
                        break;
                    }
                    if (!expected_type.empty()) {
                        expected_type += "|";
                    }
                    expected_type += candidate_type;
                }
            }
        }

        if (!type_ok) {
            errors->push_back(path + " must be " + expected_type + " but was " +
                              json_type_name(value));
            return;
        }
    }

    const auto constant = schema.find("const");
    if (constant != schema.end() && value != *constant) {
        errors->push_back(path + " does not match const");
        return;
    }
    for (const auto* key : {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum"}) {
        const auto bound = schema.find(key);
        if (bound == schema.end())
            continue;
        if (!bound->is_number()) {
            errors->push_back(path + " requires a numeric bound for " + key);
            return;
        }
        if (!value.is_number())
            continue;
        const int order = compare_numbers(value, *bound);
        const std::string_view keyword(key);
        if ((keyword == "minimum" && order < 0) || (keyword == "maximum" && order > 0) ||
            (keyword == "exclusiveMinimum" && order <= 0) ||
            (keyword == "exclusiveMaximum" && order >= 0)) {
            errors->push_back(path + " violates " + key);
            return;
        }
    }
    if (value.is_primitive()) {
        for (auto it = schema.begin(); it != schema.end(); ++it) {
            const auto& key = it.key();
            if ((resolved_ref && key == "$ref") || key == "$defs" || key == "definitions") {
                continue;
            }
            if (key == "anyOf" || key == "oneOf") {
                if (!it->is_array() || it->empty()) {
                    errors->push_back(key + " requires a nonempty array");
                    return;
                }
                size_t matches = 0;
                std::string unsupported_branch;
                for (const auto& branch : *it) {
                    if (branch.is_boolean()) {
                        matches += branch.get<bool>();
                        continue;
                    }
                    if (!branch.is_object()) {
                        errors->push_back("Invalid schema in " + key);
                        return;
                    }
                    std::vector<std::string> branch_errors;
                    bool unknown = false;
                    auto active = ancestors;
                    active.push_back(&schema);
                    validate_json_against_schema(budget, depth + 1, document, value, branch, path,
                                                 &branch_errors, &unknown, false,
                                                 std::move(active));
                    if (budget.exhausted)
                        return;
                    if (unknown) {
                        unsupported_branch = branch_errors.front();
                    } else if (branch_errors.empty()) {
                        ++matches;
                    }
                }
                // One known match proves anyOf, but not exclusivity for oneOf.
                if (!unsupported_branch.empty() && (key == "oneOf" || matches == 0)) {
                    if (unsupported) {
                        *unsupported = true;
                    }
                    errors->push_back(unsupported_branch);
                    return;
                }
                if (matches == 0 || (key == "oneOf" && matches != 1)) {
                    errors->push_back(path + " does not satisfy " + key);
                    return;
                }
            } else if (key == "minLength" || key == "maxLength") {
                if (!value.is_string())
                    continue;
                // JSON strings are valid UTF-8. Count code points, not bytes.
                const auto& text = value.get_ref<const std::string&>();
                const auto length = std::count_if(
                    text.begin(), text.end(), [](unsigned char c) { return (c & 0xc0) != 0x80; });
                const double bound = it->is_number() ? it->get<double>() : -1.0;
                if (!std::isfinite(bound) || bound < 0 || std::trunc(bound) != bound ||
                    (key == "minLength" ? length < bound : length > bound)) {
                    errors->push_back(path + " violates " + key);
                    return;
                }
            }
            // This lightweight validator ignores keywords it does not implement.
        }
    }

    const auto enum_it = schema.find("enum");
    if (enum_it != schema.end() && enum_it->is_array()) {
        bool matched = false;
        for (const auto& enum_value : *enum_it) {
            if (enum_value == value) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            errors->push_back(path + " is not one of the allowed enum values");
            return;
        }
    }

    // Alternative schemas for the same value share a budget, but an independent
    // child value must not spend the next sibling's reference allowance.
    const auto validate_child = [&](const json& child, const json& rule,
                                    const std::string& child_path) {
        ReferenceBudget child_budget;
        validate_json_against_schema(child_budget, depth + 1, document, child, rule, child_path,
                                     errors);
        if (child_budget.exhausted)
            budget.exhausted = true;
    };
    const bool schema_describes_object =
        value.is_object() && (schema.contains("properties") || schema.contains("required") ||
                              (schema.contains("type") && schema["type"].is_string() &&
                               schema["type"].get<std::string>() == "object"));
    if (schema_describes_object) {
        const json properties = schema.contains("properties") && schema["properties"].is_object()
                                    ? schema["properties"]
                                    : json::object();

        const auto required_it = schema.find("required");
        if (required_it != schema.end() && required_it->is_array()) {
            for (const auto& required_name : *required_it) {
                if (!required_name.is_string()) {
                    continue;
                }
                const std::string name = required_name.get<std::string>();
                if (!value.contains(name)) {
                    std::string message = path;
                    message += ".";
                    message += name;
                    message += " is required";
                    errors->push_back(std::move(message));
                }
            }
        }

        for (auto it = properties.begin(); it != properties.end(); ++it) {
            if (value.contains(it.key())) {
                validate_child(value.at(it.key()), it.value(), path + "." + it.key());
                if (budget.exhausted)
                    return;
            }
        }

        const auto additional_it = schema.find("additionalProperties");
        if (additional_it != schema.end() && additional_it->is_boolean() &&
            !additional_it->get<bool>()) {
            for (auto it = value.begin(); it != value.end(); ++it) {
                if (!properties.contains(it.key())) {
                    errors->push_back(path + "." + it.key() + " is not allowed");
                }
            }
        }
    }

    if (value.is_array()) {
        for (const auto* key : {"minItems", "maxItems"}) {
            const auto limit = schema.find(key);
            if (limit == schema.end())
                continue;
            const double bound = limit->is_number() ? limit->get<double>() : -1.0;
            if (!std::isfinite(bound) || bound < 0 || std::trunc(bound) != bound ||
                (std::string_view(key) == "minItems" ? value.size() < bound
                                                     : value.size() > bound)) {
                errors->push_back(path + " violates " + key);
            }
        }
    }
    if (value.is_array() && schema.contains("items")) {
        const json& item_schema = schema["items"];
        for (size_t i = 0; i < value.size(); ++i) {
            validate_child(value[i], item_schema, path + "[" + std::to_string(i) + "]");
            if (budget.exhausted)
                return;
        }
    }
}

// Preserve a complete scalar unless every alternative requires a container.
static bool requires_container(ReferenceBudget& budget, const json& document, const json& start,
                               bool& mixed_enum, std::vector<const json*> ancestors = {}) {
    if (ancestors.size() >= ReferenceBudget::max_depth)
        budget.exhausted = true;
    if (budget.exhausted ||
        std::find(ancestors.begin(), ancestors.end(), &start) != ancestors.end())
        return true;
    ancestors.push_back(&start);
    const auto nested = [&](const json& branch) {
        return requires_container(budget, document, branch, mixed_enum, ancestors);
    };
    const auto roots = root_schemas(budget, document, start);
    for (const auto* part : roots) {
        const auto& schema = *part;
        const auto is_container = [](const json& type) {
            return type == "object" || type == "array";
        };
        const auto type = schema.find("type");
        if (type != schema.end() &&
            (is_container(*type) || (type->is_array() && !type->empty() &&
                                     std::all_of(type->begin(), type->end(), is_container)))) {
            return true;
        }
        const auto constant = schema.find("const");
        if (constant != schema.end() && constant->is_structured())
            return true;
        const auto choices = schema.find("enum");
        if (choices != schema.end() && choices->is_array()) {
            const auto containers =
                std::count_if(choices->begin(), choices->end(),
                              [](const json& choice) { return choice.is_structured(); });
            if (containers > 0) {
                if (static_cast<size_t>(containers) == choices->size())
                    return true;
                mixed_enum = true;
            }
        }
        // Unresolved references retain legacy extraction.
        if (part == roots.back() && schema.contains("$ref")) {
            return true;
        }
        const auto all = schema.find("allOf");
        if (all != schema.end() && all->is_array() &&
            std::any_of(all->begin(), all->end(), nested)) {
            return true;
        }
        for (const auto* key : {"anyOf", "oneOf"}) {
            const auto branches = schema.find(key);
            if (branches == schema.end() || !branches->is_array()) {
                continue;
            }
            bool containers_only = false;
            for (const auto& branch : *branches) {
                if (branch == false) {
                    continue;
                }
                containers_only = nested(branch);
                if (!containers_only) {
                    break;
                }
            }
            if (containers_only) {
                return true;
            }
        }
    }
    return false;
}

static const char* json_root_hint(const json& schema) {
    const auto type_it = schema.find("type");
    if (type_it != schema.end() && type_it->is_string()) {
        const std::string type = type_it->get<std::string>();
        if (type == "array") {
            return "array";
        }
        return type == "object" ? "object" : "value";
    }

    // Without an explicit container type, alternatives can permit scalar answers.
    if (schema.contains("type") || schema.contains("oneOf") || schema.contains("anyOf") ||
        schema.contains("allOf") || schema.contains("enum") || schema.contains("const") ||
        schema.contains("$ref")) {
        return "value";
    }
    if (schema.contains("items") && !schema.contains("properties")) {
        return "array";
    }

    return nullptr;
}

static const char* expected_json_root_name(const char* json_schema) {
    json document;
    if (!json_schema || !parse_json_value(json_schema, &document) || !document.is_object()) {
        return "object";
    }

    ReferenceBudget budget;
    const auto roots = root_schemas(budget, document, document);
    for (const auto* part : roots) {
        // An explicit type anywhere in the reference chain takes precedence over hints.
        const auto type = part->find("type");
        if (type != part->end() && type->is_string())
            return json_root_hint(*part);
    }
    // Use the resolved target for inference. Broken chains retain the original $ref.
    const auto& target = *roots.back();
    const auto* hint = target.is_boolean() ? "value" : json_root_hint(target);
    return hint ? hint : "object";
}

static const char* expected_start_token(const char* root_name) {
    return strcmp(root_name, "array") == 0 ? "[" : "{";
}

static const char* expected_end_token(const char* root_name) {
    return strcmp(root_name, "array") == 0 ? "]" : "}";
}

#if defined(RAC_HAVE_PROTOBUF)
template <typename ProtoMessage>
static rac_result_t copy_serialized_proto(const ProtoMessage& message,
                                          rac_proto_buffer_t* out_result,
                                          const char* message_name) {
    if (!out_result) {
        return RAC_ERROR_NULL_POINTER;
    }
    const size_t size = message.ByteSizeLong();
    if (size > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_ENCODING_ERROR,
                                          "serialized proto exceeds supported size");
    }
    std::vector<uint8_t> bytes(size);
    if (size > 0 && !message.SerializeToArray(bytes.data(), static_cast<int>(bytes.size()))) {
        std::string error = "failed to serialize ";
        error += message_name;
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_ENCODING_ERROR, error.c_str());
    }
    return rac_proto_buffer_copy(bytes.empty() ? nullptr : bytes.data(), bytes.size(), out_result);
}

// idl/structured_output.proto (API-realignment so-p1) deleted the typed
// JSON-Schema-in-protobuf tree (enum JSONSchemaType, messages JSONSchema /
// JSONSchemaProperty) entirely. StructuredOutputOptions.schema is now a
// single JSON Schema STRING (the `schema` arm of the `oneof constraint`),
// so there is no tree left to walk — the caller already holds schema text.
static std::string
json_schema_from_options(const runanywhere::v1::StructuredOutputOptions& options) {
    if (options.has_schema()) {
        return options.schema();
    }
    return {};
}

struct ProtoStructuredOutputConfig {
    rac_structured_output_config_t config = RAC_STRUCTURED_OUTPUT_DEFAULT;
    std::string json_schema;
};

static void refresh_proto_structured_output_config(ProtoStructuredOutputConfig* converted) {
    if (!converted) {
        return;
    }
    converted->config.json_schema =
        converted->json_schema.empty() ? nullptr : converted->json_schema.c_str();
}

static ProtoStructuredOutputConfig
structured_output_config_from_options(const runanywhere::v1::StructuredOutputOptions& options) {
    ProtoStructuredOutputConfig converted;
    converted.json_schema = json_schema_from_options(options);
    // include_schema_in_prompt is `optional` with rac_default "true", and
    // converted.config already carries that default from
    // RAC_STRUCTURED_OUTPUT_DEFAULT. Reading the value unconditionally turned
    // an absent field into RAC_FALSE and threw the default away, which makes
    // rac_structured_output_prepare_prompt hand back the prompt untouched.
    if (options.has_include_schema_in_prompt()) {
        converted.config.include_schema_in_prompt =
            options.include_schema_in_prompt() ? RAC_TRUE : RAC_FALSE;
    }
    refresh_proto_structured_output_config(&converted);
    return converted;
}

static void add_structured_validation_errors_from_json(
    const char* validation_errors_json, runanywhere::v1::StructuredOutputValidation* validation) {
    if (!validation_errors_json || !validation) {
        return;
    }

    json errors = json::parse(validation_errors_json, nullptr, false);
    if (!errors.is_array()) {
        return;
    }
    for (const auto& error : errors) {
        if (error.is_string()) {
            validation->add_validation_errors(error.get<std::string>());
        }
    }
}

static void
fill_structured_validation_proto(const rac_structured_output_parse_result_t& parsed,
                                 runanywhere::v1::StructuredOutputValidation* validation) {
    validation->set_is_valid(parsed.is_valid == RAC_TRUE);
    validation->set_contains_json(parsed.contains_json == RAC_TRUE);
    if (parsed.error_message && parsed.error_message[0] != '\0') {
        const rac_result_t vrc = parsed.error_code != 0
                                     ? static_cast<rac_result_t>(parsed.error_code)
                                     : RAC_ERROR_VALIDATION_FAILED;
        rac::foundation::populate_sdk_error(validation->mutable_error(), vrc);
        validation->mutable_error()->set_message(parsed.error_message);
    }
    if (parsed.raw_text) {
        validation->set_raw_output(parsed.raw_text);
    }
    if (parsed.parsed_json) {
        validation->set_extracted_json(parsed.parsed_json);
    }
    add_structured_validation_errors_from_json(parsed.validation_errors_json, validation);
    validation->set_validation_time_ms(0);
}

#endif  // RAC_HAVE_PROTOBUF

// =============================================================================
// FIND MATCHING BRACE - Ported from Swift lines 179-212
// =============================================================================

extern "C" rac_bool_t rac_structured_output_find_matching_brace(const char* text, size_t start_pos,
                                                                size_t* out_end_pos) {
    if (!text || !out_end_pos) {
        return RAC_FALSE;
    }

    size_t len = strlen(text);
    if (start_pos >= len || text[start_pos] != '{') {
        return RAC_FALSE;
    }

    int depth = 0;
    bool in_string = false;
    bool escaped = false;

    for (size_t i = start_pos; i < len; i++) {
        char ch = text[i];

        if (escaped) {
            escaped = false;
            continue;
        }

        if (ch == '\\') {
            escaped = true;
            continue;
        }

        if (ch == '"' && !escaped) {
            in_string = !in_string;
            continue;
        }

        if (!in_string) {
            if (ch == '{') {
                depth++;
            } else if (ch == '}') {
                depth--;
                if (depth == 0) {
                    *out_end_pos = i;
                    return RAC_TRUE;
                }
            }
        }
    }

    return RAC_FALSE;
}

// =============================================================================
// FIND MATCHING BRACKET - Ported from Swift lines 215-248
// =============================================================================

extern "C" rac_bool_t rac_structured_output_find_matching_bracket(const char* text,
                                                                  size_t start_pos,
                                                                  size_t* out_end_pos) {
    if (!text || !out_end_pos) {
        return RAC_FALSE;
    }

    size_t len = strlen(text);
    if (start_pos >= len || text[start_pos] != '[') {
        return RAC_FALSE;
    }

    int depth = 0;
    bool in_string = false;
    bool escaped = false;

    for (size_t i = start_pos; i < len; i++) {
        char ch = text[i];

        if (escaped) {
            escaped = false;
            continue;
        }

        if (ch == '\\') {
            escaped = true;
            continue;
        }

        if (ch == '"' && !escaped) {
            in_string = !in_string;
            continue;
        }

        if (!in_string) {
            if (ch == '[') {
                depth++;
            } else if (ch == ']') {
                depth--;
                if (depth == 0) {
                    *out_end_pos = i;
                    return RAC_TRUE;
                }
            }
        }
    }

    return RAC_FALSE;
}

// =============================================================================
// FIND COMPLETE JSON - Ported from Swift lines 135-176
// =============================================================================

extern "C" rac_bool_t rac_structured_output_find_complete_json(const char* text, size_t* out_start,
                                                               size_t* out_end) {
    if (!text || !out_start || !out_end) {
        return RAC_FALSE;
    }

    size_t len = strlen(text);
    if (len == 0) {
        return RAC_FALSE;
    }

    // Scan left-to-right so arrays containing objects are returned as the
    // complete top-level JSON value instead of the first nested object.
    for (size_t i = 0; i < len; i++) {
        size_t end_pos = 0;
        if (text[i] == '{' && rac_structured_output_find_matching_brace(text, i, &end_pos) != 0) {
            *out_start = i;
            *out_end = end_pos + 1;  // Exclusive end
            return RAC_TRUE;
        }
        if (text[i] == '[' && rac_structured_output_find_matching_bracket(text, i, &end_pos) != 0) {
            *out_start = i;
            *out_end = end_pos + 1;  // Exclusive end
            return RAC_TRUE;
        }
    }

    return RAC_FALSE;
}

// =============================================================================
// EXTRACT JSON - Ported from Swift lines 102-132
// =============================================================================

static rac_result_t extract_json(const char* text, char** out_json, size_t* out_length,
                                 bool allow_scalar) {
    if (!text || !out_json) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // Trim whitespace
    size_t trim_start, trim_end;
    trim_whitespace(text, &trim_start, &trim_end);

    if (trim_start >= trim_end) {
        RAC_LOG_ERROR("StructuredOutput", "Empty text provided");
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    size_t trimmed_len = trim_end - trim_start;
    const char* trimmed = text + trim_start;

    // Scalars must fill the entire response. Check before scanning for containers
    // so a string such as "text {}" is preserved instead of extracting its braces.
    if (allow_scalar && *trimmed != '{' && *trimmed != '[' &&
        json::accept(trimmed, trimmed + trimmed_len)) {
        *out_json = dup_owned_string(std::string(trimmed, trimmed_len));
        if (!*out_json) {
            return RAC_ERROR_OUT_OF_MEMORY;
        }
        if (out_length) {
            *out_length = trimmed_len;
        }
        return RAC_SUCCESS;
    }

    bool saw_candidate = false;
    for (size_t i = 0; i < trimmed_len; ++i) {
        size_t candidate_end = 0;
        if (trimmed[i] == '{') {
            if (rac_structured_output_find_matching_brace(trimmed, i, &candidate_end) == 0) {
                continue;
            }
        } else if (trimmed[i] == '[') {
            if (rac_structured_output_find_matching_bracket(trimmed, i, &candidate_end) == 0) {
                continue;
            }
        } else {
            continue;
        }

        saw_candidate = true;
        const size_t json_len = candidate_end - i + 1;
        std::string candidate(trimmed + i, json_len);
        json parsed = json::parse(candidate, nullptr, false);
        if (parsed.is_discarded()) {
            continue;
        }

        char* result = static_cast<char*>(malloc(json_len + 1));
        if (!result) {
            return RAC_ERROR_OUT_OF_MEMORY;
        }
        memcpy(result, candidate.c_str(), json_len + 1);
        *out_json = result;
        if (out_length) {
            *out_length = json_len;
        }
        return RAC_SUCCESS;
    }

    RAC_LOG_DEBUG("StructuredOutput", saw_candidate ? "JSON candidate failed to parse"
                                                    : "No valid JSON found in the response");
    return RAC_ERROR_INVALID_FORMAT;
}

extern "C" rac_result_t rac_structured_output_extract_json(const char* text, char** out_json,
                                                           size_t* out_length) {
    return extract_json(text, out_json, out_length, true);
}

// =============================================================================
// GET SYSTEM PROMPT - Ported from Swift lines 10-30
// =============================================================================

// Small base models (e.g. SmolLM2-360M)
// cannot reliably produce structured JSON from a free-form prompt because
// they have not been instruction-tuned on the "schema → JSON" task.
// The system prompt below is hardened with an explicit start-token cue
// ("Your reply must begin with %s ...") so the model is more likely to
// emit JSON on the very first token instead of echoing the prompt.
// On the ordinary LLM generate path with the llama.cpp backend, schema-derived
// GBNF grammar is also piped through to the sampler when constrained decoding
// is enabled.

extern "C" rac_result_t rac_structured_output_get_system_prompt(const char* json_schema,
                                                                char** out_prompt) {
    if (!out_prompt) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    const char* schema = json_schema ? json_schema : "{}";
    const char* root_name = expected_json_root_name(schema);
    if (strcmp(root_name, "value") == 0) {
        *out_prompt = dup_owned_string(
            std::string("Output only a valid JSON value matching this schema:\n") + schema);
        return *out_prompt ? RAC_SUCCESS : RAC_ERROR_OUT_OF_MEMORY;
    }
    const char* start_token = expected_start_token(root_name);
    const char* end_token = expected_end_token(root_name);

    // Build the system prompt - matches Swift getSystemPrompt(for:)
    //
    // The leading "Your reply MUST begin with %s" line was
    // added to give base models (SmolLM2/TinyLlama family) a stronger
    // first-token cue. Without grammar-constrained decoding this is the
    // best heuristic nudge available.
    const char* format =
        "You are a JSON generator that outputs ONLY valid JSON without any additional text.\n"
        "Your reply MUST begin with the character %s and nothing else — no greeting, no\n"
        "restatement of the user prompt, no explanation.\n"
        "\n"
        "CRITICAL RULES:\n"
        "1. Your entire response must be valid JSON that can be parsed\n"
        "2. Output a JSON %s\n"
        "3. Start with %s and end with %s\n"
        "4. No text before the opening JSON token\n"
        "5. No text after the closing JSON token\n"
        "6. Follow the provided schema exactly\n"
        "7. Include all required fields\n"
        "8. Use proper JSON syntax (quotes, commas, etc.)\n"
        "\n"
        "Expected JSON Schema:\n"
        "%s\n"
        "\n"
        "Remember: Output ONLY the JSON %s, nothing else.";

    size_t needed = snprintf(nullptr, 0, format, start_token, root_name, start_token, end_token,
                             schema, root_name) +
                    1;
    char* result = static_cast<char*>(malloc(needed));
    if (!result) {
        return RAC_ERROR_OUT_OF_MEMORY;
    }

    snprintf(result, needed, format, start_token, root_name, start_token, end_token, schema,
             root_name);
    *out_prompt = result;

    return RAC_SUCCESS;
}

// =============================================================================
// PREPARE PROMPT - Ported from Swift lines 43-82
// =============================================================================

extern "C" rac_result_t rac_structured_output_prepare_prompt(
    const char* original_prompt, const rac_structured_output_config_t* config, char** out_prompt) {
    if (!original_prompt || !out_prompt) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // If no config or schema not included in prompt, return original
    if (config == nullptr || config->include_schema_in_prompt == 0) {
        size_t len = strlen(original_prompt);
        char* result = static_cast<char*>(malloc(len + 1));
        if (!result) {
            return RAC_ERROR_OUT_OF_MEMORY;
        }
        memcpy(result, original_prompt, len + 1);
        *out_prompt = result;
        return RAC_SUCCESS;
    }

    const char* schema = config->json_schema ? config->json_schema : "{}";
    const char* root_name = expected_json_root_name(schema);
    if (strcmp(root_name, "value") == 0) {
        *out_prompt =
            dup_owned_string(std::string(original_prompt) + "\n\n" +
                             "Output only a valid JSON value matching this schema:\n" + schema);
        return *out_prompt ? RAC_SUCCESS : RAC_ERROR_OUT_OF_MEMORY;
    }
    const char* start_token = expected_start_token(root_name);
    const char* end_token = expected_end_token(root_name);

    // Build structured output instructions - matches Swift preparePrompt()
    const char* format =
        "System: You are a JSON generator. You must output only valid JSON.\n"
        "\n"
        "%s\n"
        "\n"
        "CRITICAL INSTRUCTION: You MUST respond with ONLY a valid JSON %s. No other text is "
        "allowed.\n"
        "\n"
        "JSON Schema:\n"
        "%s\n"
        "\n"
        "RULES:\n"
        "1. Start your response with %s and end with %s\n"
        "2. Include NO text before the opening JSON token\n"
        "3. Include NO text after the closing JSON token\n"
        "4. Follow the schema exactly\n"
        "5. All required fields must be present\n"
        "6. Use exact field names from the schema\n"
        "7. Ensure proper JSON syntax (quotes, commas, etc.)\n"
        "\n"
        "IMPORTANT: Your entire response must be valid JSON that can be parsed. Do not include any "
        "explanations, comments, or additional text.\n"
        "\n"
        "Remember: Output ONLY the JSON %s, nothing else.";

    size_t needed = snprintf(nullptr, 0, format, original_prompt, root_name, schema, start_token,
                             end_token, root_name) +
                    1;
    char* result = static_cast<char*>(malloc(needed));
    if (!result) {
        return RAC_ERROR_OUT_OF_MEMORY;
    }

    snprintf(result, needed, format, original_prompt, root_name, schema, start_token, end_token,
             root_name);
    *out_prompt = result;

    return RAC_SUCCESS;
}

// =============================================================================
// VALIDATE STRUCTURED OUTPUT - Ported from Swift lines 264-282
// =============================================================================

static void init_parse_result(rac_structured_output_parse_result_t* result) {
    result->is_valid = RAC_FALSE;
    result->contains_json = RAC_FALSE;
    result->parsed_json = nullptr;
    result->raw_text = nullptr;
    result->error_message = nullptr;
    result->validation_errors_json = nullptr;
    result->error_code = RAC_SUCCESS;
}

static bool text_contains_json_marker(const char* text) {
    return text != nullptr && (strchr(text, '{') != nullptr || strchr(text, '[') != nullptr);
}

static rac_result_t set_parse_errors(rac_structured_output_parse_result_t* out_result,
                                     const std::vector<std::string>& errors,
                                     rac_result_t error_code) {
    out_result->validation_errors_json = dup_owned_string(validation_errors_to_json(errors));
    if (!out_result->validation_errors_json) {
        rac_structured_output_parse_result_free(out_result);
        return RAC_ERROR_OUT_OF_MEMORY;
    }

    if (!errors.empty()) {
        out_result->error_message = dup_owned_string(errors.front());
        if (!out_result->error_message) {
            rac_structured_output_parse_result_free(out_result);
            return RAC_ERROR_OUT_OF_MEMORY;
        }
    }

    out_result->error_code = error_code;
    return RAC_SUCCESS;
}

extern "C" rac_result_t
rac_structured_output_parse(const char* text, const rac_structured_output_config_t* config,
                            rac_structured_output_parse_result_t* out_result) {
    if (!text || !out_result) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    init_parse_result(out_result);
    out_result->contains_json = text_contains_json_marker(text) ? RAC_TRUE : RAC_FALSE;
    out_result->raw_text = dup_owned_string(text);
    if (!out_result->raw_text) {
        return RAC_ERROR_OUT_OF_MEMORY;
    }

    std::vector<std::string> errors;
    json schema;
    if (config && config->json_schema && *config->json_schema &&
        (!parse_json_value(config->json_schema, &schema) || !schema.is_object())) {
        errors.emplace_back("JSON schema is invalid");
    }
    ReferenceBudget budget;
    bool mixed_enum = false;
    const bool container = requires_container(budget, schema, schema, mixed_enum);
    constexpr auto limit_error = "JSON schema reference expansion limit exceeded";
    if (budget.exhausted) {
        errors.emplace_back(limit_error);
        return set_parse_errors(out_result, errors, RAC_ERROR_VALIDATION_FAILED);
    }
    char* extracted = nullptr;
    const rac_result_t extract_result = extract_json(text, &extracted, nullptr, !container);
    if (extract_result != RAC_SUCCESS || !extracted) {
        errors.emplace_back(out_result->contains_json == RAC_TRUE
                                ? "JSON candidate failed to parse"
                                : "No valid JSON found in the response");
        out_result->is_valid = RAC_FALSE;
        return set_parse_errors(out_result, errors, RAC_ERROR_INVALID_FORMAT);
    }

    out_result->contains_json = RAC_TRUE;
    json parsed;
    if (!parse_json_value(extracted, &parsed)) {
        free(extracted);
        errors.emplace_back("Extracted JSON failed to parse");
        out_result->is_valid = RAC_FALSE;
        return set_parse_errors(out_result, errors, RAC_ERROR_INVALID_FORMAT);
    }
    free(extracted);

    if (schema.is_object()) {
        validate_json_against_schema(budget, 0, schema, parsed, schema, "$", &errors);
        // Keep a matching string intact. Only replace it with an embedded
        // container if that candidate satisfies the entire schema.
        if (mixed_enum && parsed.is_string() && !errors.empty() && !budget.exhausted) {
            char* candidate = nullptr;
            const auto rc = extract_json(text, &candidate, nullptr, false);
            if (rc == RAC_ERROR_OUT_OF_MEMORY) {
                rac_structured_output_parse_result_free(out_result);
                return rc;
            }
            json fallback;
            const bool found = rc == RAC_SUCCESS && parse_json_value(candidate, &fallback);
            free(candidate);
            if (found) {
                std::vector<std::string> retry_errors;
                validate_json_against_schema(budget, 0, schema, fallback, schema, "$",
                                             &retry_errors);
                if (retry_errors.empty() && !budget.exhausted) {
                    parsed = std::move(fallback);
                    errors.clear();
                }
            }
        }
        if (budget.exhausted)
            errors.emplace_back(limit_error);
    }

    out_result->parsed_json = dup_owned_string(parsed.dump());
    if (!out_result->parsed_json) {
        rac_structured_output_parse_result_free(out_result);
        return RAC_ERROR_OUT_OF_MEMORY;
    }

    out_result->is_valid = errors.empty() ? RAC_TRUE : RAC_FALSE;
    return set_parse_errors(out_result, errors,
                            errors.empty() ? RAC_SUCCESS : RAC_ERROR_VALIDATION_FAILED);
}

extern "C" rac_result_t rac_structured_output_parse_proto(const uint8_t* request_proto_bytes,
                                                          size_t request_proto_size,
                                                          rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_NULL_POINTER;
    }
#if !defined(RAC_HAVE_PROTOBUF)
    (void)request_proto_bytes;
    (void)request_proto_size;
    return rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                      "protobuf support is not available");
#else
    rac_result_t validation = rac_proto_bytes_validate(request_proto_bytes, request_proto_size);
    if (validation != RAC_SUCCESS) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "StructuredOutputParseRequest bytes are invalid");
    }

    runanywhere::v1::StructuredOutputParseRequest request;
    if (!request.ParseFromArray(
            rac_proto_bytes_data_or_empty(request_proto_bytes, request_proto_size),
            static_cast<int>(request_proto_size))) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "failed to parse StructuredOutputParseRequest");
    }
    if (request.text().empty()) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_ARGUMENT,
                                          "StructuredOutputParseRequest.text is required");
    }

    ProtoStructuredOutputConfig converted;
    if (request.has_options()) {
        converted = structured_output_config_from_options(request.options());
        refresh_proto_structured_output_config(&converted);
    }

    rac_structured_output_parse_result_t parsed{};
    rac_result_t rc = rac_structured_output_parse(
        request.text().c_str(), converted.config.json_schema ? &converted.config : nullptr,
        &parsed);
    // Treat ordinary invalid output (INVALID_FORMAT/VALIDATION_FAILED) as a
    // typed StructuredOutputResult payload — the proto envelope exists to
    // carry those failures via validation.is_valid/error_code. Reserve
    // rac_proto_buffer_set_error for malformed request bytes, null pointers,
    // missing lifecycle model, serialization failure, or allocation errors.
    if (rc != RAC_SUCCESS && rc != RAC_ERROR_INVALID_FORMAT && rc != RAC_ERROR_VALIDATION_FAILED) {
        rac_structured_output_parse_result_free(&parsed);
        return rac_proto_buffer_set_error(out_result, rc, rac_error_message(rc));
    }

    runanywhere::v1::StructuredOutputResult result;
    if (parsed.parsed_json) {
        result.set_json(parsed.parsed_json);
    }
    fill_structured_validation_proto(parsed, result.mutable_validation());
    if (parsed.raw_text) {
        result.set_raw_text(parsed.raw_text);
    }
    if (parsed.error_code != 0) {
        rac::foundation::populate_sdk_error(result.mutable_error(),
                                            static_cast<rac_result_t>(parsed.error_code));
        if (parsed.error_message && parsed.error_message[0] != '\0') {
            result.mutable_error()->set_message(parsed.error_message);
        }
    }
    rac_structured_output_parse_result_free(&parsed);

    return copy_serialized_proto(result, out_result, "StructuredOutputResult");
#endif
}

// idl/structured_output.proto (API-realignment so-p2) deleted
// StructuredOutputRequest, StructuredOutputValidationRequest,
// StructuredOutputStreamEventKind and StructuredOutputStreamEvent outright.
// The proto's own file header now states the contract explicitly: structured
// GENERATION is LLMGenerationOptions.structured_output on the ordinary LLM
// request (rac_llm_generate_proto / rac_llm_generate_stream_proto in
// llm_module.cpp); this file keeps only the extract / validate /
// prepare-prompt surface over StructuredOutputParseRequest. There is no
// longer an input message for a standalone structured-output generate call,
// so both ABIs report the typed removal instead of silently no-op'ing.
extern "C" rac_result_t rac_structured_output_generate_proto(const uint8_t* request_proto_bytes,
                                                             size_t request_proto_size,
                                                             rac_proto_buffer_t* out_result) {
    (void)request_proto_bytes;
    (void)request_proto_size;
    if (!out_result) {
        return RAC_ERROR_NULL_POINTER;
    }
    return rac_proto_buffer_set_error(
        out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
        "StructuredOutputRequest was removed; use rac_llm_generate_proto with "
        "LLMGenerationOptions.structured_output set instead");
}

extern "C" rac_result_t
rac_structured_output_generate_stream_proto(const uint8_t* request_proto_bytes,
                                            size_t request_proto_size,
                                            rac_proto_bytes_callback_fn callback, void* user_data) {
    (void)request_proto_bytes;
    (void)request_proto_size;
    (void)callback;
    (void)user_data;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
}

// idl/structured_output.proto (API-realignment so-p2) deleted the dedicated
// StructuredOutputRequest message; StructuredOutputParseRequest (request_id,
// text, options, metadata) is now the sole request envelope shared by parse/
// validate/prepare-prompt. `text` plays the role the old `prompt` field did.
extern "C" rac_result_t rac_structured_output_prepare_prompt_proto(
    const uint8_t* request_proto_bytes, size_t request_proto_size, rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_NULL_POINTER;
    }
#if !defined(RAC_HAVE_PROTOBUF)
    (void)request_proto_bytes;
    (void)request_proto_size;
    return rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                      "protobuf support is not available");
#else
    rac_result_t validation = rac_proto_bytes_validate(request_proto_bytes, request_proto_size);
    if (validation != RAC_SUCCESS) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "StructuredOutputParseRequest bytes are invalid");
    }

    runanywhere::v1::StructuredOutputParseRequest request;
    if (!request.ParseFromArray(
            rac_proto_bytes_data_or_empty(request_proto_bytes, request_proto_size),
            static_cast<int>(request_proto_size))) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "failed to parse StructuredOutputParseRequest");
    }

    ProtoStructuredOutputConfig converted;
    bool has_options = false;
    if (request.has_options()) {
        has_options = true;
        converted = structured_output_config_from_options(request.options());
        refresh_proto_structured_output_config(&converted);
    }

    char* prepared_prompt = nullptr;
    const rac_result_t prepare_rc = rac_structured_output_prepare_prompt(
        request.text().c_str(), has_options ? &converted.config : nullptr, &prepared_prompt);

    runanywhere::v1::StructuredOutputPromptResult result;
    if (prepare_rc != RAC_SUCCESS) {
        rac::foundation::populate_sdk_error(result.mutable_error(), prepare_rc);
        free(prepared_prompt);
        return copy_serialized_proto(result, out_result, "StructuredOutputPromptResult");
    }

    result.set_prepared_prompt(prepared_prompt ? prepared_prompt : "");
    if (converted.config.json_schema) {
        result.set_json_schema(converted.config.json_schema);
        char* system_prompt = nullptr;
        const rac_result_t system_rc =
            rac_structured_output_get_system_prompt(converted.config.json_schema, &system_prompt);
        if (system_rc == RAC_SUCCESS && system_prompt) {
            result.set_system_prompt(system_prompt);
        }
        free(system_prompt);
    }
    if (has_options) {
        const auto& options = request.options();
        if (options.has_regex() && !options.regex().empty()) {
            result.set_regex_pattern(options.regex());
        }
        if (options.has_grammar() && !options.grammar().empty()) {
            result.set_grammar(options.grammar());
        } else if (options.has_schema() && !options.schema().empty() &&
                   options.mode() != runanywhere::v1::STRUCTURED_OUTPUT_MODE_VALIDATION_ONLY) {
            std::string gbnf;
            std::string err;
            if (!rac::llm::json_schema_to_gbnf(options.schema(), &gbnf, &err)) {
                result.Clear();
                rac::foundation::populate_sdk_error(result.mutable_error(),
                                                    RAC_ERROR_INVALID_ARGUMENT);
                result.mutable_error()->set_message(err);
                free(prepared_prompt);
                return copy_serialized_proto(result, out_result, "StructuredOutputPromptResult");
            }
            if (!gbnf.empty()) {
                result.set_grammar(gbnf);
            }
        }
    }

    free(prepared_prompt);
    return copy_serialized_proto(result, out_result, "StructuredOutputPromptResult");
#endif
}

extern "C" rac_result_t rac_structured_output_validate_proto(const uint8_t* request_proto_bytes,
                                                             size_t request_proto_size,
                                                             rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_NULL_POINTER;
    }
#if !defined(RAC_HAVE_PROTOBUF)
    (void)request_proto_bytes;
    (void)request_proto_size;
    return rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                      "protobuf support is not available");
#else
    rac_result_t validation = rac_proto_bytes_validate(request_proto_bytes, request_proto_size);
    if (validation != RAC_SUCCESS) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "StructuredOutputParseRequest bytes are invalid");
    }

    runanywhere::v1::StructuredOutputParseRequest request;
    if (!request.ParseFromArray(
            rac_proto_bytes_data_or_empty(request_proto_bytes, request_proto_size),
            static_cast<int>(request_proto_size))) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "failed to parse StructuredOutputParseRequest");
    }

    ProtoStructuredOutputConfig converted;
    if (request.has_options()) {
        converted = structured_output_config_from_options(request.options());
        refresh_proto_structured_output_config(&converted);
    }

    rac_structured_output_parse_result_t parsed{};
    const rac_result_t rc = rac_structured_output_parse(
        request.text().c_str(), converted.config.json_schema ? &converted.config : nullptr,
        &parsed);
    // Validation failures are an expected proto outcome — serialize the
    // populated StructuredOutputValidation. Only ABI/IO failures escape as
    // typed transport errors.
    if (rc != RAC_SUCCESS && rc != RAC_ERROR_INVALID_FORMAT && rc != RAC_ERROR_VALIDATION_FAILED) {
        rac_structured_output_parse_result_free(&parsed);
        return rac_proto_buffer_set_error(out_result, rc, rac_error_message(rc));
    }

    runanywhere::v1::StructuredOutputValidation result;
    fill_structured_validation_proto(parsed, &result);
    rac_structured_output_parse_result_free(&parsed);
    return copy_serialized_proto(result, out_result, "StructuredOutputValidation");
#endif
}

extern "C" rac_result_t
rac_structured_output_validate(const char* text, const rac_structured_output_config_t* config,
                               rac_structured_output_validation_t* out_validation) {
    if (!text || !out_validation) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // Initialize output
    out_validation->is_valid = RAC_FALSE;
    out_validation->error_message = nullptr;
    out_validation->extracted_json = nullptr;

    rac_structured_output_parse_result_t parsed{};
    const rac_result_t result = rac_structured_output_parse(text, config, &parsed);
    if (result != RAC_SUCCESS) {
        return result;
    }

    out_validation->is_valid = parsed.is_valid;
    if (parsed.parsed_json) {
        out_validation->extracted_json = dup_owned_string(parsed.parsed_json);
        if (!out_validation->extracted_json) {
            rac_structured_output_parse_result_free(&parsed);
            return RAC_ERROR_OUT_OF_MEMORY;
        }
    }
    if (parsed.error_message) {
        out_validation->error_message = dup_owned_string(parsed.error_message);
        if (!out_validation->error_message) {
            rac_structured_output_validation_free(out_validation);
            rac_structured_output_parse_result_free(&parsed);
            return RAC_ERROR_OUT_OF_MEMORY;
        }
    }

    rac_structured_output_parse_result_free(&parsed);
    return RAC_SUCCESS;  // Function succeeded, validation just returned false
}

// =============================================================================
// MEMORY MANAGEMENT
// =============================================================================

extern "C" void
rac_structured_output_validation_free(rac_structured_output_validation_t* validation) {
    if (!validation) {
        return;
    }

    if (validation->extracted_json) {
        free(validation->extracted_json);
        validation->extracted_json = nullptr;
    }

    if (validation->error_message) {
        free(const_cast<char*>(validation->error_message));
    }
    validation->error_message = nullptr;
    validation->is_valid = RAC_FALSE;
}

extern "C" void
rac_structured_output_parse_result_free(rac_structured_output_parse_result_t* result) {
    if (!result) {
        return;
    }

    if (result->parsed_json) {
        free(result->parsed_json);
        result->parsed_json = nullptr;
    }
    if (result->raw_text) {
        free(result->raw_text);
        result->raw_text = nullptr;
    }
    if (result->error_message) {
        free(result->error_message);
        result->error_message = nullptr;
    }
    if (result->validation_errors_json) {
        free(result->validation_errors_json);
        result->validation_errors_json = nullptr;
    }

    result->is_valid = RAC_FALSE;
    result->contains_json = RAC_FALSE;
    result->error_code = RAC_SUCCESS;
}

/**
 * @file test_structured_output.cpp
 * @brief Focused tests for centralized structured-output helpers.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "rac/core/rac_error.h"
#include "rac/features/llm/rac_llm_structured_output.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "structured_output.pb.h"
#endif

namespace {

#define ASSERT_TRUE(cond)                                                                 \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "ASSERT FAIL @ %s:%d: " #cond "\n", __FILE__, __LINE__); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

#define ASSERT_EQ_INT(a, b)                                                             \
    do {                                                                                \
        if ((a) != (b)) {                                                               \
            std::fprintf(stderr, "ASSERT FAIL @ %s:%d: %d != %d\n", __FILE__, __LINE__, \
                         static_cast<int>(a), static_cast<int>(b));                     \
            return 1;                                                                   \
        }                                                                               \
    } while (0)

#define ASSERT_EQ_STR(actual, expected)                                                           \
    do {                                                                                          \
        if (std::strcmp((actual), (expected)) != 0) {                                             \
            std::fprintf(stderr, "ASSERT FAIL @ %s:%d\n  expected: \"%s\"\n  actual:   \"%s\"\n", \
                         __FILE__, __LINE__, (expected), (actual));                               \
            return 1;                                                                             \
        }                                                                                         \
    } while (0)

#define ASSERT_SUBSTR(haystack, needle)                                                         \
    do {                                                                                        \
        if (std::strstr((haystack), (needle)) == nullptr) {                                     \
            std::fprintf(stderr, "ASSERT FAIL @ %s:%d: '%s' not found in '%.200s'\n", __FILE__, \
                         __LINE__, (needle), (haystack));                                       \
            return 1;                                                                           \
        }                                                                                       \
    } while (0)

#if defined(RAC_HAVE_PROTOBUF)
int test_parse_proto_uses_generated_contract() {
    runanywhere::v1::StructuredOutputParseRequest request;
    request.set_text(R"(answer {"status":"ok","count":2})");
    // StructuredOutputOptions.schema is now the `schema` arm of a `oneof
    // constraint` (a plain JSON Schema string) — the typed JSONSchema tree
    // and its json_schema setter were deleted (idl/structured_output.proto).
    request.mutable_options()->set_schema(
        "{\"type\":\"object\",\"required\":[\"status\"],\"properties\":{"
        "\"status\":{\"type\":\"string\"},\"count\":{\"type\":\"integer\"}},"
        "\"additionalProperties\":false}");

    std::string bytes;
    ASSERT_TRUE(request.SerializeToString(&bytes));

    rac_proto_buffer_t result_bytes{};
    rac_proto_buffer_init(&result_bytes);
    rac_result_t rc = rac_structured_output_parse_proto(
        reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &result_bytes);
    ASSERT_EQ_INT(rc, RAC_SUCCESS);
    ASSERT_EQ_INT(result_bytes.status, RAC_SUCCESS);
    ASSERT_TRUE(result_bytes.data != nullptr);

    runanywhere::v1::StructuredOutputResult result;
    ASSERT_TRUE(result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
    ASSERT_TRUE(result.has_validation());
    ASSERT_EQ_INT(result.validation().is_valid(), true);
    ASSERT_EQ_INT(result.validation().contains_json(), true);
    // StructuredOutputResult.parsed_json was renamed to json (idl/structured_output.proto).
    ASSERT_SUBSTR(result.json().c_str(), "\"status\":\"ok\"");
    ASSERT_EQ_INT(result.validation().validation_errors_size(), 0);

    rac_proto_buffer_free(&result_bytes);

    request.set_text(R"(ignore {not json} then {"status":"ok","count":2})");
    bytes.clear();
    ASSERT_TRUE(request.SerializeToString(&bytes));
    rac_proto_buffer_init(&result_bytes);
    rc = rac_structured_output_parse_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                           bytes.size(), &result_bytes);
    ASSERT_EQ_INT(rc, RAC_SUCCESS);
    ASSERT_EQ_INT(result_bytes.status, RAC_SUCCESS);
    result.Clear();
    ASSERT_TRUE(result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
    ASSERT_EQ_INT(result.validation().is_valid(), true);
    ASSERT_SUBSTR(result.json().c_str(), "\"status\":\"ok\"");
    rac_proto_buffer_free(&result_bytes);

    request.set_text(R"({"count":"two","extra":true})");
    bytes.clear();
    ASSERT_TRUE(request.SerializeToString(&bytes));
    rac_proto_buffer_init(&result_bytes);
    rc = rac_structured_output_parse_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                           bytes.size(), &result_bytes);
    ASSERT_EQ_INT(rc, RAC_SUCCESS);
    ASSERT_EQ_INT(result_bytes.status, RAC_SUCCESS);
    result.Clear();
    ASSERT_TRUE(result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
    ASSERT_EQ_INT(result.validation().is_valid(), false);
    ASSERT_EQ_INT(result.validation().validation_errors_size(), 3);
    std::string validation_errors;
    for (const auto& error : result.validation().validation_errors()) {
        validation_errors += error;
        validation_errors += '\n';
    }
    ASSERT_SUBSTR(validation_errors.c_str(), "$.status is required");
    ASSERT_SUBSTR(validation_errors.c_str(), "$.count must be integer");
    ASSERT_SUBSTR(validation_errors.c_str(), "$.extra is not allowed");
    rac_proto_buffer_free(&result_bytes);
    return 0;
}

int test_parse_proto_extracts_array_with_brace_in_string() {
    runanywhere::v1::StructuredOutputParseRequest request;
    request.set_text(R"(answer [{"text":"brace } inside"}])");

    std::string bytes;
    ASSERT_TRUE(request.SerializeToString(&bytes));

    rac_proto_buffer_t result_bytes{};
    rac_proto_buffer_init(&result_bytes);
    const rac_result_t rc = rac_structured_output_parse_proto(
        reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &result_bytes);
    ASSERT_EQ_INT(rc, RAC_SUCCESS);
    ASSERT_EQ_INT(result_bytes.status, RAC_SUCCESS);

    runanywhere::v1::StructuredOutputResult result;
    ASSERT_TRUE(result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
    ASSERT_EQ_INT(result.validation().is_valid(), true);
    ASSERT_EQ_INT(result.validation().contains_json(), true);
    ASSERT_EQ_STR(result.json().c_str(), "[{\"text\":\"brace } inside\"}]");

    rac_proto_buffer_free(&result_bytes);
    return 0;
}

int test_prepare_prompt_proto_uses_generated_contract() {
    // StructuredOutputRequest was deleted outright (idl/structured_output.proto,
    // API-realignment so-p2): StructuredOutputParseRequest (request_id, text,
    // options, metadata) is now the sole request envelope shared by
    // parse/validate/prepare-prompt; `text` plays the role the old `prompt`
    // field did.
    runanywhere::v1::StructuredOutputParseRequest request;
    request.set_text("Return a status");
    auto* options = request.mutable_options();
    options->set_include_schema_in_prompt(true);
    // StructuredOutputOptions.schema is now the `schema` arm of a `oneof
    // constraint` (json_schema setter deleted along with the typed tree).
    options->set_schema(
        "{\"type\":\"object\",\"required\":[\"status\"],"
        "\"properties\":{\"status\":{\"type\":\"string\"}}}");

    std::string bytes;
    ASSERT_TRUE(request.SerializeToString(&bytes));

    rac_proto_buffer_t result_bytes{};
    rac_proto_buffer_init(&result_bytes);
    const rac_result_t rc = rac_structured_output_prepare_prompt_proto(
        reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &result_bytes);
    ASSERT_EQ_INT(rc, RAC_SUCCESS);
    ASSERT_EQ_INT(result_bytes.status, RAC_SUCCESS);
    ASSERT_TRUE(result_bytes.data != nullptr);

    runanywhere::v1::StructuredOutputPromptResult result;
    ASSERT_TRUE(result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
    ASSERT_EQ_INT(result.error().c_abi_code(), RAC_SUCCESS);
    ASSERT_SUBSTR(result.prepared_prompt().c_str(), "Return a status");
    ASSERT_SUBSTR(result.prepared_prompt().c_str(), "\"status\"");
    ASSERT_TRUE(result.has_system_prompt());
    ASSERT_SUBSTR(result.system_prompt().c_str(), "outputs ONLY valid JSON");
    ASSERT_TRUE(result.has_json_schema());
    ASSERT_SUBSTR(result.json_schema().c_str(), "\"type\":\"object\"");

    rac_proto_buffer_free(&result_bytes);
    return 0;
}

int test_prepare_prompt_proto_defaults_schema_into_prompt() {
    // include_schema_in_prompt is `optional bool` with rac_default "true"
    // (idl/structured_output.proto), so a request that constrains decoding but
    // says nothing about the prompt must still get the schema rendered in.
    // Reading the field by value makes an absent one look like an explicit
    // false, and prepare_prompt then returns `text` verbatim.
    runanywhere::v1::StructuredOutputParseRequest request;
    request.set_text("Return a status");
    auto* options = request.mutable_options();
    options->set_schema(
        "{\"type\":\"object\",\"required\":[\"status\"],"
        "\"properties\":{\"status\":{\"type\":\"string\"}}}");
    ASSERT_TRUE(!options->has_include_schema_in_prompt());

    std::string bytes;
    ASSERT_TRUE(request.SerializeToString(&bytes));

    rac_proto_buffer_t result_bytes{};
    rac_proto_buffer_init(&result_bytes);
    const rac_result_t rc = rac_structured_output_prepare_prompt_proto(
        reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &result_bytes);
    ASSERT_EQ_INT(rc, RAC_SUCCESS);
    ASSERT_EQ_INT(result_bytes.status, RAC_SUCCESS);
    ASSERT_TRUE(result_bytes.data != nullptr);

    runanywhere::v1::StructuredOutputPromptResult result;
    ASSERT_TRUE(result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
    ASSERT_EQ_INT(result.error().c_abi_code(), RAC_SUCCESS);
    ASSERT_SUBSTR(result.prepared_prompt().c_str(), "Return a status");
    ASSERT_SUBSTR(result.prepared_prompt().c_str(), "\"status\"");
    ASSERT_TRUE(result.prepared_prompt() != "Return a status");

    rac_proto_buffer_free(&result_bytes);
    return 0;
}

int test_prepare_prompt_proto_rejects_schema_compile_errors() {
    const struct {
        const char* schema;
        const char* message;
    } cases[] = {
        {"{not-json", "schema is not valid JSON"},
        {R"({"type":["string","null"]})",
         "unsupported schema value type: [json.exception.type_error.302] type must be string, but "
         "is array"},
        {R"({"type":null})",
         "unsupported schema value type: [json.exception.type_error.302] type must be string, but "
         "is null"},
        {R"({"type":7})",
         "unsupported schema value type: [json.exception.type_error.302] type must be string, but "
         "is number"},
        {R"({"type":"object","properties":{"name":{"type":["string","null"]}}})",
         "unsupported schema value type: [json.exception.type_error.302] type must be string, but "
         "is array"},
        {R"({"type":"array","maxItems":1000000000})",
         "maxItems 1000000000 exceeds the supported maximum of 256"},
        {R"({"type":"array","maxItems":1e300})",
         "maxItems 1e+300 exceeds the supported maximum of 256"},
    };
    for (bool include_schema : {false, true}) {
        for (const auto& test_case : cases) {
            runanywhere::v1::StructuredOutputParseRequest request;
            request.set_text("Return a value");
            request.mutable_options()->set_schema(test_case.schema);
            request.mutable_options()->set_include_schema_in_prompt(include_schema);
            const std::string bytes = request.SerializeAsString();
            rac_proto_buffer_t result_bytes{};
            const rac_result_t rc = rac_structured_output_prepare_prompt_proto(
                reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &result_bytes);
            ASSERT_EQ_INT(rc, RAC_SUCCESS);
            ASSERT_EQ_INT(result_bytes.status, RAC_SUCCESS);
            runanywhere::v1::StructuredOutputPromptResult result;
            ASSERT_TRUE(
                result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
            ASSERT_TRUE(result.has_error());
            ASSERT_EQ_INT(result.error().code(), runanywhere::v1::ERROR_CODE_INVALID_ARGUMENT);
            ASSERT_EQ_INT(result.error().c_abi_code(), RAC_ERROR_INVALID_ARGUMENT);
            ASSERT_EQ_STR(result.error().message().c_str(), test_case.message);
            ASSERT_TRUE(result.prepared_prompt().empty());
            ASSERT_TRUE(!result.has_system_prompt() && !result.has_json_schema());
            ASSERT_TRUE(!result.has_grammar() && !result.has_regex_pattern());
            rac_proto_buffer_free(&result_bytes);
        }
    }
    return 0;
}

int test_prepare_prompt_proto_rejects_invalid_transport() {
    const uint8_t bytes[] = {0xff};
    rac_proto_buffer_t result{};
    const rac_result_t rc =
        rac_structured_output_prepare_prompt_proto(bytes, sizeof(bytes), &result);
    ASSERT_EQ_INT(rc, RAC_ERROR_DECODING_ERROR);
    ASSERT_EQ_INT(result.status, RAC_ERROR_DECODING_ERROR);
    ASSERT_TRUE(result.data == nullptr && result.size == 0);
    ASSERT_EQ_STR(result.error_message, "failed to parse StructuredOutputParseRequest");
    rac_proto_buffer_free(&result);
    return 0;
}

int test_prepare_prompt_proto_preserves_constraints() {
    for (bool explicit_grammar : {false, true}) {
        runanywhere::v1::StructuredOutputParseRequest request;
        request.set_text("Return a value");
        auto* options = request.mutable_options();
        options->set_include_schema_in_prompt(false);
        if (explicit_grammar) {
            options->set_grammar("root ::= \"ok\"");
        } else {
            options->set_schema(R"({"anyOf":[{"type":"string"},{"type":"null"}]})");
        }
        const std::string bytes = request.SerializeAsString();
        rac_proto_buffer_t result_bytes{};
        ASSERT_EQ_INT(
            rac_structured_output_prepare_prompt_proto(
                reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &result_bytes),
            RAC_SUCCESS);
        runanywhere::v1::StructuredOutputPromptResult result;
        ASSERT_TRUE(result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
        ASSERT_EQ_STR(result.prepared_prompt().c_str(), "Return a value");
        ASSERT_TRUE(result.has_grammar());
        ASSERT_SUBSTR(result.grammar().c_str(), explicit_grammar ? "root ::= \"ok\"" : "any0 ::=");
        rac_proto_buffer_free(&result_bytes);
    }
    return 0;
}

int test_prepare_prompt_proto_skips_grammar_compile_in_validation_only() {
    // A type array is a valid JSON Schema the GBNF compiler rejects. A
    // validation-only request never constrains decoding, so prompt preparation
    // must succeed and leave the grammar empty.
    const char* rejected_schema = R"({"type":["string","null"]})";
    const char* rejected_message =
        "unsupported schema value type: [json.exception.type_error.302] type must be string, but "
        "is array";

    runanywhere::v1::StructuredOutputParseRequest request;
    request.set_text("Return a value");
    auto* options = request.mutable_options();
    options->set_include_schema_in_prompt(true);
    options->set_schema(rejected_schema);
    options->set_mode(runanywhere::v1::STRUCTURED_OUTPUT_MODE_VALIDATION_ONLY);
    const std::string bytes = request.SerializeAsString();
    rac_proto_buffer_t result_bytes{};
    ASSERT_EQ_INT(rac_structured_output_prepare_prompt_proto(
                      reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &result_bytes),
                  RAC_SUCCESS);
    ASSERT_EQ_INT(result_bytes.status, RAC_SUCCESS);
    runanywhere::v1::StructuredOutputPromptResult result;
    ASSERT_TRUE(result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
    ASSERT_EQ_INT(result.error().c_abi_code(), RAC_SUCCESS);
    ASSERT_SUBSTR(result.prepared_prompt().c_str(), "Return a value");
    ASSERT_SUBSTR(result.prepared_prompt().c_str(), rejected_schema);
    ASSERT_TRUE(result.has_system_prompt());
    ASSERT_SUBSTR(result.system_prompt().c_str(), "outputs ONLY valid JSON");
    ASSERT_TRUE(result.has_json_schema());
    ASSERT_EQ_STR(result.json_schema().c_str(), rejected_schema);
    ASSERT_TRUE(!result.has_grammar());
    rac_proto_buffer_free(&result_bytes);

    // Every other mode still compiles the schema and reports the compiler error.
    for (auto mode : {runanywhere::v1::STRUCTURED_OUTPUT_MODE_UNSPECIFIED,
                      runanywhere::v1::STRUCTURED_OUTPUT_MODE_CONSTRAINED,
                      runanywhere::v1::STRUCTURED_OUTPUT_MODE_REPAIR}) {
        runanywhere::v1::StructuredOutputParseRequest failing;
        failing.set_text("Return a value");
        failing.mutable_options()->set_schema(rejected_schema);
        failing.mutable_options()->set_mode(mode);
        const std::string failing_bytes = failing.SerializeAsString();
        rac_proto_buffer_t failing_result{};
        ASSERT_EQ_INT(rac_structured_output_prepare_prompt_proto(
                          reinterpret_cast<const uint8_t*>(failing_bytes.data()),
                          failing_bytes.size(), &failing_result),
                      RAC_SUCCESS);
        ASSERT_EQ_INT(failing_result.status, RAC_SUCCESS);
        runanywhere::v1::StructuredOutputPromptResult parsed;
        ASSERT_TRUE(
            parsed.ParseFromArray(failing_result.data, static_cast<int>(failing_result.size)));
        ASSERT_TRUE(parsed.has_error());
        ASSERT_EQ_INT(parsed.error().code(), runanywhere::v1::ERROR_CODE_INVALID_ARGUMENT);
        ASSERT_EQ_INT(parsed.error().c_abi_code(), RAC_ERROR_INVALID_ARGUMENT);
        ASSERT_EQ_STR(parsed.error().message().c_str(), rejected_message);
        ASSERT_TRUE(!parsed.has_grammar());
        rac_proto_buffer_free(&failing_result);
    }
    return 0;
}

int test_validate_proto_uses_generated_contract() {
    // StructuredOutputValidationRequest was deleted outright — the sole
    // request envelope shared by parse/validate/prepare-prompt is now
    // StructuredOutputParseRequest. The typed JSONSchema/JSONSchemaProperty
    // tree was also deleted; StructuredOutputOptions.schema is now a single
    // JSON Schema STRING (the `schema` arm of `oneof constraint`).
    runanywhere::v1::StructuredOutputParseRequest request;
    request.set_text(R"(answer {"status":"ok"})");
    request.mutable_options()->set_schema(
        "{\"type\":\"object\",\"required\":[\"status\"],\"properties\":{"
        "\"status\":{\"type\":\"string\"}},\"additionalProperties\":false}");

    std::string bytes;
    ASSERT_TRUE(request.SerializeToString(&bytes));

    rac_proto_buffer_t result_bytes{};
    rac_proto_buffer_init(&result_bytes);
    rac_result_t rc = rac_structured_output_validate_proto(
        reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &result_bytes);
    ASSERT_EQ_INT(rc, RAC_SUCCESS);
    ASSERT_EQ_INT(result_bytes.status, RAC_SUCCESS);
    ASSERT_TRUE(result_bytes.data != nullptr);

    runanywhere::v1::StructuredOutputValidation result;
    ASSERT_TRUE(result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
    ASSERT_EQ_INT(result.is_valid(), true);
    ASSERT_EQ_INT(result.contains_json(), true);
    ASSERT_TRUE(result.has_raw_output());
    ASSERT_SUBSTR(result.raw_output().c_str(), "{\"status\":\"ok\"}");
    ASSERT_TRUE(result.has_extracted_json());
    ASSERT_EQ_STR(result.extracted_json().c_str(), "{\"status\":\"ok\"}");
    ASSERT_EQ_INT(result.validation_errors_size(), 0);

    rac_proto_buffer_free(&result_bytes);

    request.set_text("no json here");
    bytes.clear();
    ASSERT_TRUE(request.SerializeToString(&bytes));
    rac_proto_buffer_init(&result_bytes);
    rc = rac_structured_output_validate_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                              bytes.size(), &result_bytes);
    ASSERT_EQ_INT(rc, RAC_SUCCESS);
    ASSERT_EQ_INT(result_bytes.status, RAC_SUCCESS);
    result.Clear();
    ASSERT_TRUE(result.ParseFromArray(result_bytes.data, static_cast<int>(result_bytes.size)));
    ASSERT_EQ_INT(result.is_valid(), false);
    ASSERT_EQ_INT(result.contains_json(), false);
    ASSERT_TRUE(result.has_error());
    ASSERT_TRUE(!result.has_extracted_json());
    rac_proto_buffer_free(&result_bytes);
    return 0;
}
#endif

struct TestCase {
    const char* name;
    int (*fn)();
};

}  // namespace

int main() {
#if !defined(RAC_HAVE_PROTOBUF)
    std::printf("[structured_output] skipped: protobuf runtime is disabled\n");
    return 0;
#else
    TestCase cases[] = {
        {.name = "parse_proto_uses_generated_contract",
         .fn = test_parse_proto_uses_generated_contract},
        {.name = "parse_proto_extracts_array_with_brace_in_string",
         .fn = test_parse_proto_extracts_array_with_brace_in_string},
        {.name = "prepare_prompt_proto_uses_generated_contract",
         .fn = test_prepare_prompt_proto_uses_generated_contract},
        {.name = "prepare_prompt_proto_defaults_schema_into_prompt",
         .fn = test_prepare_prompt_proto_defaults_schema_into_prompt},
        {.name = "prepare_prompt_proto_rejects_schema_compile_errors",
         .fn = test_prepare_prompt_proto_rejects_schema_compile_errors},
        {.name = "prepare_prompt_proto_rejects_invalid_transport",
         .fn = test_prepare_prompt_proto_rejects_invalid_transport},
        {.name = "prepare_prompt_proto_preserves_constraints",
         .fn = test_prepare_prompt_proto_preserves_constraints},
        {.name = "prepare_prompt_proto_skips_grammar_compile_in_validation_only",
         .fn = test_prepare_prompt_proto_skips_grammar_compile_in_validation_only},
        {.name = "validate_proto_uses_generated_contract",
         .fn = test_validate_proto_uses_generated_contract},
    };

    int failed = 0;
    const int count = static_cast<int>(sizeof(cases) / sizeof(cases[0]));
    for (const auto& test_case : cases) {
        std::printf("[structured_output] %s ... ", test_case.name);
        std::fflush(stdout);
        const int rc = test_case.fn();
        if (rc == 0) {
            std::printf("OK\n");
        } else {
            std::printf("FAIL\n");
            ++failed;
        }
    }
    std::printf("\n[structured_output] %d/%d passed\n", count - failed, count);
    return failed == 0 ? 0 : 1;
#endif
}

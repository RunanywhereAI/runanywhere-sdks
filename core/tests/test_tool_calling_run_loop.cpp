/**
 * @file test_tool_calling_run_loop.cpp
 * @brief Tests for rac_tool_calling_run_loop_proto.
 *
 * Mirrors test_tool_calling_session_proto.cpp's setup (mock LLM plugin,
 * fixture-driven responses) and exercises the synchronous single-call API:
 *  1. No tool call -> immediate completion with text-only result.
 *  2. One tool call -> executor invoked once, follow-up generates final text.
 *  3. Tool-call cap enforced.
 *  4. Validation failure short-circuits with a failed ToolResult.
 */

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <vector>

#include "rac/core/rac_error.h"
#include "rac/core/rac_model_lifecycle.h"
#include "rac/features/llm/rac_llm_service.h"
#include "rac/features/llm/rac_tool_calling.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"
#include "rac/plugin/rac_engine_ids.h"
#include "rac/plugin/rac_plugin_entry.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "model_types.pb.h"
#include "tool_calling.pb.h"
#include "llm_service.pb.h"
#endif

namespace {

int test_count = 0;
int fail_count = 0;

#define CHECK(cond, label)                                                           \
    do {                                                                             \
        ++test_count;                                                                \
        if (!(cond)) {                                                               \
            ++fail_count;                                                            \
            std::fprintf(stderr, "  FAIL: %s (%s:%d)\n", label, __FILE__, __LINE__); \
        } else {                                                                     \
            std::fprintf(stdout, "  ok:   %s\n", label);                             \
        }                                                                            \
    } while (0)

#if defined(RAC_HAVE_PROTOBUF)

// ---------------------------------------------------------------------------
// Mock LLM plugin (identical pattern to the session proto tests).
// ---------------------------------------------------------------------------

struct MockLlm {
    std::string model_path;
};

std::mutex g_responses_mutex;
std::vector<std::string> g_responses;
int g_generate_calls = 0;

struct GenerationCapture {
    std::string prompt;
    int32_t max_tokens = 0;
    float temperature = 0.0f;
    float top_p = 0.0f;
    bool disable_thinking = false;
    // rac_llm_options_t.grammar as the backend saw it (RUN-80). Empty unless the
    // loaded model's framework advertises grammar support (QHexRT).
    std::string grammar;
    // rac_llm_options_t.system_prompt as the backend saw it (RUN-80). Carries the
    // tool-decision hint appended on the AUTO decision path (empty when unset).
    std::string system_prompt;
    std::vector<std::string> stop_sequences;
    // Prior conversation turns the run loop threaded onto rac_llm_options_t
    // (ToolCallingSessionCreateRequest.history, field 19). Captured verbatim so
    // tests can assert history flows through every generate in the loop and that
    // the odd-length trailing-turn drop happened before generation.
    std::vector<std::string> history;
    int32_t n_history = 0;
};

std::vector<GenerationCapture> g_generation_captures;

char* dup_cstr(const char* value) {
    const size_t len = std::strlen(value);
    char* out = static_cast<char*>(std::malloc(len + 1));
    if (!out)
        return nullptr;
    std::memcpy(out, value, len + 1);
    return out;
}

rac_result_t mock_create(const char* model_id, const char*, void** out_impl) {
    if (!model_id || !out_impl)
        return RAC_ERROR_NULL_POINTER;
    auto* impl = new MockLlm();
    impl->model_path = model_id;
    *out_impl = impl;
    return RAC_SUCCESS;
}

rac_result_t mock_initialize(void*, const char*) {
    return RAC_SUCCESS;
}

rac_result_t mock_generate(void*, const char* prompt, const rac_llm_options_t* options,
                           rac_llm_result_t* out_result) {
    if (!out_result)
        return RAC_ERROR_NULL_POINTER;
    std::string response;
    {
        std::lock_guard<std::mutex> lg(g_responses_mutex);
        g_generate_calls++;
        GenerationCapture capture;
        capture.prompt = prompt ? prompt : "";
        if (options) {
            capture.max_tokens = options->max_tokens;
            capture.temperature = options->temperature;
            capture.top_p = options->top_p;
            capture.disable_thinking = options->disable_thinking != RAC_FALSE;
            capture.grammar = options->grammar ? options->grammar : "";
            capture.system_prompt = options->system_prompt ? options->system_prompt : "";
            for (size_t i = 0; i < options->num_stop_sequences; ++i) {
                const char* stop = options->stop_sequences ? options->stop_sequences[i] : nullptr;
                if (stop && stop[0] != '\0') {
                    capture.stop_sequences.emplace_back(stop);
                }
            }
            // rac_llm_options_t.history / n_history (rac_llm_types.h): the run
            // loop flattens generation.history into this positional C-ABI slot.
            capture.n_history = options->n_history;
            if (options->history != nullptr && options->n_history > 0) {
                for (int32_t i = 0; i < options->n_history; ++i) {
                    const char* turn = options->history[i];
                    capture.history.emplace_back(turn ? turn : "");
                }
            }
        }
        if (g_responses.empty()) {
            response = "empty-response";
        } else {
            response = g_responses.front();
            g_responses.erase(g_responses.begin());
        }
        // Model the backend contract: a matched caller stop is not returned in
        // raw.text. The tool parser must still accept the complete payload.
        for (const auto& stop : capture.stop_sequences) {
            const size_t pos = response.find(stop);
            if (pos != std::string::npos) {
                response.resize(pos);
                break;
            }
        }
        g_generation_captures.push_back(std::move(capture));
    }
    out_result->text = dup_cstr(response.c_str());
    if (!out_result->text)
        return RAC_ERROR_OUT_OF_MEMORY;
    out_result->prompt_tokens = 3;
    out_result->completion_tokens = 5;
    out_result->total_tokens = 8;
    out_result->time_to_first_token_ms = 1;
    out_result->total_time_ms = 10;
    out_result->tokens_per_second = 50.0f;
    return RAC_SUCCESS;
}

rac_result_t mock_cancel(void*) {
    return RAC_SUCCESS;
}
rac_result_t mock_cleanup(void*) {
    return RAC_SUCCESS;
}
void mock_destroy(void* impl) {
    delete static_cast<MockLlm*>(impl);
}

rac_llm_service_ops_t g_mock_ops = [] {
    rac_llm_service_ops_t ops{};
    ops.create = mock_create;
    ops.initialize = mock_initialize;
    ops.generate = mock_generate;
    ops.cancel = mock_cancel;
    ops.cleanup = mock_cleanup;
    ops.destroy = mock_destroy;
    return ops;
}();

const uint32_t g_formats[] = {static_cast<uint32_t>(runanywhere::v1::MODEL_FORMAT_GGUF)};

rac_engine_vtable_t g_mock_vtable = [] {
    rac_engine_vtable_t v{};
    v.metadata.abi_version = RAC_PLUGIN_API_VERSION;
    v.metadata.name = RAC_ENGINE_ID_LLAMACPP;
    v.metadata.display_name = "mock llama.cpp";
    v.metadata.engine_version = "0.0.0";
    v.metadata.priority = 100;
    v.metadata.formats = g_formats;
    v.metadata.formats_count = 1;
    v.llm_ops = &g_mock_ops;
    return v;
}();

// Same mock ops under the QHexRT engine id, so a model registered with
// framework=QHEXRT actually loads through an engine NAMED "qhexrt" (as
// rac_model_lifecycle_load_proto's engine_name_for_framework()/
// framework_for_engine_name() round-trip expects) instead of silently
// falling back to the plain-llamacpp mock by priority. Lifecycle now reports
// ModelLoadResult.framework as the ACTUALLY selected engine, not the
// catalog/request pin, so exercising the QHexRT-only grammar path needs a
// real (mock) engine registered under that name — see model_lifecycle.cpp's
// engine-selection block.
rac_engine_vtable_t g_mock_vtable_qhexrt = [] {
    rac_engine_vtable_t v{};
    v.metadata.abi_version = RAC_PLUGIN_API_VERSION;
    v.metadata.name = RAC_ENGINE_ID_QHEXRT;
    v.metadata.display_name = "mock QHexRT";
    v.metadata.engine_version = "0.0.0";
    v.metadata.priority = 100;
    v.metadata.formats = g_formats;
    v.metadata.formats_count = 1;
    v.llm_ops = &g_mock_ops;
    return v;
}();

bool serialize(const google::protobuf::MessageLite& message, std::vector<uint8_t>* out) {
    out->resize(message.ByteSizeLong());
    if (out->empty())
        return true;
    return message.SerializeToArray(out->data(), static_cast<int>(out->size()));
}

void set_responses(std::vector<std::string> responses) {
    std::lock_guard<std::mutex> lg(g_responses_mutex);
    g_responses = std::move(responses);
    g_generate_calls = 0;
    g_generation_captures.clear();
}

int generate_calls() {
    std::lock_guard<std::mutex> lg(g_responses_mutex);
    return g_generate_calls;
}

std::vector<GenerationCapture> generation_captures() {
    std::lock_guard<std::mutex> lg(g_responses_mutex);
    return g_generation_captures;
}

runanywhere::v1::ModelInfo build_llm_model(runanywhere::v1::InferenceFramework framework =
                                               runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP,
                                           bool supports_thinking = true) {
    runanywhere::v1::ModelInfo model;
    model.set_id("toolloop.llm");
    model.set_name("ToolLoop LLM");
    model.set_category(runanywhere::v1::MODEL_CATEGORY_LANGUAGE);
    model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    // Framework drives the lifecycle's supports_grammar gate. A QHexRT framework
    // with no registered qhexrt plugin still loads via the primitive fallback to
    // the mock GENERATE_TEXT vtable, so tests can exercise the grammar path with
    // the mock ops while loaded->framework reports QHEXRT.
    model.set_framework(framework);
    // Its own folder: for QHexRT the resolver scans the parent directory, which must not be /tmp.
    model.set_local_path("/tmp/runanywhere-toolloop-test/model.gguf");
    // ModelInfo.is_downloaded (tag 32) was deleted outright: registry_status
    // is now the single downloaded-ness signal (idl/model_types.proto).
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    model.set_is_available(true);
    // The no-think directive is gated on this as well as on the engine: there is
    // nothing to suppress on a model that does not reason, and "/no_think" is a
    // Qwen control token that anything outside that family reads as prompt text.
    model.set_supports_thinking(supports_thinking);
    return model;
}

rac_model_registry_handle_t g_registry = nullptr;

void cleanup_environment() {
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();
    (void)rac_plugin_unregister(RAC_ENGINE_ID_LLAMACPP);
    (void)rac_plugin_unregister(RAC_ENGINE_ID_QHEXRT);
    set_responses({});
}

bool load_mock_llm(runanywhere::v1::InferenceFramework framework =
                       runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP,
                   bool supports_thinking = true) {
    cleanup_environment();
    // Register the mock engine under the id that actually matches the
    // requested framework so rac_model_lifecycle_load_proto's engine pin
    // (and its now-truthful ModelLoadResult.framework) resolves to a REAL
    // registered engine of that framework, not a priority-order fallback to
    // a differently-named one.
    const rac_engine_vtable_t* vtable_for_framework =
        framework == runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT ? &g_mock_vtable_qhexrt
                                                                 : &g_mock_vtable;
    if (rac_plugin_register(vtable_for_framework) != RAC_SUCCESS)
        return false;

    if (!g_registry && (rac_model_registry_create(&g_registry) != RAC_SUCCESS || !g_registry)) {
        return false;
    }

    std::vector<uint8_t> model_bytes;
    auto model = build_llm_model(framework, supports_thinking);
    if (!serialize(model, &model_bytes) ||
        rac_model_registry_register_proto(g_registry, model_bytes.data(), model_bytes.size()) !=
            RAC_SUCCESS) {
        return false;
    }

    runanywhere::v1::ModelLoadRequest load;
    load.set_model_id("toolloop.llm");
    std::vector<uint8_t> load_bytes;
    if (!serialize(load, &load_bytes))
        return false;

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_model_lifecycle_load_proto(g_registry, load_bytes.data(), load_bytes.size(), &out);
    runanywhere::v1::ModelLoadResult result;
    bool ok = rc == RAC_SUCCESS && out.data != nullptr && out.size > 0 &&
              result.ParseFromArray(out.data, static_cast<int>(out.size)) && !result.has_error();
    rac_proto_buffer_free(&out);
    return ok;
}

// ---------------------------------------------------------------------------
// Tool definition + helpers.
// ---------------------------------------------------------------------------

// ToolDefinition.parameters is now ONE JSON Schema object string
// (idl/tool_calling.proto, tools-one-json-schema) — the typed ToolParameter
// message / ToolParameterType enum were deleted outright.
runanywhere::v1::ToolDefinition make_weather_tool() {
    runanywhere::v1::ToolDefinition tool;
    tool.set_name("get_weather");
    tool.set_description("Get weather for a city");
    tool.set_parameters(R"({"type":"object","properties":{)"
                        R"("location":{"type":"string","description":"City name"}},)"
                        R"("required":["location"]})");
    return tool;
}

runanywhere::v1::ToolDefinition make_calculate_tool() {
    runanywhere::v1::ToolDefinition tool;
    tool.set_name("calculate");
    tool.set_description("Evaluates a math expression");
    tool.set_parameters(
        R"({"type":"object","properties":{)"
        R"("expression":{"type":"string","description":"Expression such as 45 * 12"}},)"
        R"("required":["expression"]})");
    return tool;
}

runanywhere::v1::ToolDefinition make_search_web_tool() {
    runanywhere::v1::ToolDefinition tool;
    tool.set_name("search_web");
    tool.set_description("Searches the web for current information and source links");
    tool.set_parameters(
        R"({"type":"object","properties":{)"
        R"("query":{"type":"string","description":"A concise web search query"}},)"
        R"("required":["query"]})");
    return tool;
}

runanywhere::v1::ToolCallingSessionCreateRequest make_request(const std::string& prompt,
                                                              uint32_t max_tool_calls = 0) {
    // max_tokens/temperature were deleted outright with no replacement home
    // (they duplicated the enclosing LLMGenerationOptions this standalone
    // request has none of); callers now get GenerationState's own defaults
    // (max_tokens unset -> RAC_LLM_OPTIONS_DEFAULT.max_tokens, temperature
    // 0.0f -> explicit greedy) unless a per-turn override (e.g. the forced
    // tool-decision step) applies.
    runanywhere::v1::ToolCallingSessionCreateRequest request;
    request.set_prompt(prompt);
    *request.mutable_options()->add_tools() = make_weather_tool();
    request.mutable_options()->set_format(runanywhere::v1::TOOL_CALL_FORMAT_NAME_JSON);
    request.mutable_options()->set_auto_execute(true);
    if (max_tool_calls > 0)
        request.mutable_options()->set_max_tool_calls(max_tool_calls);
    return request;
}

void add_history_turn(runanywhere::v1::ToolCallingSessionCreateRequest& request,
                      runanywhere::v1::MessageRole role, const char* content) {
    (void)role;  // history is now `repeated ToolCallingHistoryTurn` (role + content)
    auto* turn = request.add_history();
    turn->set_role(role == runanywhere::v1::MESSAGE_ROLE_ASSISTANT
                       ? runanywhere::v1::TOOL_CALLING_ROLE_ASSISTANT
                       : runanywhere::v1::TOOL_CALLING_ROLE_USER);
    turn->set_content(content);
}

// ---------------------------------------------------------------------------
// Executor harness — captures every tool call the loop emits and returns
// canned tool results in FIFO order.
// ---------------------------------------------------------------------------

struct ExecutorState {
    std::mutex mu;
    std::vector<runanywhere::v1::ToolCall> received_calls;
    std::vector<std::string> result_jsons;  // FIFO canned results
    int invocation_count = 0;
    bool simulate_failure = false;
};

rac_result_t executor_callback(const uint8_t* in_bytes, size_t in_size,
                               rac_proto_buffer_t* out_result, void* user_data) {
    auto* state = static_cast<ExecutorState*>(user_data);
    runanywhere::v1::ToolCall received;
    if (in_size > 0)
        (void)received.ParseFromArray(in_bytes, static_cast<int>(in_size));

    {
        std::lock_guard<std::mutex> lg(state->mu);
        state->invocation_count++;
        state->received_calls.push_back(received);
    }

    if (state->simulate_failure) {
        rac_proto_buffer_init(out_result);
        rac_proto_buffer_set_error(out_result, RAC_ERROR_INTERNAL, "executor failed");
        return RAC_ERROR_INTERNAL;
    }

    runanywhere::v1::ToolResult tr;
    tr.set_tool_call_id(received.id());
    tr.set_name(received.name());
    // ToolResult.success -> is_error is a POLARITY INVERSION, not a rename
    // (idl/tool_calling.proto). A successful executor result is is_error=false.
    tr.set_is_error(false);
    {
        std::lock_guard<std::mutex> lg(state->mu);
        if (!state->result_jsons.empty()) {
            tr.set_result_json(state->result_jsons.front());
            state->result_jsons.erase(state->result_jsons.begin());
        } else {
            tr.set_result_json("{\"ok\":true}");
        }
    }

    std::vector<uint8_t> bytes;
    serialize(tr, &bytes);
    rac_proto_buffer_init(out_result);
    return rac_proto_buffer_copy(bytes.empty() ? nullptr : bytes.data(), bytes.size(), out_result);
}

rac_result_t empty_executor_callback(const uint8_t*, size_t, rac_proto_buffer_t* out_result,
                                     void*) {
    rac_proto_buffer_init(out_result);
    return RAC_SUCCESS;
}

rac_result_t malformed_executor_callback(const uint8_t*, size_t, rac_proto_buffer_t* out_result,
                                         void*) {
    constexpr uint8_t malformed[] = {0xff, 0xff, 0xff};
    rac_proto_buffer_init(out_result);
    return rac_proto_buffer_copy(malformed, sizeof(malformed), out_result);
}

rac_result_t status_error_executor_callback(const uint8_t*, size_t,
                                            rac_proto_buffer_t* out_result, void*) {
    rac_proto_buffer_init(out_result);
    (void)rac_proto_buffer_set_error(out_result, RAC_ERROR_INTERNAL,
                                     "executor buffer status failure");
    return RAC_SUCCESS;
}

rac_result_t mismatched_executor_callback(const uint8_t* in_bytes, size_t in_size,
                                          rac_proto_buffer_t* out_result, void*) {
    runanywhere::v1::ToolCall received;
    (void)received.ParseFromArray(in_bytes, static_cast<int>(in_size));
    runanywhere::v1::ToolResult result;
    result.set_tool_call_id(received.id() + "_wrong");
    result.set_name(received.name());
    // ToolResult.success -> is_error is a POLARITY INVERSION (idl/tool_calling.proto).
    result.set_is_error(false);
    result.set_result_json("{}");
    std::vector<uint8_t> bytes;
    serialize(result, &bytes);
    rac_proto_buffer_init(out_result);
    return rac_proto_buffer_copy(bytes.data(), bytes.size(), out_result);
}

void ignore_published_handle(uint64_t, void*) {}

rac_result_t run_loop(const uint8_t* request_bytes, size_t request_size,
                      rac_tool_execute_callback_fn on_execute, void* user_data,
                      rac_proto_buffer_t* out_result) {
    return rac_tool_calling_run_loop_proto(request_bytes, request_size, on_execute, user_data,
                                           ignore_published_handle, nullptr, out_result);
}

// ---------------------------------------------------------------------------
// Tests.
// ---------------------------------------------------------------------------

int test_no_tool_call_completes_immediately() {
    if (!load_mock_llm()) {
        std::fprintf(stderr, "FAIL: mock LLM load\n");
        return 1;
    }
    set_responses({"Sure, here's the answer."});

    auto request = make_request("hi there");
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "serialize request");

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "run_loop returns RAC_SUCCESS");
    const bool has_bytes = out.data != nullptr && out.size > 0;
    CHECK(has_bytes, "out has bytes");

    runanywhere::v1::ToolCallingResult result;
    if (out.data != nullptr && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.is_complete() == true, "is_complete true");
    CHECK(result.tool_calls_size() == 0, "no tool_calls");
    CHECK(result.tool_results_size() == 0, "no tool_results");
    CHECK(result.iterations_used() == 1, "single iteration");
    CHECK(result.text() == "Sure, here's the answer.", "text echoed back");
    CHECK(exec.invocation_count == 0, "executor not invoked");
    CHECK(generate_calls() == 1, "generate called once");

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_one_tool_call_then_final_text() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        "The weather in Tokyo is sunny, 25C.",
    });

    auto request = make_request("What's the weather in Tokyo?");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    {
        std::lock_guard<std::mutex> lg(exec.mu);
        exec.result_jsons.emplace_back(R"({"temp":25,"condition":"sunny"})");
    }
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "run_loop returns RAC_SUCCESS");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.is_complete() == true, "is_complete true");
    CHECK(result.tool_calls_size() == 1, "one tool_call recorded");
    CHECK(result.tool_results_size() == 1, "one tool_result recorded");
    CHECK(result.iterations_used() == 2, "iterations_used == 2");
    CHECK(result.text().find("sunny") != std::string::npos, "final text contains sunny");
    CHECK(exec.invocation_count == 1, "executor invoked once");
    if (!exec.received_calls.empty()) {
        CHECK(exec.received_calls[0].name() == "get_weather", "executor saw correct name");
        CHECK(exec.received_calls[0].arguments_json().find("Tokyo") != std::string::npos,
              "executor saw Tokyo arg");
    }
    CHECK(generate_calls() == 2, "generate called twice");

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_default_repaired_key_collision_never_executes() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        "<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"x\xFF\":1,\"x\xFE\":2}}</tool_call>",
    });
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "collision request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(exec.invocation_count == 0, "ambiguous call never reaches executor");
    CHECK(generate_calls() == 1, "ambiguous call does not synthesize a result");
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "collision returns invalid argument");
    runanywhere::v1::ToolCallingResult result;
    CHECK(out.data && result.ParseFromArray(out.data, static_cast<int>(out.size)),
          "collision error result decodes");
    CHECK(result.error_code() == RAC_ERROR_INVALID_ARGUMENT,
          "collision reports invalid argument");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

/** @brief A collision in a later envelope (parallel_tool_calls) never dispatches. */
int test_second_default_envelope_collision_never_executes() {
    if (!load_mock_llm())
        return 1;
    // With parallel_tool_calls every envelope is dispatched, so a colliding key
    // in a later envelope must fail the turn exactly like one in the first.
    set_responses({
        "<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"location\":\"Paris\"}}</tool_call>"
        "<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"x\xFF\":1,\"x\xFE\":2}}</tool_call>",
    });
    auto request = make_request("Look up the weather twice.");
    request.mutable_options()->set_validate_calls(false);
    request.mutable_options()->set_parallel_tool_calls(true);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "parallel collision request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(exec.invocation_count == 0, "parallel ambiguous call never reaches executor");
    CHECK(generate_calls() == 1, "parallel ambiguous call does not synthesize a result");
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "parallel collision returns invalid argument");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

/** @brief A collision in a later tool_calls element (parallel_tool_calls) never dispatches. */
int test_second_tool_calls_element_collision_never_executes() {
    if (!load_mock_llm())
        return 1;
    // parallel_tool_calls unwraps every element of the array, so the second
    // call would run with one of its values dropped.
    set_responses({
        "<tool_call>{\"tool_calls\":["
        "{\"function\":{\"name\":\"get_weather\","
        "\"arguments\":\"{\\\"location\\\":\\\"Paris\\\"}\"}},"
        "{\"function\":{\"name\":\"get_weather\","
        "\"arguments\":\"{\\\"x\xFF\\\":1,\\\"x\xFE\\\":2}\"}}]}</tool_call>",
    });
    auto request = make_request("Look up the weather twice.");
    request.mutable_options()->set_validate_calls(false);
    request.mutable_options()->set_parallel_tool_calls(true);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "tool_calls collision request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(exec.invocation_count == 0, "tool_calls collision never reaches executor");
    CHECK(generate_calls() == 1, "tool_calls collision does not synthesize a result");
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "tool_calls collision returns invalid argument");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

/** @brief A collision inside encoded function.arguments never dispatches. */
int test_envelope_string_arguments_collision_never_executes() {
    if (!load_mock_llm())
        return 1;
    // OpenAI-style envelope: the whole argument object is one JSON-encoded
    // string. Its colliding keys must be rejected before dispatch, not repaired
    // into a silently last-wins value.
    set_responses({
        "<tool_call>{\"function\":{\"name\":\"get_weather\",\"arguments\":"
        "\"{\\\"x\xFF\\\":1,\\\"x\xFE\\\":2}\"}}</tool_call>",
    });
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "encoded-arguments collision request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(exec.invocation_count == 0, "encoded-arguments collision never reaches executor");
    CHECK(generate_calls() == 1, "encoded-arguments collision does not synthesize a result");
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT,
          "encoded-arguments collision returns invalid argument");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

/** @brief \u-escaped braces must not hide an encoded argument collision. */
int test_envelope_unicode_escaped_arguments_collision_never_executes() {
    if (!load_mock_llm())
        return 1;
    // Braces written as \u007B/\u007D survive normalization as real braces, so
    // the parser expands this object and would dispatch it last-wins unless the
    // scan decodes the escapes first.
    set_responses({
        "<tool_call>{\"function\":{\"name\":\"get_weather\",\"arguments\":"
        "\"\\u007B\\\"x\xFF\\\":1,\\\"x\xFE\\\":2\\u007D\"}}</tool_call>",
    });
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "escaped-brace collision request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(exec.invocation_count == 0, "escaped-brace collision never reaches executor");
    CHECK(generate_calls() == 1, "escaped-brace collision does not synthesize a result");
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "escaped-brace collision returns invalid argument");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

/** @brief JSON text inside object-valued arguments is data, not keys. */
int test_nested_tool_data_arguments_string_still_executes() {
    if (!load_mock_llm())
        return 1;
    // Object-valued arguments pass through untouched, so an "arguments" key
    // buried in tool data is data: it must not be rejected as a collision —
    // including when it sits under a nested tool-alias object or a nested
    // tool_calls array, neither of which the parser unwraps.
    set_responses({
        "<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"location\":\"Paris\","
        "\"metadata\":{\"arguments\":\"{\\\"x\xFF\\\":1,\\\"x\xFE\\\":2}\"},"
        "\"tool\":{\"arguments\":\"{\\\"x\xFF\\\":1,\\\"x\xFE\\\":2}\"},"
        "\"tool_calls\":[{\"type\":\"function\",\"arguments\":"
        "\"{\\\"x\xFF\\\":1,\\\"x\xFE\\\":2}\"}]}}</tool_call>",
        "The weather lookup completed.",
    });
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "nested tool-data request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "nested tool-data arguments string does not fail the turn");
    CHECK(exec.invocation_count == 1, "nested tool-data call still executes once");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

/** @brief An unquoted wrapper key must not hide an encoded argument collision. */
int test_unquoted_envelope_arguments_collision_never_executes() {
    if (!load_mock_llm())
        return 1;
    // The normalizer quotes `function:`, so the parser unwraps this envelope and
    // decodes its arguments; the scan has to see the unquoted key too.
    set_responses({
        "<tool_call>{function:{\"name\":\"get_weather\",\"arguments\":"
        "\"{\\\"x\xFF\\\":1,\\\"x\xFE\\\":2}\"}}</tool_call>",
    });
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "unquoted-envelope collision request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(exec.invocation_count == 0, "unquoted-envelope collision never reaches executor");
    CHECK(generate_calls() == 1, "unquoted-envelope collision does not synthesize a result");
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT,
          "unquoted-envelope collision returns invalid argument");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

/** @brief A repeated tool alias must not let a colliding envelope through. */
int test_repeated_tool_alias_collision_never_executes() {
    if (!load_mock_llm())
        return 1;
    // Valid JSON keeps the last `tool`, so the parser unwraps the envelope and
    // decodes its arguments even though the first `tool` named the call directly.
    set_responses({
        "<tool_call>{\"tool\":\"ignored\",\"tool\":{\"name\":\"get_weather\",\"arguments\":"
        "\"{\\\"x\xFF\\\":1,\\\"x\xFE\\\":2}\"}}</tool_call>",
    });
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "repeated-alias collision request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(exec.invocation_count == 0, "repeated-alias collision never reaches executor");
    CHECK(generate_calls() == 1, "repeated-alias collision does not synthesize a result");
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "repeated-alias collision returns invalid argument");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

/** @brief A direct tool name keeps a nested tool object as flat data. */
int test_direct_name_with_nested_tool_object_still_executes() {
    if (!load_mock_llm())
        return 1;
    // A direct `name` wins, so the parser never unwraps `tool`: its arguments
    // string is plain data and is repaired, not rejected.
    set_responses({
        "<tool_call>{\"name\":\"get_weather\",\"tool\":{\"arguments\":"
        "\"{\\\"x\xFF\\\":1,\\\"x\xFE\\\":2}\"}}</tool_call>",
        "The weather lookup completed.",
    });
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "direct-name request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "direct name with nested tool object does not fail the turn");
    CHECK(exec.invocation_count == 1, "direct name with nested tool object executes once");
    if (!exec.received_calls.empty()) {
        CHECK(exec.received_calls[0].name() == "get_weather", "executor saw the direct name");
        CHECK(exec.received_calls[0].arguments_json().find("\xEF\xBF\xBD") != std::string::npos,
              "nested tool data keeps the repaired string");
    }
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

/** @brief Grammar backends strip think blocks, so a collision inside one is not a failure. */
int test_grammar_backend_ignores_collision_inside_think_block() {
    // Grammar backends strip closed thinking blocks before parsing, so a
    // colliding example that only lives inside one can never reach the parser
    // or the executor; the turn must not fail on it.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({
        "<think>Example: <tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"x\xFF\":1,"
        "\"x\xFE\":2}}</tool_call> is malformed.</think>"
        "[get_weather(location=\"Paris\")]",
        "The weather lookup completed.",
    });
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "grammar think-block request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "think-block collision does not fail the grammar turn");
    CHECK(exec.invocation_count == 1, "post-thinking call still executes once");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_default_invalid_utf8_reaches_executor() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        "<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"location\":\"\xC3\x28\"}}</"
        "tool_call>",
        "The weather lookup completed.",
    });
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(true);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "UTF-8 execution request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "malformed model output returns a successful run-loop result");
    runanywhere::v1::ToolCallingResult result;
    CHECK(out.data && result.ParseFromArray(out.data, static_cast<int>(out.size)),
          "repaired UTF-8 result decodes");
    CHECK(result.is_complete(), "repaired default call completes");
    CHECK(result.error_code() == RAC_SUCCESS, "repaired default call has no validation error");
    CHECK(result.tool_calls_size() == 1, "one repaired default call recorded");
    CHECK(result.tool_results_size() == 1, "one repaired default call result recorded");
    CHECK(exec.invocation_count == 1, "validation permits repaired argument to execute once");
    if (!exec.received_calls.empty()) {
        CHECK(exec.received_calls[0].name() == "get_weather", "executor receives correct tool");
        CHECK(exec.received_calls[0].arguments_json() == "{\"location\":\"\xEF\xBF\xBD(\"}",
              "executor receives repaired value without extra quotes");
    }
    CHECK(generate_calls() == 2, "repaired call proceeds to final synthesis");
    CHECK(result.text() == "The weather lookup completed.", "final synthesis is returned");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

/** @brief Malformed UTF-8 in a bare-Pythonic argument is repaired before parsing. */
int test_pythonic_invalid_utf8_reaches_executor() {
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({
        "[get_weather(location=\"\xC3\x28\")]",
        "The weather lookup completed.",
    });
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(true);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "Pythonic UTF-8 request serializes");
    ExecutorState exec;
    rac_proto_buffer_t out{};
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS,
          "malformed Pythonic model output returns a successful run-loop result");
    runanywhere::v1::ToolCallingResult result;
    CHECK(out.data && result.ParseFromArray(out.data, static_cast<int>(out.size)),
          "repaired Pythonic UTF-8 result decodes");
    CHECK(result.is_complete(), "repaired Pythonic call completes");
    CHECK(result.error_code() == RAC_SUCCESS, "repaired Pythonic call has no validation error");
    CHECK(result.tool_calls_size() == 1, "one repaired Pythonic call recorded");
    CHECK(result.tool_results_size() == 1, "one repaired Pythonic call result recorded");
    CHECK(exec.invocation_count == 1,
          "validation permits repaired Pythonic argument to execute once");
    if (!exec.received_calls.empty()) {
        CHECK(exec.received_calls[0].name() == "get_weather",
              "executor receives correct Pythonic tool");
        CHECK(exec.received_calls[0].arguments_json().find("\xEF\xBF\xBD(") != std::string::npos,
              "executor receives repaired Pythonic value containing U+FFFD");
    }
    CHECK(generate_calls() == 2, "repaired Pythonic call proceeds to final synthesis");
    CHECK(result.text() == "The weather lookup completed.", "Pythonic synthesis is returned");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_forced_tool_name_only_is_narrowed_and_independently_budgeted() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<think>route only; do not expose this</think><tool_call>{"tool":"calculate","arguments":{"expression":"45 * 12"}}</tool_call>ignored trailing text)",
        "The result is 540.",
    });

    auto request = make_request("Use calculate to multiply 45 by 12.");
    request.mutable_options()->clear_tools();
    *request.mutable_options()->add_tools() = make_calculate_tool();
    // max_tokens/temperature were deleted outright from this request
    // (idl/tool_calling.proto, llm-tool-options-no-shadow) with no
    // replacement home — the synthesis turn below now runs at the
    // GenerationState/RAC_LLM_OPTIONS_DEFAULT values (512 tokens, 0.0
    // explicit-greedy temperature) rather than a caller override.
    request.mutable_options()->set_top_p(0.9f);
    request.mutable_options()->set_forced_tool_name("calculate");
    auto* unrelated = request.mutable_options()->add_tools();
    unrelated->set_name("unrelated_tool");
    unrelated->set_description("Must not be advertised");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    {
        std::lock_guard<std::mutex> lg(exec.mu);
        exec.result_jsons.emplace_back(R"({"result":"540"})");
    }
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "forced-name-only run_loop returns RAC_SUCCESS");
    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.tool_calls_size() == 1, "completed decision records one tool call");
    CHECK(result.tool_results_size() == 1, "completed decision records one tool result");
    CHECK(result.text().find("540") != std::string::npos,
          "follow-up produces a visible final answer");

    const auto captures = generation_captures();
    CHECK(captures.size() == 2, "forced name generated decision plus synthesis");
    if (captures.size() == 2) {
        CHECK(captures[0].max_tokens == 192, "forced decision safety-capped at 192 tokens");
        CHECK(captures[0].temperature == 0.0f, "forced decision uses greedy temperature");
        CHECK(captures[0].top_p == 1.0f, "forced decision disables nucleus truncation");
        CHECK(captures[0].disable_thinking, "forced decision disables thinking");
        CHECK(captures[0].stop_sequences == std::vector<std::string>{"</tool_call>"},
              "forced decision stops at completed default tool call");
        CHECK(captures[0].prompt.rfind("/no_think\n", 0) == 0,
              "forced decision carries no-think directive");
        CHECK(captures[0].prompt.find("calculate") != std::string::npos,
              "forced decision advertises selected tool");
        CHECK(captures[0].prompt.find("expression") != std::string::npos,
              "forced decision carries exact required argument");
        CHECK(captures[0].prompt.find("get_weather") == std::string::npos,
              "forced decision omits unrelated generic weather example");
        CHECK(captures[0].prompt.find("unrelated_tool") == std::string::npos,
              "forced decision omits unrelated schema");
        CHECK(captures[0].prompt.find("## EXAMPLES") == std::string::npos,
              "forced decision omits generic examples");
        CHECK(captures[0].prompt.find("Math/calculation question") == std::string::npos,
              "forced decision omits unrelated generic rules");
        CHECK(captures[0].prompt.size() < 800, "forced decision prompt stays compact");

        // max_tokens/temperature have no request-level home anymore
        // (deleted outright, idl/tool_calling.proto) — the synthesis turn
        // now runs at GenerationState/RAC_LLM_OPTIONS_DEFAULT values.
        CHECK(captures[1].max_tokens == 512, "synthesis uses the default token budget");
        CHECK(captures[1].temperature == 0.0f, "synthesis uses the default (greedy) temperature");
        CHECK(captures[1].top_p == 0.9f, "synthesis retains caller top-p");
        CHECK(!captures[1].disable_thinking, "synthesis retains caller thinking policy");
        CHECK(captures[1].stop_sequences.empty(), "synthesis does not inherit decision stop");
        CHECK(captures[1].prompt.rfind("/no_think\n", 0) != 0,
              "synthesis does not inherit decision-only directive");
    }
    CHECK(exec.invocation_count == 1, "forced executor invoked exactly once");
    if (!exec.received_calls.empty()) {
        CHECK(exec.received_calls[0].name() == "calculate", "executor receives calculate call");
        CHECK(exec.received_calls[0].arguments_json().find("45 * 12") != std::string::npos,
              "executor receives complete expression argument");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

// #1415: a forced parallel decision can emit two calls back to back. The
// closing-tag stop and the 192-token cap are single-call safeguards and must
// not truncate the batch.
int test_parallel_specific_runs_consecutive_calls() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)"
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Osaka"}}</tool_call>)",
        "Tokyo and Osaka are both sunny.",
    });

    auto request = make_request("Weather in Tokyo and Osaka?");
    request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC);
    request.mutable_options()->set_forced_tool_name("get_weather");
    request.mutable_options()->set_parallel_tool_calls(true);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    {
        std::lock_guard<std::mutex> lg(exec.mu);
        exec.result_jsons = {R"({"temp":25})", R"({"temp":27})"};
    }
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "parallel SPECIFIC run_loop returns RAC_SUCCESS");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.is_complete(), "parallel SPECIFIC run_loop completes");
    CHECK(result.tool_calls_size() == 2, "both forced calls are recorded");
    CHECK(result.tool_results_size() == 2, "both forced call results are recorded");
    CHECK(exec.invocation_count == 2, "executor invoked once per forced call");
    if (exec.received_calls.size() == 2) {
        CHECK(exec.received_calls[0].arguments_json().find("Tokyo") != std::string::npos,
              "first forced call reaches executor");
        CHECK(exec.received_calls[1].arguments_json().find("Osaka") != std::string::npos,
              "second forced call reaches executor");
    }
    CHECK(result.text() == "Tokyo and Osaka are both sunny.", "synthesis text is preserved");
    CHECK(generate_calls() == 2, "decision plus one synthesis generation");

    const auto captures = generation_captures();
    CHECK(captures.size() == 2, "both generations captured");
    if (captures.size() == 2) {
        CHECK(captures[0].max_tokens == 512, "parallel decision skips the 192-token cap");
        CHECK(captures[0].stop_sequences.empty(), "parallel decision has no closing-tag stop");
        CHECK(captures[1].max_tokens == 512, "synthesis keeps the default token budget");
        CHECK(captures[1].stop_sequences.empty(), "synthesis has no decision stop");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_none_vetoes_forced_tool_name() {
    if (!load_mock_llm())
        return 1;
    set_responses({"No tool call is needed."});

    auto request = make_request("Answer directly without tools.");
    request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_NONE);
    request.mutable_options()->set_forced_tool_name("get_weather");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "NONE plus forced name returns a normal text result");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.is_complete(), "NONE plus forced name completes");
    CHECK(result.error_code() == 0, "NONE plus forced name has no policy error for plain text");
    CHECK(exec.invocation_count == 0, "NONE veto prevents executor invocation");

    const auto captures = generation_captures();
    CHECK(captures.size() == 1, "NONE plus forced name generates once");
    if (captures.size() == 1) {
        CHECK(captures[0].prompt == request.prompt(), "NONE veto suppresses every tool schema");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_none_blocks_hallucinated_call_when_validation_disabled() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
    });

    auto request = make_request("Answer directly without tools.");
    request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_NONE);
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "NONE policy failure is returned in ToolCallingResult");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(!result.is_complete(), "hallucinated NONE call is not successful");
    CHECK(result.error_code() == RAC_ERROR_VALIDATION_FAILED,
          "hallucinated NONE call surfaces validation failure");
    CHECK(result.error_message() == "Tool calls are disabled by tool_choice=NONE",
          "hallucinated NONE call surfaces deterministic policy message");
    CHECK(exec.invocation_count == 0, "NONE blocks executor when validate_calls=false");

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_forced_target_blocks_wrong_call_when_validation_disabled() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
    });

    auto request = make_request("Use calculate only.");
    *request.mutable_options()->add_tools() = make_calculate_tool();
    request.mutable_options()->set_forced_tool_name("calculate");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "forced-target policy failure is returned in ToolCallingResult");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(!result.is_complete(), "wrong forced-target call is not successful");
    CHECK(result.error_code() == RAC_ERROR_VALIDATION_FAILED,
          "wrong forced-target call surfaces validation failure");
    CHECK(result.error_message() == "Tool call must use tool_choice=SPECIFIC target: calculate",
          "wrong forced-target call surfaces deterministic policy message");
    CHECK(exec.invocation_count == 0,
          "forced target blocks wrong executor when validate_calls=false");

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_specific_target_must_be_nonempty_and_present() {
    if (!load_mock_llm())
        return 1;

    const auto run_invalid_request = [](runanywhere::v1::ToolCallingSessionCreateRequest request,
                                        const std::string& expected_message, const char* label) {
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, label);

        CHECK(out.status == RAC_ERROR_INVALID_ARGUMENT,
              "invalid SPECIFIC request buffer carries INVALID_ARGUMENT");
        CHECK(out.error_message && expected_message == out.error_message,
              "invalid SPECIFIC request buffer carries deterministic message");
        CHECK(exec.invocation_count == 0, "invalid SPECIFIC request never invokes executor");
        rac_proto_buffer_free(&out);
    };

    auto empty_target = make_request("Use a specific tool.");
    empty_target.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC);
    run_invalid_request(empty_target, "tool_choice=SPECIFIC requires a non-empty forced_tool_name",
                        "SPECIFIC without target is rejected");

    auto missing_target = make_request("Use the missing tool.");
    missing_target.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC);
    missing_target.mutable_options()->set_forced_tool_name("missing_tool");
    run_invalid_request(missing_target,
                        "tool_choice=SPECIFIC target is not present in request.tools: missing_tool",
                        "SPECIFIC target absent from tools is rejected");
    CHECK(generate_calls() == 0, "invalid SPECIFIC requests fail before generation");

    cleanup_environment();
    return 0;
}

int test_specific_and_required_reject_initial_no_call() {
    if (!load_mock_llm())
        return 1;

    const auto run_required_choice = [](runanywhere::v1::ToolChoiceMode mode,
                                        const std::string& expected_message, const char* label) {
        set_responses({"I decided not to call a tool."});
        auto request = make_request("A tool call is mandatory.", /*max_tool_calls=*/1);
        request.mutable_options()->set_tool_choice(mode);
        if (mode == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC) {
            request.mutable_options()->set_forced_tool_name("get_weather");
        }
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, label);

        runanywhere::v1::ToolCallingResult result;
        if (out.data && out.size > 0) {
            (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
        }
        CHECK(!result.is_complete(), "required no-call response is not successful");
        CHECK(result.error_code() == RAC_ERROR_VALIDATION_FAILED,
              "required no-call response carries validation failure");
        CHECK(result.error_message() == expected_message,
              "required no-call response carries deterministic policy message");
        CHECK(exec.invocation_count == 0, "required no-call response never invokes executor");
        rac_proto_buffer_free(&out);
    };

    run_required_choice(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC,
                        "tool_choice=SPECIFIC requires a tool call",
                        "SPECIFIC no-call returns a result-level policy failure");
    run_required_choice(runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED,
                        "tool_choice=REQUIRED requires a tool call",
                        "REQUIRED no-call returns a result-level policy failure");

    cleanup_environment();
    return 0;
}

int test_search_web_synthesis_is_current_compact_and_attributed() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"search_web","arguments":{"query":"current Google Play target API requirement for new mobile apps"}}</tool_call>)",
        "For new mobile apps and updates, the currently effective requirement is API 35.",
    });

    auto request = make_request(
        "Use search_web to find the current Google Play target API requirement for a new mobile "
        "app. Include a source URL.");
    request.mutable_options()->clear_tools();
    *request.mutable_options()->add_tools() = make_search_web_tool();
    // max_tokens was deleted outright from this request with no replacement
    // home (idl/tool_calling.proto, llm-tool-options-no-shadow); the
    // synthesis turn now runs at the GenerationState/RAC_LLM_OPTIONS_DEFAULT
    // token budget instead of a caller-supplied concise-answer cap.
    request.mutable_options()->set_disable_thinking(true);
    request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC);
    request.mutable_options()->set_forced_tool_name("search_web");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    {
        std::lock_guard<std::mutex> lg(exec.mu);
        exec.result_jsons.emplace_back(R"({
          "query":"current Google Play target API requirement for new mobile apps",
          "source_url":"https://developer.android.com/google/play/requirements/target-sdk",
          "summary":"From August 31, 2024, existing mobile apps need API 34 for availability.",
          "related_results":[
            {"title":"2025 requirement","text":"From August 31, 2025, new mobile apps and updates must target API 35.","url":"https://developer.android.com/google/play/requirements/target-sdk#mobile-2025"},
            {"title":"2026 announcement","text":"From August 31, 2026, new mobile apps and updates must target API 36.","url":"https://developer.android.com/google/play/requirements/target-sdk#mobile-2026"},
            {"title":"discard me","text":"Must not crowd synthesis.","url":"https://example.com/discard"}
          ]
        })");
    }
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "search_web run_loop returns RAC_SUCCESS");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.text().find("API 35") != std::string::npos,
          "search synthesis keeps the currently effective answer");
    CHECK(result.text().find("API 34") == std::string::npos,
          "search synthesis does not surface the old-scope requirement");
    CHECK(result.text().find(
              "Source: https://developer.android.com/google/play/requirements/target-sdk") !=
              std::string::npos,
          "native result boundary appends the primary source URL verbatim");
    CHECK(generate_calls() == 2, "search request keeps decision and synthesis separate");

    const auto captures = generation_captures();
    CHECK(captures.size() == 2, "search request captured decision plus synthesis");
    if (captures.size() == 2) {
        CHECK(captures[0].max_tokens == 192,
              "search decision keeps independent 192-token safety ceiling");
        // max_tokens has no request-level home anymore (deleted outright,
        // idl/tool_calling.proto) — synthesis now runs at the default budget.
        CHECK(captures[1].max_tokens == 512, "search synthesis uses the default token budget");
        CHECK(captures[1].disable_thinking, "search synthesis disables thinking");
        CHECK(captures[1].prompt.find("Current UTC date:") != std::string::npos,
              "search synthesis receives the current UTC date");
        CHECK(captures[1].prompt.find("policy effective on the current date") != std::string::npos,
              "search synthesis resolves dated evidence against the current policy");
        CHECK(captures[1].prompt.find("source_url verbatim") != std::string::npos,
              "search synthesis requires verbatim source attribution");
        CHECK(captures[1].prompt.find("API 34") != std::string::npos &&
                  captures[1].prompt.find("API 35") != std::string::npos &&
                  captures[1].prompt.find("API 36") != std::string::npos,
              "search synthesis retains conflicting dated evidence needed for resolution");
        CHECK(captures[1].prompt.find("discard me") == std::string::npos,
              "search synthesis drops excess related evidence");
        CHECK(captures[1].prompt.size() < 2600,
              "search synthesis prompt stays bounded for a 1K model context");
    }

    rac_proto_buffer_free(&out);
    // Attribution belongs in the tool result, never after a JSON answer.
    for (bool include : {true, false}) {
        set_responses({
            R"(<tool_call>{"tool":"search_web","arguments":{"query":"target API"}}</tool_call>)",
            R"("API 35")",
        });
        request.mutable_structured_output()->set_schema(R"({"type":"string"})");
        request.mutable_structured_output()->set_include_schema_in_prompt(include);
        serialize(request, &bytes);
        ExecutorState search;
        search.result_jsons.emplace_back(
            R"({"source_url":"https://example.com/api","summary":"API 35"})");
        rac_proto_buffer_init(&out);
        CHECK(run_loop(bytes.data(), bytes.size(), executor_callback, &search, &out) == RAC_SUCCESS,
              "structured search succeeds");
        runanywhere::v1::ToolCallingResult answer;
        CHECK(answer.ParseFromArray(out.data, static_cast<int>(out.size)) &&
                  answer.text() == R"("API 35")" && answer.tool_results_size() == 1 &&
                  answer.tool_results(0).result_json().find("https://example.com/api") !=
                      std::string::npos,
              "structured search preserves the JSON string and source metadata");
        const auto turns = generation_captures();
        if (include) {
            CHECK(turns.size() == 2 &&
                      turns.back().system_prompt.find(R"({"type":"string"})") !=
                          std::string::npos &&
                      turns.back().system_prompt.find("Start with {") == std::string::npos,
                  "string schemas receive guidance without object delimiters");
        }
        rac_proto_buffer_free(&out);
    }
    cleanup_environment();
    return 0;
}

int test_tool_name_mentions_do_not_force_execution() {
    if (!load_mock_llm())
        return 1;
    set_responses({"I will explain calculate without calling it."});

    auto request = make_request("Do not call calculate. Explain what calculate does.");
    *request.mutable_options()->add_tools() = make_calculate_tool();
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "negated tool-name mention returns success");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.tool_calls_size() == 0, "negated mention records no tool call");
    CHECK(result.tool_results_size() == 0, "negated mention records no tool result");
    CHECK(exec.invocation_count == 0, "negated mention never invokes executor");

    const auto captures = generation_captures();
    CHECK(captures.size() == 1, "negated mention uses one AUTO generation");
    if (captures.size() == 1) {
        // max_tokens/temperature have no request-level home anymore (deleted
        // outright, idl/tool_calling.proto) — make_request() no longer sets
        // them, so this AUTO generation runs at GenerationState's defaults.
        CHECK(captures[0].max_tokens == 512, "AUTO generation uses the default token budget");
        CHECK(captures[0].temperature == 0.0f, "AUTO generation uses the default (greedy) temperature");
        CHECK(captures[0].prompt.find("get_weather") != std::string::npos,
              "AUTO prompt keeps all registered tools");
        CHECK(captures[0].prompt.find("calculate") != std::string::npos,
              "AUTO prompt keeps mentioned tool without forcing it");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_max_tool_calls_capped() {
    if (!load_mock_llm())
        return 1;
    // max_tool_calls limits host side effects, not generation turns. Commons
    // executes two calls, removes tools from the final follow-up prompt, and
    // still performs the synthesis turn.
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"A"}}</tool_call>)",
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"B"}}</tool_call>)",
        "Final answer after two tool calls.",
    });

    auto request = make_request("weather everywhere", /*max_tool_calls=*/2);
    request.mutable_options()->set_keep_tools_available(true);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    exec.result_jsons = {R"({"city":"A"})", R"({"city":"B"})"};
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "run_loop returns RAC_SUCCESS");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.iterations_used() == 3,
          "two tool calls plus final synthesis use three generations");
    CHECK(result.tool_calls_size() == 2, "two tool_calls recorded");
    CHECK(result.tool_results_size() == 2, "two tool_results recorded");
    CHECK(exec.invocation_count == 2, "executor invoked twice");
    CHECK(generate_calls() == 3, "generate runs final synthesis after second tool");
    CHECK(result.text() == "Final answer after two tool calls.",
          "final synthesis text is preserved");
    const auto prompts = generation_captures();
    CHECK(prompts.size() == 3, "three prompts captured");
    if (prompts.size() == 3) {
        CHECK(prompts[2].prompt.find("\"city\":\"A\"") != std::string::npos,
              "final prompt includes first tool result");
        CHECK(prompts[2].prompt.find("\"city\":\"B\"") != std::string::npos,
              "final prompt includes second tool result");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_max_tool_calls_blocks_extra_side_effect() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"A"}}</tool_call>)",
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"B"}}</tool_call>)",
    });

    auto request = make_request("weather twice", /*max_tool_calls=*/1);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "limit violation is returned in the result envelope");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.error_code() == RAC_ERROR_VALIDATION_FAILED,
          "extra tool request is rejected at the policy boundary");
    CHECK(result.tool_calls_size() == 1, "only the authorized tool call is recorded");
    CHECK(exec.invocation_count == 1, "extra tool request never reaches the executor");

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_forced_choice_grammar_drops_at_budget() {
    for (const auto mode : {runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED,
                            runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC}) {
        if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
            return 1;
        set_responses({
            R"([get_weather(location="Tokyo")])",
            R"([get_weather(location="Osaka")])",
            "The weather is sunny in both cities.",
        });

        auto request = make_request("Weather in Tokyo and Osaka?", /*max_tool_calls=*/2);
        request.mutable_options()->set_keep_tools_available(true);
        request.mutable_options()->set_tool_choice(mode);
        if (mode == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC) {
            request.mutable_options()->set_forced_tool_name("get_weather");
        }
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);

        ExecutorState exec;
        exec.result_jsons = {R"({"temp":25})", R"({"temp":20})"};
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "forced budget run_loop returns RAC_SUCCESS");

        runanywhere::v1::ToolCallingResult result;
        if (out.data && out.size > 0) {
            (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
        }
        CHECK(result.is_complete(), "forced budget run_loop completes with an answer");
        CHECK(result.tool_calls_size() == 2, "forced budget run_loop records two calls");
        CHECK(result.text() == "The weather is sunny in both cities.",
              "forced budget run_loop preserves the final answer");
        CHECK(exec.invocation_count == 2, "forced budget run_loop executes two calls");

        const auto captures = generation_captures();
        CHECK(captures.size() == 3, "forced budget run_loop runs three generations");
        if (captures.size() == 3) {
            CHECK(captures[0].grammar == "toolcall:get_weather",
                  "forced budget run_loop constrains the initial turn");
            CHECK(captures[1].grammar == "toolcall:get_weather",
                  "forced budget run_loop keeps the grammar while budget remains");
            CHECK(captures[2].grammar.empty(),
                  "forced budget run_loop drops the grammar at the budget");
            CHECK(captures[2].prompt.find("You may use another tool") == std::string::npos,
                  "forced budget final prompt does not invite another call");
        }
        rac_proto_buffer_free(&out);
    }
    cleanup_environment();
    return 0;
}

int test_auto_execute_false_returns_call_without_side_effect() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"A"}}</tool_call>)",
    });
    auto request = make_request("weather");
    request.mutable_options()->set_auto_execute(false);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);
    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc =
        run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "manual execution request succeeds");
    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(!result.is_complete(), "manual execution result remains incomplete");
    CHECK(result.tool_calls_size() == 1, "manual execution returns parsed tool call");
    CHECK(result.tool_results_size() == 0, "manual execution returns no tool result");
    CHECK(exec.invocation_count == 0, "manual execution never invokes host executor");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_auto_execute_unset_defaults_to_true_and_executes() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        "The weather in Tokyo is sunny, 25C.",
    });

    runanywhere::v1::ToolCallingSessionCreateRequest request;
    request.set_prompt("What's the weather in Tokyo?");
    *request.mutable_options()->add_tools() = make_weather_tool();
    request.mutable_options()->set_format(runanywhere::v1::TOOL_CALL_FORMAT_NAME_JSON);
    // Note: request.mutable_options()->set_auto_execute is intentionally NOT called.
    CHECK(!request.options().has_auto_execute(), "auto_execute field is unset");

    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    {
        std::lock_guard<std::mutex> lg(exec.mu);
        exec.result_jsons.emplace_back(R"({"temp":25,"condition":"sunny"})");
    }
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc =
        run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "unset auto_execute request succeeds");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.is_complete() == true, "unset auto_execute result completes");
    CHECK(result.tool_calls_size() == 1, "unset auto_execute records tool call");
    CHECK(result.tool_results_size() == 1, "unset auto_execute records tool result");
    CHECK(result.iterations_used() == 2, "iterations_used == 2");
    CHECK(result.text().find("sunny") != std::string::npos, "final text has sunny");
    CHECK(exec.invocation_count == 1, "executor invoked once when auto_execute is unset (default true)");
    if (!exec.received_calls.empty()) {
        CHECK(exec.received_calls[0].name() == "get_weather", "executor saw correct name");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_validation_failure_short_circuits() {
    if (!load_mock_llm())
        return 1;
    // Tool name that is NOT in the request's tool list should fail validation
    // before the executor is invoked.
    set_responses({
        R"(<tool_call>{"tool":"unknown_tool","arguments":{}}</tool_call>)",
    });

    auto request = make_request("call missing tool");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "run_loop returns RAC_SUCCESS (failed result inside)");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.tool_calls_size() == 1, "one tool_call recorded");
    CHECK(result.tool_results_size() == 1, "one failed tool_result recorded");
    CHECK(exec.invocation_count == 0, "executor NOT invoked");
    if (result.tool_results_size() > 0) {
        // ToolResult.success -> is_error is a POLARITY INVERSION
        // (idl/tool_calling.proto): a failed result is is_error == true.
        CHECK(result.tool_results(0).is_error() == true, "tool_result.is_error == true");
        CHECK(!result.tool_results(0).error().empty(), "tool_result has error message");
    }
    CHECK(result.error_code() == RAC_ERROR_VALIDATION_FAILED, "error_code = VALIDATION_FAILED");

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_executor_result_contract_is_fail_closed() {
    if (!load_mock_llm())
        return 1;

    struct Case {
        rac_tool_execute_callback_fn callback;
        int32_t expected_code;
        const char* label;
    };
    const Case cases[] = {
        {empty_executor_callback, RAC_ERROR_DECODING_ERROR, "empty ToolResult rejected"},
        {malformed_executor_callback, RAC_ERROR_DECODING_ERROR, "malformed ToolResult rejected"},
        {status_error_executor_callback, RAC_ERROR_INTERNAL, "error buffer status honored"},
        {mismatched_executor_callback, RAC_ERROR_VALIDATION_FAILED,
         "mismatched ToolResult identity rejected"},
    };

    for (const auto& test_case : cases) {
        set_responses({
            R"(<tool_call>{"tool":"get_weather","arguments":{"location":"A"}}</tool_call>)",
        });
        auto request = make_request("weather");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), test_case.callback, nullptr,
                                         &out);
        CHECK(rc == RAC_SUCCESS, "executor contract failure uses result envelope");
        runanywhere::v1::ToolCallingResult result;
        if (out.data && out.size > 0) {
            (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
        }
        CHECK(result.error_code() == test_case.expected_code, test_case.label);
        CHECK(result.tool_results_size() == 1, "failed executor result is recorded once");
        if (result.tool_results_size() == 1) {
            // ToolResult.success -> is_error is a POLARITY INVERSION
            // (idl/tool_calling.proto): a failed result IS an error.
            CHECK(result.tool_results(0).is_error(), "failed executor result is an error");
            CHECK(!result.tool_results(0).error().empty(),
                  "failed executor result has a deterministic error");
        }
        rac_proto_buffer_free(&out);
    }

    struct ErrorCase {
        const char* raw;
        const char* expected;
    };
    const ErrorCase errors[] = {
        {"failed_\xFF", "failed_\xEF\xBF\xBD"},
        {"failed_\xC3(", "failed_\xEF\xBF\xBD("},
        {"failed_\x80", "failed_\xEF\xBF\xBD"},
        {"failed_\xC0\xAF", "failed_\xEF\xBF\xBD\xEF\xBF\xBD"},
        {"failed_\xED\xA0\x80", "failed_\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"},
        {"failed_\xF4\x90\x80\x80", "failed_\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"},
        {"failed_\xE2\x82", "failed_\xEF\xBF\xBD\xEF\xBF\xBD"},
        {"failed_\xF0\x9F\x98", "failed_\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"},
        {"failed_ascii", "failed_ascii"},
        {"failed_東京_😀", "failed_東京_😀"},
    };
    struct ErrorState {
        const char* message;
        rac_result_t callback_status;
        int calls = 0;
    };
    const auto error_callback = [](const uint8_t*, size_t, rac_proto_buffer_t* out,
                                   void* user_data) -> rac_result_t {
        auto& state = *static_cast<ErrorState*>(user_data);
        ++state.calls;
        (void)rac_proto_buffer_set_error(out, RAC_ERROR_INTERNAL, state.message);
        return state.callback_status;
    };
    for (const auto callback_status : {RAC_ERROR_INTERNAL, RAC_SUCCESS}) {
        for (const auto& error : errors) {
            set_responses({
                R"(<tool_call>{"tool":"get_weather","arguments":{"location":"A"}}</tool_call>)",
            });
            auto request = make_request("weather");
            std::vector<uint8_t> bytes;
            serialize(request, &bytes);
            ErrorState state{error.raw, callback_status};
            rac_proto_buffer_t out;
            rac_proto_buffer_init(&out);
            const auto rc = run_loop(bytes.data(), bytes.size(), error_callback, &state, &out);
            CHECK(rc == RAC_SUCCESS, "executor error uses result envelope");
            CHECK(state.calls == 1, "failing executor invoked once");
            runanywhere::v1::ToolCallingResult result;
            const bool decoded =
                out.data && result.ParseFromArray(out.data, static_cast<int>(out.size));
            CHECK(decoded, "executor error envelope contains valid UTF-8");
            CHECK(result.error_code() == RAC_ERROR_INTERNAL, "executor error code preserved");
            CHECK(!result.is_complete(), "executor failure leaves run incomplete");
            CHECK(result.error_message() == error.expected, "final error message repaired exactly");
            CHECK(result.tool_results_size() == 1, "one executor failure recorded");
            if (result.tool_results_size() == 1) {
                CHECK(result.tool_results(0).is_error(), "executor failure remains an error");
                CHECK(result.tool_results(0).error() == error.expected,
                      "recorded tool error repaired exactly");
            }
            rac_proto_buffer_free(&out);
        }
    }

    cleanup_environment();
    return 0;
}

// ---------------------------------------------------------------------------
// A11: prior conversation history threading
// (ToolCallingSessionCreateRequest.history, tool_calling.proto field 19).
// run_loop_impl copies request.history() into ctx.generation.history and
// run_generate_once flattens it into rac_llm_options_t.history / n_history for
// EVERY generate in the loop.
// ---------------------------------------------------------------------------

int test_history_flows_to_options_history() {
    if (!load_mock_llm())
        return 1;
    set_responses({"Direct answer, no tool needed."});

    auto request = make_request("What about tomorrow?");
    // Even-length, pre-alternated [user0, asst0, user1, asst1]. The current turn
    // travels as `prompt` and must NOT appear in history.
    add_history_turn(request, runanywhere::v1::MESSAGE_ROLE_USER, "What's the weather in Tokyo?");
    add_history_turn(request, runanywhere::v1::MESSAGE_ROLE_ASSISTANT, "It is sunny, 25C.");
    add_history_turn(request, runanywhere::v1::MESSAGE_ROLE_USER, "And in Osaka?");
    add_history_turn(request, runanywhere::v1::MESSAGE_ROLE_ASSISTANT, "Cloudy, 22C.");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "history run_loop returns RAC_SUCCESS");

    const auto captures = generation_captures();
    CHECK(captures.size() == 1, "no-tool history request generates once");
    if (captures.size() == 1) {
        CHECK(captures[0].n_history == 4, "options.n_history matches request.history size");
        const std::vector<std::string> expected = {"What's the weather in Tokyo?",
                                                    "It is sunny, 25C.", "And in Osaka?",
                                                    "Cloudy, 22C."};
        CHECK(captures[0].history == expected, "history forwarded verbatim, in order");
        CHECK(captures[0].prompt.find("What about tomorrow?") != std::string::npos,
              "current turn still travels as the prompt");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_history_threads_into_decision_and_followup_generates() {
    if (!load_mock_llm())
        return 1;
    // One tool call then a synthesis turn: history must reach BOTH generates
    // (the tool-decision generate copies ctx.generation; the follow-up generate
    // copies ctx which carries ctx.generation).
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        "The weather in Tokyo is sunny, 25C.",
    });

    auto request = make_request("What's the weather in Tokyo?");
    add_history_turn(request, runanywhere::v1::MESSAGE_ROLE_USER, "Hi");
    add_history_turn(request, runanywhere::v1::MESSAGE_ROLE_ASSISTANT, "Hello! How can I help?");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    {
        std::lock_guard<std::mutex> lg(exec.mu);
        exec.result_jsons.emplace_back(R"({"temp":25,"condition":"sunny"})");
    }
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "history+tool run_loop returns RAC_SUCCESS");

    const auto captures = generation_captures();
    CHECK(captures.size() == 2, "tool call plus synthesis generate twice");
    const std::vector<std::string> expected = {"Hi", "Hello! How can I help?"};
    if (captures.size() == 2) {
        CHECK(captures[0].n_history == 2, "decision generate inherits history count");
        CHECK(captures[0].history == expected, "decision generate inherits history verbatim");
        CHECK(captures[1].n_history == 2, "follow-up synthesis generate inherits history count");
        CHECK(captures[1].history == expected, "follow-up synthesis generate inherits history");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_odd_length_history_drops_trailing_turn() {
    if (!load_mock_llm())
        return 1;
    set_responses({"Answer."});

    auto request = make_request("Follow-up question.");
    // Odd count: a trailing user turn with no assistant reply. The loop drops the
    // last entry so the positional [user,asst,...] alignment stays intact.
    add_history_turn(request, runanywhere::v1::MESSAGE_ROLE_USER, "First user turn");
    add_history_turn(request, runanywhere::v1::MESSAGE_ROLE_ASSISTANT, "First assistant reply");
    add_history_turn(request, runanywhere::v1::MESSAGE_ROLE_USER, "Dangling user turn with no reply");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "odd-history run_loop returns RAC_SUCCESS");

    const auto captures = generation_captures();
    CHECK(captures.size() == 1, "odd-history request generates once");
    if (captures.size() == 1) {
        CHECK(captures[0].n_history == 2, "odd history is trimmed to an even count");
        const std::vector<std::string> expected = {"First user turn", "First assistant reply"};
        CHECK(captures[0].history == expected, "trailing unpaired user turn is dropped");
        CHECK(std::find(captures[0].history.begin(), captures[0].history.end(),
                        "Dangling user turn with no reply") == captures[0].history.end(),
              "dropped turn never reaches the backend");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_empty_history_yields_no_options_history() {
    if (!load_mock_llm())
        return 1;
    set_responses({"Single-turn answer."});

    // make_request adds no history; single-turn callers must not accidentally
    // send a non-null history pointer or a positive n_history.
    auto request = make_request("Just a single-turn question.");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "empty-history run_loop returns RAC_SUCCESS");

    const auto captures = generation_captures();
    CHECK(captures.size() == 1, "empty-history request generates once");
    if (captures.size() == 1) {
        CHECK(captures[0].n_history == 0, "no history => n_history == 0");
        CHECK(captures[0].history.empty(), "no history => empty options.history");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

int test_null_arguments_return_null_pointer() {
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = run_loop(nullptr, 0, nullptr, nullptr, &out);
    CHECK(rc == RAC_ERROR_NULL_POINTER, "null callback rejected");
    rac_proto_buffer_free(&out);

    rc = run_loop(nullptr, 0, executor_callback, nullptr, nullptr);
    CHECK(rc == RAC_ERROR_NULL_POINTER, "null out_result rejected");

    rac_proto_buffer_init(&out);
    rc = rac_tool_calling_run_loop_proto(nullptr, 0, executor_callback, nullptr, nullptr, nullptr,
                                         &out);
    CHECK(rc == RAC_ERROR_NULL_POINTER, "null handle publication callback rejected");
    return 0;
}

// RUN-80: tools may be OFFERED without being NEEDED. With the neutralized prompt
// (no "ALWAYS use the tool" bias, no hardcoded weather/math few-shot), an
// unrelated question must NOT trigger a call — but the offered tools are still
// advertised, and a non-grammar backend attaches no grammar.
int test_tools_present_but_unused_makes_no_call() {
    if (!load_mock_llm())
        return 1;
    set_responses({"The capital of France is Paris."});

    auto request = make_request("What is the capital of France?");
    *request.mutable_options()->add_tools() = make_calculate_tool();  // weather + calculate offered
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "unused-tools turn returns success");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.is_complete(), "unused-tools turn completes");
    CHECK(result.tool_calls_size() == 0, "no tool call when none is needed");
    CHECK(result.tool_results_size() == 0, "no tool result when none is needed");
    CHECK(result.text() == "The capital of France is Paris.", "plain answer echoed");
    CHECK(exec.invocation_count == 0, "executor not invoked");
    CHECK(generate_calls() == 1, "single generation");

    const auto captures = generation_captures();
    CHECK(captures.size() == 1, "one AUTO generation");
    if (captures.size() == 1) {
        CHECK(captures[0].prompt.find("get_weather") != std::string::npos,
              "offered tools are still advertised (get_weather)");
        CHECK(captures[0].prompt.find("calculate") != std::string::npos,
              "offered tools are still advertised (calculate)");
        CHECK(captures[0].prompt.find("ALWAYS use the tool") == std::string::npos,
              "the aggressive ALWAYS-use-the-tool bias is gone");
        // temperature has no request-level home anymore (deleted outright,
        // idl/tool_calling.proto) — make_request() no longer sets it.
        CHECK(captures[0].temperature == 0.0f, "AUTO uses the default (greedy) temperature");
        CHECK(!captures[0].disable_thinking, "AUTO leaves thinking enabled");
        CHECK(captures[0].grammar.empty(), "non-grammar backend attaches no grammar");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

// RUN-80: tool_choice=NONE strips every tool schema from the prompt and never
// calls, even with multiple tools offered and a benign answer.
int test_none_suppresses_tools_and_never_calls() {
    if (!load_mock_llm())
        return 1;
    set_responses({"Here is a direct answer."});

    auto request = make_request("Answer directly.");
    *request.mutable_options()->add_tools() = make_calculate_tool();
    request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_NONE);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "NONE with tools returns success");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.is_complete(), "NONE completes");
    CHECK(result.error_code() == 0, "NONE plain answer has no policy error");
    CHECK(result.tool_calls_size() == 0, "NONE makes no tool call");
    CHECK(exec.invocation_count == 0, "NONE never invokes executor");

    const auto captures = generation_captures();
    CHECK(captures.size() == 1, "NONE generates once");
    if (captures.size() == 1) {
        CHECK(captures[0].prompt == request.prompt(),
              "NONE suppresses every tool schema even with two tools");
        CHECK(captures[0].grammar.empty(), "NONE attaches no grammar");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

// RUN-80: the QHexRT grammar enhancement is capability-gated. A grammar-capable
// backend (framework == QHEXRT) gets options.grammar="toolcall_opt:<names>" on
// the decision turn; every other engine (llama.cpp/onnx/cloud) gets NONE, so the
// change is a strict no-op for them.
int test_grammar_attached_only_for_grammar_backend() {
    // Grammar-capable backend: expect the ToolCallOptional spec over the live tools.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({"Paris is the capital of France."});
    {
        auto request = make_request("What is the capital of France?");
        *request.mutable_options()->add_tools() = make_calculate_tool();  // tools: get_weather, calculate
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "grammar backend turn succeeds");
        const auto captures = generation_captures();
        CHECK(captures.size() == 1, "grammar backend generates once");
        if (captures.size() == 1) {
            CHECK(captures[0].grammar == "toolcall_opt:get_weather,calculate",
                  "QHexRT gets ToolCallOptional grammar over the live tool set");
        }
        rac_proto_buffer_free(&out);
    }

    // Non-grammar backend (llama.cpp): identical request, zero grammar attached.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP))
        return 1;
    set_responses({"Paris is the capital of France."});
    {
        auto request = make_request("What is the capital of France?");
        *request.mutable_options()->add_tools() = make_calculate_tool();
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "non-grammar backend turn succeeds");
        const auto captures = generation_captures();
        CHECK(captures.size() == 1, "non-grammar backend generates once");
        if (captures.size() == 1) {
            CHECK(captures[0].grammar.empty(),
                  "non-grammar engine gets no grammar (strict no-op)");
        }
        rac_proto_buffer_free(&out);
    }

    cleanup_environment();
    return 0;
}

// RUN-81: disable_thinking is enforced at generation. Engines that do NOT
// self-suppress (llama.cpp/onnx/cloud) get the "/no_think" directive prepended;
// QHexRT (which suppresses natively + strips the token) does NOT. The flag itself
// always reaches the backend, and the post-hoc <think> strip stays universal.
int test_disable_thinking_directive_is_engine_gated() {
    const std::string kNoThink = "/no_think\n";

    // A) Non-native engine (llama.cpp) + disable → flag set AND directive prepended.
    if (!load_mock_llm())
        return 1;
    set_responses({"Plain answer."});
    {
        auto request = make_request("Hi");
        request.mutable_options()->set_disable_thinking(true);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        (void)run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        const auto captures = generation_captures();
        CHECK(captures.size() == 1, "disable+llamacpp generates once");
        if (captures.size() == 1) {
            CHECK(captures[0].disable_thinking, "disable_thinking flag reaches the backend");
            CHECK(captures[0].prompt.rfind(kNoThink, 0) == 0,
                  "llama.cpp gets the /no_think directive prepended");
        }
        rac_proto_buffer_free(&out);
    }

    // B) Default (thinking on) → no flag, no directive.
    if (!load_mock_llm())
        return 1;
    set_responses({"Plain answer."});
    {
        auto request = make_request("Hi");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        (void)run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        const auto captures = generation_captures();
        CHECK(captures.size() == 1, "default generates once");
        if (captures.size() == 1) {
            CHECK(!captures[0].disable_thinking, "default leaves thinking enabled");
            CHECK(captures[0].prompt.rfind(kNoThink, 0) != 0, "default injects no directive");
        }
        rac_proto_buffer_free(&out);
    }

    // C) QHexRT + disable → flag set but directive SKIPPED (native suppression).
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({"Plain answer."});
    {
        auto request = make_request("Hi");
        request.mutable_options()->set_disable_thinking(true);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        (void)run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        const auto captures = generation_captures();
        CHECK(captures.size() == 1, "disable+qhexrt generates once");
        if (captures.size() == 1) {
            CHECK(captures[0].disable_thinking, "disable_thinking flag still reaches QHexRT");
            CHECK(captures[0].prompt.rfind(kNoThink, 0) != 0,
                  "QHexRT skips the /no_think directive (native suppression)");
        }
        rac_proto_buffer_free(&out);
    }

    // D) A model that does not reason + disable → flag set but directive
    // SKIPPED. "/no_think" is the Qwen control token; a model outside that
    // family has no thinking to suppress and reads it as prompt text.
    // Measured on LFM2.5-230M, which answers the injected directive with "\n\n"
    // and stops, turning a caller who only asked not to see reasoning into a
    // one-token empty reply.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP,
                       /*supports_thinking=*/false))
        return 1;
    set_responses({"Plain answer."});
    {
        auto request = make_request("Hi");
        request.mutable_options()->set_disable_thinking(true);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        (void)run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        const auto captures = generation_captures();
        CHECK(captures.size() == 1, "disable+non-thinking model generates once");
        if (captures.size() == 1) {
            CHECK(captures[0].disable_thinking,
                  "disable_thinking flag still reaches a non-thinking model");
            CHECK(captures[0].prompt.find(kNoThink) == std::string::npos,
                  "a model that does not reason receives no /no_think directive");
        }
        rac_proto_buffer_free(&out);
    }

    cleanup_environment();
    return 0;
}

// RUN-80 (review follow-up): tool_choice=NONE must attach NO grammar even on a
// grammar backend — a "chat OR one call" grammar would invite a call the NONE
// policy then rejects. Proves the NONE gate on the grammar path (not just the
// prompt body).
int test_none_attaches_no_grammar_on_grammar_backend() {
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({"Here is a direct answer."});

    auto request = make_request("Answer directly.");
    *request.mutable_options()->add_tools() = make_calculate_tool();
    request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_NONE);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_SUCCESS, "NONE on grammar backend succeeds");

    runanywhere::v1::ToolCallingResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    CHECK(result.is_complete(), "NONE on grammar backend completes");
    CHECK(result.tool_calls_size() == 0, "NONE makes no call");
    const auto captures = generation_captures();
    CHECK(captures.size() == 1, "NONE grammar-backend generates once");
    if (captures.size() == 1) {
        CHECK(captures[0].grammar.empty(),
              "NONE attaches NO grammar on a grammar backend (no invite-then-reject)");
    }

    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

// RUN-80 (review follow-up): grammar constrains the DECISION turn but must be
// dropped on a pure SYNTHESIS turn (a call ran + tools not kept) so the final
// answer is free text; and RETAINED when tools stay available.
int test_grammar_dropped_on_synthesis_turn() {
    // keep_tools_available=false → grammar on turn 0, gone on synthesis turn 1.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        "The weather in Tokyo is sunny.",
    });
    {
        auto request = make_request("Weather in Tokyo?");  // one tool: get_weather
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        {
            std::lock_guard<std::mutex> lg(exec.mu);
            exec.result_jsons.emplace_back(R"({"temp":25})");
        }
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        (void)run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        const auto captures = generation_captures();
        CHECK(captures.size() == 2, "decision + synthesis = two generations");
        if (captures.size() == 2) {
            CHECK(captures[0].grammar == "toolcall_opt:get_weather",
                  "decision turn is grammar-constrained");
            CHECK(captures[1].grammar.empty(), "synthesis turn is unconstrained");
        }
        rac_proto_buffer_free(&out);
    }

    // keep_tools_available=true → grammar persists on the follow-up turn.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        "The weather in Tokyo is sunny.",
    });
    {
        auto request = make_request("Weather in Tokyo?");
        request.mutable_options()->set_keep_tools_available(true);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        {
            std::lock_guard<std::mutex> lg(exec.mu);
            exec.result_jsons.emplace_back(R"({"temp":25})");
        }
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        (void)run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        const auto captures = generation_captures();
        CHECK(captures.size() == 2, "keep-tools decision + follow-up = two generations");
        if (captures.size() == 2) {
            CHECK(captures[1].grammar == "toolcall_opt:get_weather",
                  "grammar persists on the follow-up when tools stay available");
        }
        rac_proto_buffer_free(&out);
    }

    cleanup_environment();
    return 0;
}

// RUN-80: the tool-decision system hint (device-proven to stop small-model over-calling)
// is appended on the AUTO decision path for EVERY engine (a universal abstention
// instruction, not a QHexRT quirk), PRESERVES any caller system prompt, and is withheld
// when a call is forced (REQUIRED/SPECIFIC), tools are vetoed (NONE), or on a pure
// synthesis turn. Framework is irrelevant here, so the default (llama.cpp) mock is used.
int test_tool_decision_hint_gated_on_auto_path() {
    const std::string kHint = "call a tool only when the user's request genuinely requires it";

    // A) AUTO + tools, no caller system prompt → hint is the whole system prompt.
    if (!load_mock_llm())
        return 1;
    set_responses({"The capital of France is Paris."});
    {
        auto request = make_request("What is the capital of France?");
        *request.mutable_options()->add_tools() = make_calculate_tool();
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "AUTO turn succeeds");
        const auto captures = generation_captures();
        CHECK(captures.size() == 1, "AUTO generates once");
        if (captures.size() == 1) {
            CHECK(captures[0].system_prompt.find(kHint) != std::string::npos,
                  "AUTO path carries the tool-decision hint");
        }
        rac_proto_buffer_free(&out);
    }

    // B) AUTO + tools + caller system prompt → caller content preserved, hint appended after.
    if (!load_mock_llm())
        return 1;
    set_responses({"The capital of France is Paris."});
    {
        auto request = make_request("What is the capital of France?");
        *request.mutable_options()->add_tools() = make_calculate_tool();
        request.mutable_options()->set_system_prompt("You are Halo, a concise assistant.");
        request.mutable_structured_output()->set_schema(R"({"type":"object"})");
        request.mutable_structured_output()->set_include_schema_in_prompt(false);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "AUTO+sys turn succeeds");
        const auto captures = generation_captures();
        CHECK(captures.size() == 1, "AUTO+sys generates once");
        if (captures.size() == 1) {
            const auto caller_pos = captures[0].system_prompt.find("You are Halo");
            const auto hint_pos = captures[0].system_prompt.find(kHint);
            CHECK(caller_pos != std::string::npos, "caller system prompt is preserved");
            CHECK(hint_pos != std::string::npos, "tool-decision hint is appended");
            CHECK(captures[0].system_prompt.find("JSON generator") == std::string::npos,
                  "explicit opt-out skips schema instructions and extra synthesis");
            CHECK(caller_pos < hint_pos, "caller content precedes the appended hint");
        }
        rac_proto_buffer_free(&out);
    }

    // C) NONE → tools suppressed, no hint.
    if (!load_mock_llm())
        return 1;
    set_responses({"Here is a direct answer."});
    {
        auto request = make_request("Answer directly.");
        request.mutable_structured_output()->set_schema(R"({"type":"object"})");
        request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_NONE);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "NONE turn succeeds");
        const auto captures = generation_captures();
        CHECK(captures.size() == 1, "NONE generates once");
        if (captures.size() == 1) {
            CHECK(captures[0].system_prompt.find("JSON generator") != std::string::npos,
                  "NONE is a final answer on the first generation");
            CHECK(captures[0].system_prompt.find(kHint) == std::string::npos,
                  "NONE withholds the tool-decision hint (tools suppressed)");
        }
        rac_proto_buffer_free(&out);
    }

    // D) REQUIRED → a call is forced, so the abstention hint is withheld on the decision turn.
    if (!load_mock_llm())
        return 1;
    set_responses({"I decided not to call a tool."});
    {
        auto request = make_request("A tool call is mandatory.", /*max_tool_calls=*/1);
        request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "REQUIRED turn returns a result");
        const auto captures = generation_captures();
        CHECK(captures.size() >= 1, "REQUIRED generates at least once");
        if (!captures.empty()) {
            CHECK(captures[0].system_prompt.find(kHint) == std::string::npos,
                  "REQUIRED withholds the abstention hint (a call is forced)");
        }
        rac_proto_buffer_free(&out);
    }

    // E) Synthesis turn (a call ran, tools not kept) → the follow-up turn has no hint.
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        R"({"temp":25})",
    });
    {
        auto request = make_request("Weather in Tokyo?");
        request.mutable_options()->set_system_prompt("Caller context");
        request.mutable_structured_output()->set_schema(R"({"type":"object"})");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        {
            std::lock_guard<std::mutex> lg(exec.mu);
            exec.result_jsons.emplace_back(R"({"temp":25})");
        }
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        (void)run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        const auto captures = generation_captures();
        CHECK(captures.size() == 2, "decision + synthesis = two generations");
        if (captures.size() == 2) {
            CHECK(captures[0].prompt.find("Caller context") == std::string::npos &&
                      captures[1].prompt.find("Caller context") == std::string::npos,
                  "caller prompt is only sent through the engine system channel");
            CHECK(captures[0].system_prompt.find("Caller context") == 0 &&
                      captures[0].system_prompt.find("JSON generator") == std::string::npos,
                  "tool decision keeps caller context without JSON-only instructions");
            const auto schema = captures[1].system_prompt.find(R"({"type":"object"})");
            CHECK(captures[1].system_prompt.find("Caller context") == 0 &&
                      schema != std::string::npos &&
                      schema == captures[1].system_prompt.rfind(R"({"type":"object"})"),
                  "synthesis includes schema once after caller context");
            CHECK(captures[0].system_prompt.find(kHint) != std::string::npos,
                  "decision turn carries the hint");
            CHECK(captures[1].system_prompt.find(kHint) == std::string::npos,
                  "synthesis turn drops the hint (no tool decision to make)");
        }
        rac_proto_buffer_free(&out);
    }

    // A nullable scalar answer cannot satisfy an object-only prompt.
    if (!load_mock_llm())
        return 1;
    {
        const std::string schema = R"({"anyOf":[{"type":"string"},{"type":"null"}]})";
        auto request = make_request("Return a name if known.");
        request.mutable_structured_output()->set_schema(schema);
        set_responses({"No tools needed.", "null"});
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        CHECK(run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out) == RAC_SUCCESS,
              "nullable scalar generation succeeds");
        const auto turns = generation_captures();
        CHECK(turns.size() == 2 && turns.front().system_prompt.find(schema) == std::string::npos &&
                  turns.back().system_prompt.find(schema) != std::string::npos &&
                  turns.back().system_prompt.find("JSON value") != std::string::npos &&
                  turns.back().system_prompt.find("Start with {") == std::string::npos,
              "only the final turn receives nullable scalar guidance");
        rac_proto_buffer_free(&out);
    }

    // F) AUTO declines a call. The final JSON can itself look like a tool invocation.
    if (!load_mock_llm())
        return 1;
    const std::string answer = R"({"tool":"get_weather","arguments":{"location":"Tokyo"}})";
    set_responses({"No tools needed.", answer});
    {
        auto request = make_request("Describe a tool.");
        request.mutable_options()->set_system_prompt("Custom tool instructions");
        request.mutable_options()->set_replace_system_prompt(true);
        request.mutable_structured_output()->set_schema(R"({"type":"object"})");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        CHECK(run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out) == RAC_SUCCESS,
              "AUTO abstention succeeds");
        const auto captures = generation_captures();
        CHECK(captures.size() == 2, "abstention triggers one schema answer");
        if (captures.size() == 2) {
            CHECK(captures[0].prompt == "User: Describe a tool." &&
                      captures[0].system_prompt.find("Custom tool instructions") == 0,
                  "replacement mode omits the tool body and preserves the system prompt");
            CHECK(captures[1].prompt == request.prompt() &&
                      captures[1].system_prompt.find("JSON generator") != std::string::npos,
                  "tools are removed on the final turn");
        }
        runanywhere::v1::ToolCallingResult result;
        CHECK(result.ParseFromArray(out.data, static_cast<int>(out.size)) &&
                  result.text() == answer && result.is_complete() && exec.invocation_count == 0,
              "final JSON is data even when it resembles a tool call");
        rac_proto_buffer_free(&out);
    }

    cleanup_environment();
    return 0;
}

// RUN-81: the post-hoc <think> strip is universal — thinking content never leaks
// into the final answer regardless of engine or the disable flag.
int test_thinking_content_stripped_from_answer() {
    if (!load_mock_llm())
        return 1;
    set_responses({"<think>secret plan</think>Visible answer."});
    {
        auto request = make_request("Hi");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        (void)run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        runanywhere::v1::ToolCallingResult result;
        if (out.data && out.size > 0) {
            (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
        }
        CHECK(result.text().find("secret") == std::string::npos, "thinking content stripped");
        CHECK(result.text().find("Visible") != std::string::npos, "visible answer preserved");
        rac_proto_buffer_free(&out);
    }

    cleanup_environment();
    return 0;
}

#endif  // RAC_HAVE_PROTOBUF

}  // namespace

// RUN-80 (grammar-engage): on a grammar backend (QHexRT) the tool prompt is BUILT in the
// bare-Pythonic `[name(args)]` format the toolcall_opt grammar enforces, and a bare reply
// PARSES back into a tool call — so the grammar actually engages end-to-end. Non-grammar
// engines are byte-for-byte unchanged (DEFAULT `<tool_call>` build + parse). A plain-text
// reply on a grammar backend abstains (no tool call).
int test_grammar_backend_bare_pythonic_end_to_end() {
    // QHexRT: bare-Pythonic prompt + a bare [name(args)] reply parses.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({"[get_weather(location=\"Tokyo\")]", "The weather in Tokyo is sunny."});
    {
        auto request = make_request("Weather in Tokyo?");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        {
            std::lock_guard<std::mutex> lg(exec.mu);
            exec.result_jsons.emplace_back(R"({"temp":25})");
        }
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "grammar backend turn succeeds");
        const auto captures = generation_captures();
        CHECK(!captures.empty(), "grammar backend generated at least once");
        if (!captures.empty()) {
            CHECK(captures[0].prompt.find("[tool_name(") != std::string::npos,
                  "grammar backend builds a bare-Pythonic prompt");
            CHECK(captures[0].prompt.find("<tool_call>") == std::string::npos,
                  "grammar backend prompt carries no <tool_call> tag");
        }
        runanywhere::v1::ToolCallingResult result;
        if (out.data && out.size > 0) {
            (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
        }
        CHECK(result.tool_calls_size() >= 1, "bare [name(args)] reply parsed into a tool call");
        if (result.tool_calls_size() >= 1) {
            CHECK(result.tool_calls(0).name() == "get_weather", "parsed the get_weather call");
            CHECK(result.tool_calls(0).arguments_json().find("Tokyo") != std::string::npos,
                  "parsed the Tokyo argument");
        }
        rac_proto_buffer_free(&out);
    }

    // llama.cpp: DEFAULT <tool_call> prompt + reply, unchanged.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP))
        return 1;
    set_responses({R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
                   "The weather in Tokyo is sunny."});
    {
        auto request = make_request("Weather in Tokyo?");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        {
            std::lock_guard<std::mutex> lg(exec.mu);
            exec.result_jsons.emplace_back(R"({"temp":25})");
        }
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "non-grammar backend turn succeeds");
        const auto captures = generation_captures();
        CHECK(!captures.empty(), "non-grammar backend generated at least once");
        if (!captures.empty()) {
            CHECK(captures[0].prompt.find("<tool_call>") != std::string::npos,
                  "non-grammar backend keeps the DEFAULT <tool_call> prompt");
            CHECK(captures[0].prompt.find("[tool_name(") == std::string::npos,
                  "non-grammar backend does NOT get the bare-Pythonic prompt");
        }
        runanywhere::v1::ToolCallingResult result;
        if (out.data && out.size > 0) {
            (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
        }
        CHECK(result.tool_calls_size() >= 1, "default <tool_call> reply still parsed");
        rac_proto_buffer_free(&out);
    }

    // QHexRT abstains: a plain-text reply yields no tool call (grammar allows free chat).
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({"The capital of France is Paris."});
    {
        auto request = make_request("What is the capital of France?");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "grammar backend abstain turn succeeds");
        runanywhere::v1::ToolCallingResult result;
        if (out.data && out.size > 0) {
            (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
        }
        CHECK(result.tool_calls_size() == 0, "plain-text reply on grammar backend = no call");
        CHECK(result.text() == "The capital of France is Paris.", "abstention text preserved");
        rac_proto_buffer_free(&out);
    }

    cleanup_environment();
    return 0;
}

// RUN-80 (review follow-up): tool_choice=SPECIFIC must narrow the QHexRT grammar spec to
// the ONE forced tool, so the grammar can only emit `[<forced>(...)]` (or free text) rather
// than a different tool the SPECIFIC policy would then reject.
int test_specific_narrows_grammar_spec() {
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)"});
    {
        auto request = make_request("Weather?");  // tools: get_weather ...
        *request.mutable_options()->add_tools() = make_calculate_tool();  // ... + calculate
        request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC);
        request.mutable_options()->set_forced_tool_name("get_weather");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        {
            std::lock_guard<std::mutex> lg(exec.mu);
            exec.result_jsons.emplace_back(R"({"temp":1})");
        }
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        (void)run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        const auto captures = generation_captures();
        CHECK(!captures.empty(), "SPECIFIC grammar backend generated");
        if (!captures.empty()) {
            // TC-1: SPECIFIC uses the must-call dialect (toolcall:) narrowed to
            // the forced tool — stricter than the always-optional RUN-80 default.
            CHECK(captures[0].grammar == "toolcall:get_weather",
                  "SPECIFIC narrows the grammar spec to the forced tool only (not calculate)");
        }
        rac_proto_buffer_free(&out);
    }
    cleanup_environment();
    return 0;
}

// RUN-80 (review follow-up): tool_choice=REQUIRED with ZERO tools advertised can never be
// satisfied — reject it up front (INVALID_ARGUMENT, no generation) instead of prompting
// "you must call a tool" and failing downstream.
int test_required_with_no_tools_rejected() {
    if (!load_mock_llm())
        return 1;
    set_responses({"unused"});
    runanywhere::v1::ToolCallingSessionCreateRequest request;  // deliberately NO tools
    request.set_prompt("Do something.");
    request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);
    ExecutorState exec;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "REQUIRED with no tools is rejected up front");
    CHECK(generate_calls() == 0, "no generation attempted for REQUIRED + no tools");
    rac_proto_buffer_free(&out);
    cleanup_environment();
    return 0;
}

// RUN-80 (review follow-up): REQUIRED on a grammar backend composes all three features —
// the prompt is bare-Pythonic, carries the firm "must call" directive, the grammar is
// attached, and a bare [name(args)] reply parses.
int test_required_on_grammar_backend() {
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({"[get_weather(location=\"Tokyo\")]", "The weather in Tokyo is sunny."});
    {
        auto request = make_request("Weather?");  // one tool: get_weather
        request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        {
            std::lock_guard<std::mutex> lg(exec.mu);
            exec.result_jsons.emplace_back(R"({"temp":25})");
        }
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "REQUIRED grammar turn succeeds");
        const auto captures = generation_captures();
        CHECK(!captures.empty(), "REQUIRED grammar backend generated");
        if (!captures.empty()) {
            CHECK(captures[0].prompt.find("[tool_name(") != std::string::npos,
                  "REQUIRED grammar prompt is bare-Pythonic");
            CHECK(captures[0].prompt.find("You must call exactly one tool now") != std::string::npos,
                  "REQUIRED grammar prompt carries the firm directive");
            // TC-1: REQUIRED uses the must-call dialect (toolcall:), not the
            // optional toolcall_opt: used for AUTO.
            CHECK(captures[0].grammar == "toolcall:get_weather",
                  "REQUIRED grammar backend attaches the grammar spec");
        }
        runanywhere::v1::ToolCallingResult result;
        if (out.data && out.size > 0) {
            (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
        }
        CHECK(result.tool_calls_size() >= 1, "bare reply parsed under REQUIRED+grammar");
        rac_proto_buffer_free(&out);
    }
    cleanup_environment();
    return 0;
}

// RUN-80 (review follow-up): a bare [unknown_tool()] reply on a grammar backend still passes
// through commons validation, which rejects the unknown tool (VALIDATION_FAILED, executor
// never invoked) — the grammar constrains syntax; commons still checks the tool exists.
int test_grammar_backend_rejects_unknown_bare_call() {
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({"[unknown_tool()]"});
    {
        auto request = make_request("do a thing");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        ExecutorState exec;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = run_loop(bytes.data(), bytes.size(), executor_callback, &exec, &out);
        CHECK(rc == RAC_SUCCESS, "run_loop returns success (failed result inside)");
        runanywhere::v1::ToolCallingResult result;
        if (out.data && out.size > 0) {
            (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
        }
        CHECK(result.error_code() == RAC_ERROR_VALIDATION_FAILED,
              "unknown bare tool rejected as VALIDATION_FAILED");
        CHECK(exec.invocation_count == 0, "executor NOT invoked for an unknown bare tool");
        rac_proto_buffer_free(&out);
    }
    cleanup_environment();
    return 0;
}

int main() {
    try {
        std::fprintf(stdout, "test_tool_calling_run_loop\n");
#if !defined(RAC_HAVE_PROTOBUF)
        std::fprintf(stdout, "  skip: no protobuf\n");
        return 0;
#else
        test_null_arguments_return_null_pointer();
        test_no_tool_call_completes_immediately();
        test_one_tool_call_then_final_text();
        test_default_invalid_utf8_reaches_executor();
        test_pythonic_invalid_utf8_reaches_executor();
        test_default_repaired_key_collision_never_executes();
        test_second_default_envelope_collision_never_executes();
        test_second_tool_calls_element_collision_never_executes();
        test_envelope_string_arguments_collision_never_executes();
        test_envelope_unicode_escaped_arguments_collision_never_executes();
        test_unquoted_envelope_arguments_collision_never_executes();
        test_repeated_tool_alias_collision_never_executes();
        test_direct_name_with_nested_tool_object_still_executes();
        test_nested_tool_data_arguments_string_still_executes();
        test_grammar_backend_ignores_collision_inside_think_block();
        test_forced_tool_name_only_is_narrowed_and_independently_budgeted();
        fail_count += test_parallel_specific_runs_consecutive_calls();
        test_none_vetoes_forced_tool_name();
        test_none_blocks_hallucinated_call_when_validation_disabled();
        test_forced_target_blocks_wrong_call_when_validation_disabled();
        test_specific_target_must_be_nonempty_and_present();
        test_specific_and_required_reject_initial_no_call();
        test_search_web_synthesis_is_current_compact_and_attributed();
        test_tool_name_mentions_do_not_force_execution();
        test_tools_present_but_unused_makes_no_call();
        test_none_suppresses_tools_and_never_calls();
        test_grammar_attached_only_for_grammar_backend();
        test_none_attaches_no_grammar_on_grammar_backend();
        test_grammar_dropped_on_synthesis_turn();
        test_grammar_backend_bare_pythonic_end_to_end();
        test_specific_narrows_grammar_spec();
        test_required_with_no_tools_rejected();
        test_required_on_grammar_backend();
        test_grammar_backend_rejects_unknown_bare_call();
        fail_count += test_tool_decision_hint_gated_on_auto_path();
        test_disable_thinking_directive_is_engine_gated();
        test_thinking_content_stripped_from_answer();
        test_max_tool_calls_capped();
        test_max_tool_calls_blocks_extra_side_effect();
        fail_count += test_forced_choice_grammar_drops_at_budget();
        test_auto_execute_false_returns_call_without_side_effect();
        test_auto_execute_unset_defaults_to_true_and_executes();
        test_validation_failure_short_circuits();
        test_executor_result_contract_is_fail_closed();
        test_history_flows_to_options_history();
        test_history_threads_into_decision_and_followup_generates();
        test_odd_length_history_drops_trailing_turn();
        test_empty_history_yields_no_options_history();
        if (g_registry) {
            rac_model_registry_destroy(g_registry);
            g_registry = nullptr;
        }
        std::fprintf(stdout, "  %d checks, %d failures\n", test_count, fail_count);
        return fail_count == 0 ? 0 : 1;
#endif
    } catch (const std::exception& e) {
        std::fprintf(stderr, "test_tool_calling_run_loop: uncaught exception: %s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "test_tool_calling_run_loop: uncaught exception\n");
        return 1;
    }
}

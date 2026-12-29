/**
 * @file test_tool_calling_session_proto.cpp
 * @brief Tests for rac_tool_calling_session_*_proto.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <ranges>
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
#include "errors.pb.h"
#include "llm_service.pb.h"
#include "model_types.pb.h"
#include "tool_calling.pb.h"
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

struct MockLlm {
    std::string model_path;
};

std::mutex g_responses_mutex;
std::vector<std::string> g_responses;
std::vector<std::string> g_prompts;
// rac_llm_options_t.grammar as each generate saw it (RUN-80 grammar path).
std::vector<std::string> g_grammars;
// rac_llm_options_t.system_prompt as each generate saw it (RUN-80 decision-hint path).
std::vector<std::string> g_system_prompts;
std::vector<int32_t> g_max_tokens;
std::vector<std::vector<std::string>> g_stop_sequences;
int g_generate_calls = 0;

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
        g_prompts.emplace_back(prompt ? prompt : "");
        g_grammars.emplace_back(options && options->grammar ? options->grammar : "");
        g_system_prompts.emplace_back(
            options && options->system_prompt ? options->system_prompt : "");
        g_max_tokens.push_back(options ? options->max_tokens : 0);
        std::vector<std::string> stops;
        if (options && options->stop_sequences) {
            for (size_t i = 0; i < options->num_stop_sequences; ++i) {
                const char* stop = options->stop_sequences[i];
                if (stop && *stop)
                    stops.emplace_back(stop);
            }
        }
        g_stop_sequences.push_back(std::move(stops));
        if (g_responses.empty()) {
            response = "empty-response";
        } else {
            response = g_responses.front();
            g_responses.erase(g_responses.begin());
        }
    }
    // The non-streaming llama.cpp backend cuts the reply at the first caller stop.
    if (options && options->stop_sequences) {
        for (size_t i = 0; i < options->num_stop_sequences; ++i) {
            const char* stop = options->stop_sequences[i];
            if (stop && *stop) {
                const auto cut = response.find(stop);
                if (cut != std::string::npos)
                    response.resize(cut);
            }
        }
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
// real (mock) engine registered under that name.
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

template <typename T>
bool parse_buffer(const rac_proto_buffer_t& buffer, T* out) {
    return buffer.status == RAC_SUCCESS &&
           out->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
}

void set_responses(std::vector<std::string> responses) {
    std::lock_guard<std::mutex> lg(g_responses_mutex);
    g_responses = std::move(responses);
    g_generate_calls = 0;
    g_prompts.clear();
    g_grammars.clear();
    g_system_prompts.clear();
    g_max_tokens.clear();
    g_stop_sequences.clear();
}

std::vector<std::string> generated_grammars() {
    std::lock_guard<std::mutex> lg(g_responses_mutex);
    return g_grammars;
}

std::vector<int32_t> generated_max_tokens() {
    std::lock_guard<std::mutex> lg(g_responses_mutex);
    return g_max_tokens;
}

std::vector<std::vector<std::string>> generated_stop_sequences() {
    std::lock_guard<std::mutex> lg(g_responses_mutex);
    return g_stop_sequences;
}

std::vector<std::string> generated_system_prompts() {
    std::lock_guard<std::mutex> lg(g_responses_mutex);
    return g_system_prompts;
}

int generate_calls() {
    std::lock_guard<std::mutex> lg(g_responses_mutex);
    return g_generate_calls;
}

std::vector<std::string> generated_prompts() {
    std::lock_guard<std::mutex> lg(g_responses_mutex);
    return g_prompts;
}

runanywhere::v1::ModelInfo build_llm_model(runanywhere::v1::InferenceFramework framework =
                                               runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP) {
    runanywhere::v1::ModelInfo model;
    model.set_id("toolsession.llm");
    model.set_name("ToolSession LLM");
    model.set_category(runanywhere::v1::MODEL_CATEGORY_LANGUAGE);
    model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    // A QHexRT framework with no registered qhexrt plugin still loads via the
    // primitive fallback to the mock GENERATE_TEXT vtable, so the session grammar
    // path can be exercised with the mock ops (supports_grammar=true).
    model.set_framework(framework);
    model.set_local_path("/tmp/toolsession-test.gguf");
    // ModelInfo.is_downloaded (tag 32) was deleted outright: registry_status
    // is now the single downloaded-ness signal (idl/model_types.proto).
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    model.set_is_available(true);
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
                       runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP) {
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
    auto model = build_llm_model(framework);
    if (!serialize(model, &model_bytes) ||
        rac_model_registry_register_proto(g_registry, model_bytes.data(), model_bytes.size()) !=
            RAC_SUCCESS) {
        return false;
    }

    runanywhere::v1::ModelLoadRequest load;
    load.set_model_id("toolsession.llm");
    std::vector<uint8_t> load_bytes;
    if (!serialize(load, &load_bytes))
        return false;

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_model_lifecycle_load_proto(g_registry, load_bytes.data(), load_bytes.size(), &out);
    runanywhere::v1::ModelLoadResult result;
    const bool ok = rc == RAC_SUCCESS && parse_buffer(out, &result) && !result.has_error();
    rac_proto_buffer_free(&out);
    return ok;
}

struct EventSink {
    std::mutex mu;
    std::vector<runanywhere::v1::ToolCallingSessionEvent> events;
    const uint64_t* published_handle = nullptr;
    bool callback_saw_published_handle = false;

    bool saw_published_handle() {
        std::lock_guard<std::mutex> lg(mu);
        return callback_saw_published_handle;
    }

    int count_kind(runanywhere::v1::ToolCallingSessionEvent::KindCase kind) {
        std::lock_guard<std::mutex> lg(mu);
        int count = 0;
        for (const auto& ev : events) {
            if (ev.kind_case() == kind)
                ++count;
        }
        return count;
    }

    const runanywhere::v1::ToolCallingSessionEvent*
    find_first(runanywhere::v1::ToolCallingSessionEvent::KindCase kind) {
        std::lock_guard<std::mutex> lg(mu);
        for (const auto& ev : events) {
            if (ev.kind_case() == kind)
                return &ev;
        }
        return nullptr;
    }

    const runanywhere::v1::ToolCallingSessionEvent*
    find_last(runanywhere::v1::ToolCallingSessionEvent::KindCase kind) {
        std::lock_guard<std::mutex> lg(mu);
        for (auto& event : std::ranges::reverse_view(events)) {
            if (event.kind_case() == kind)
                return &event;
        }
        return nullptr;
    }
};

void sink_callback(const uint8_t* bytes, size_t size, void* user_data) {
    auto* sink = static_cast<EventSink*>(user_data);
    runanywhere::v1::ToolCallingSessionEvent event;
    const bool parsed = size > 0 && event.ParseFromArray(bytes, static_cast<int>(size));
    std::lock_guard<std::mutex> lg(sink->mu);
    sink->callback_saw_published_handle =
        sink->callback_saw_published_handle ||
        (sink->published_handle != nullptr && *sink->published_handle != 0);
    if (parsed) {
        sink->events.push_back(event);
    }
}

void capture_session_handle(uint64_t handle, void* user_data) {
    if (user_data) {
        *static_cast<uint64_t*>(user_data) = handle;
    }
}

struct DestroyOnFirstEventSink {
    const uint64_t* handle = nullptr;
    int callback_count = 0;
    int tool_call_count = 0;
    bool destroy_called = false;
    rac_result_t destroy_result = RAC_ERROR_INVALID_STATE;
};

void destroy_on_first_event_callback(const uint8_t* bytes, size_t size, void* user_data) {
    auto* sink = static_cast<DestroyOnFirstEventSink*>(user_data);
    runanywhere::v1::ToolCallingSessionEvent event;
    if (size > 0 && event.ParseFromArray(bytes, static_cast<int>(size)) &&
        event.kind_case() == runanywhere::v1::ToolCallingSessionEvent::kToolCall) {
        ++sink->tool_call_count;
    }
    ++sink->callback_count;
    if (!sink->destroy_called && sink->handle && *sink->handle != 0) {
        sink->destroy_called = true;
        sink->destroy_result = rac_tool_calling_session_destroy_proto(*sink->handle);
    }
}

struct NestedStepDestroySink {
    const uint64_t* handle = nullptr;
    int callback_count = 0;
    int tool_call_count = 0;
    int final_result_count = 0;
    bool step_started = false;
    bool step_serialized = false;
    bool in_step = false;
    bool destroy_called = false;
    rac_result_t step_result = RAC_ERROR_INVALID_STATE;
    rac_result_t destroy_result = RAC_ERROR_INVALID_STATE;
};

void nested_step_destroy_callback(const uint8_t* bytes, size_t size, void* user_data) {
    auto* sink = static_cast<NestedStepDestroySink*>(user_data);
    runanywhere::v1::ToolCallingSessionEvent event;
    if (size == 0 || !event.ParseFromArray(bytes, static_cast<int>(size))) {
        return;
    }

    ++sink->callback_count;
    if (event.kind_case() == runanywhere::v1::ToolCallingSessionEvent::kFinalResult) {
        ++sink->final_result_count;
    }

    if (sink->in_step && !sink->destroy_called && sink->handle && *sink->handle != 0) {
        sink->destroy_called = true;
        sink->destroy_result = rac_tool_calling_session_destroy_proto(*sink->handle);
        return;
    }

    if (event.kind_case() != runanywhere::v1::ToolCallingSessionEvent::kToolCall ||
        sink->step_started || !sink->handle || *sink->handle == 0) {
        return;
    }

    ++sink->tool_call_count;
    sink->step_started = true;
    runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
    step.set_session_handle(*sink->handle);
    step.set_tool_call_id(event.tool_call().id());
    step.set_result_json(R"({"temperature":25})");
    std::vector<uint8_t> step_bytes;
    sink->step_serialized = serialize(step, &step_bytes);
    if (!sink->step_serialized) {
        return;
    }

    sink->in_step = true;
    sink->step_result =
        rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    sink->in_step = false;
}

struct CancelBeforeToolDispatchSink {
    const uint64_t* handle = nullptr;
    int callback_count = 0;
    int tool_side_effect_count = 0;
    bool cancel_called = false;
    rac_result_t cancel_result = RAC_ERROR_INVALID_STATE;
};

void cancel_before_tool_dispatch_callback(const uint8_t* bytes, size_t size, void* user_data) {
    auto* sink = static_cast<CancelBeforeToolDispatchSink*>(user_data);
    runanywhere::v1::ToolCallingSessionEvent event;
    if (size == 0 || !event.ParseFromArray(bytes, static_cast<int>(size))) {
        return;
    }

    ++sink->callback_count;
    if (event.kind_case() == runanywhere::v1::ToolCallingSessionEvent::kToolCall) {
        ++sink->tool_side_effect_count;
    }
    if (event.kind_case() == runanywhere::v1::ToolCallingSessionEvent::kLlmStreamEventBytes &&
        !sink->cancel_called && sink->handle && *sink->handle != 0) {
        sink->cancel_called = true;
        sink->cancel_result = rac_tool_calling_session_cancel_proto(*sink->handle);
    }
}

bool parse_first_error(EventSink& sink, runanywhere::v1::SDKError* out_error) {
    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    const auto* event = sink.find_first(EvCase::kErrorBytes);
    return event && out_error && out_error->ParseFromString(event->error_bytes());
}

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
    tool.set_description("Evaluate a math expression");
    tool.set_parameters(R"({"type":"object","properties":{)"
                        R"("expression":{"type":"string"}},)"
                        R"("required":["expression"]})");
    return tool;
}

runanywhere::v1::ToolCallingSessionCreateRequest make_request(const std::string& prompt,
                                                              uint32_t max_tool_calls = 0) {
    // ToolCallingSessionCreateRequest collapsed to 3 fields — prompt(1),
    // history(2), ToolCallingOptions options(3)
    // (tools-collapse-options-and-session-request, idl/tool_calling.proto).
    // max_tokens/temperature were deleted outright with no replacement home.
    runanywhere::v1::ToolCallingSessionCreateRequest request;
    request.set_prompt(prompt);
    *request.mutable_options()->add_tools() = make_weather_tool();
    request.mutable_options()->set_format(runanywhere::v1::TOOL_CALL_FORMAT_NAME_JSON);
    request.mutable_options()->set_auto_execute(true);
    if (max_tool_calls > 0)
        request.mutable_options()->set_max_tool_calls(max_tool_calls);
    return request;
}

/** @brief An ambiguous call fails the session with INVALID_ARGUMENT and emits no tool call. */
int test_session_repaired_key_collision_never_emits_call() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        "<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"items\":[{\"x\xFF\":1,\"x\xFE\":2}]}"
        "}</tool_call>",
    });
    EventSink sink;
    auto request = make_request("Look up the weather.");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "collision session request serializes");
    uint64_t handle = 0;
    sink.published_handle = &handle;
    const rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 0, "ambiguous session never emits a tool call");
    CHECK(rc == RAC_SUCCESS, "ambiguous session create succeeds and reports via events");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 1, "ambiguous session emits exactly one error");
    runanywhere::v1::SDKError error;
    CHECK(parse_first_error(sink, &error), "ambiguous session error decodes");
    CHECK(error.c_abi_code() == RAC_ERROR_INVALID_ARGUMENT,
          "ambiguous session error is invalid argument");
    if (handle) {
        rac_tool_calling_session_destroy_proto(handle);
    }
    cleanup_environment();
    return 0;
}

int test_session_emits_tool_call() {
    if (!load_mock_llm()) {
        std::fprintf(stderr, "FAIL: mock LLM load\n");
        return 1;
    }
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
    });

    EventSink sink;
    auto request = make_request("What's the weather in Tokyo?");
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "serialize create request");

    uint64_t handle = 0;
    sink.published_handle = &handle;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "session_create RAC_SUCCESS");
    CHECK(handle != 0, "handle non-zero");
    CHECK(sink.saw_published_handle(), "handle published before event callback");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 1, "one tool_call event");
    CHECK(sink.count_kind(EvCase::kFinalResult) == 0, "no final while paused");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 0, "no error");

    const auto* tool_call_ev = sink.find_first(EvCase::kToolCall);
    CHECK(tool_call_ev != nullptr, "tool_call captured");
    if (tool_call_ev) {
        CHECK(tool_call_ev->tool_call().name() == "get_weather", "tool name");
        CHECK(tool_call_ev->tool_call().arguments_json().find("Tokyo") != std::string::npos,
              "args contain Tokyo");
    }

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

int test_step_with_result_emits_final(const char* location = "Tokyo",
                                      const char* expected_location = "Tokyo") {
    if (!load_mock_llm())
        return 1;
    set_responses({
        std::string("<tool_call>{\"tool\":\"get_weather\",\"arguments\":{\"location\":\"") +
            location + "\"}}</tool_call>",
        "The weather in Tokyo is sunny, 25C.",
    });

    EventSink sink;
    auto request = make_request("What's the weather in Tokyo?");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "session_create RAC_SUCCESS");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 1, "paused on tool_call");

    runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
    step.set_session_handle(handle);
    const auto* tool_ev = sink.find_first(EvCase::kToolCall);
    CHECK(tool_ev != nullptr, "validated default call reaches the session host");
    if (tool_ev) {
        CHECK(tool_ev->tool_call().arguments_json() ==
                  std::string("{\"location\":\"") + expected_location + "\"}",
              "session host receives the exact repaired argument");
        step.set_tool_call_id(tool_ev->tool_call().id());
    }
    step.set_result_json(R"({"temp":25,"condition":"sunny"})");
    std::vector<uint8_t> step_bytes;
    serialize(step, &step_bytes);

    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "step_with_result RAC_SUCCESS");

    CHECK(sink.count_kind(EvCase::kFinalResult) == 1, "one final_result");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 0, "no error");

    const auto* final_ev = sink.find_first(EvCase::kFinalResult);
    CHECK(final_ev != nullptr, "final captured");
    if (final_ev) {
        const auto& result = final_ev->final_result();
        CHECK(result.is_complete() == true, "is_complete true");
        CHECK(result.tool_calls_size() == 1, "has tool_call");
        CHECK(result.tool_results_size() == 1, "has tool_result");
        CHECK(result.iterations_used() == 2, "iterations_used == 2");
        CHECK(result.text().find("sunny") != std::string::npos, "text has sunny");
    }

    CHECK(generate_calls() == 2, "generate called twice");

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

int test_auto_execute_unset_defaults_to_true_and_pauses_for_tool_execution() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        "The weather in Tokyo is sunny, 25C.",
    });

    EventSink sink;
    runanywhere::v1::ToolCallingSessionCreateRequest request;
    request.set_prompt("What's the weather in Tokyo?");
    *request.mutable_options()->add_tools() = make_weather_tool();
    request.mutable_options()->set_format(runanywhere::v1::TOOL_CALL_FORMAT_NAME_JSON);
    // Note: request.mutable_options()->set_auto_execute is intentionally NOT called.
    CHECK(!request.options().has_auto_execute(), "auto_execute field is unset");

    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "session_create RAC_SUCCESS with unset auto_execute");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 1, "paused on tool_call when auto_execute is unset");

    runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
    step.set_session_handle(handle);
    const auto* tool_ev = sink.find_first(EvCase::kToolCall);
    if (tool_ev)
        step.set_tool_call_id(tool_ev->tool_call().id());
    step.set_result_json(R"({"temp":25,"condition":"sunny"})");
    std::vector<uint8_t> step_bytes;
    serialize(step, &step_bytes);

    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "step_with_result RAC_SUCCESS");

    CHECK(sink.count_kind(EvCase::kFinalResult) == 1, "one final_result");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 0, "no error");

    const auto* final_ev = sink.find_first(EvCase::kFinalResult);
    CHECK(final_ev != nullptr, "final captured");
    if (final_ev) {
        const auto& result = final_ev->final_result();
        CHECK(result.is_complete() == true, "is_complete true when auto_execute is unset");
        CHECK(result.tool_calls_size() == 1, "has tool_call");
        CHECK(result.tool_results_size() == 1, "has tool_result");
        CHECK(result.iterations_used() == 2, "iterations_used == 2");
        CHECK(result.text().find("sunny") != std::string::npos, "text has sunny");
    }

    CHECK(generate_calls() == 2, "generate called twice");

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

int test_auto_execute_false_in_session_completes_without_pausing() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
    });

    EventSink sink;
    auto request = make_request("What's the weather in Tokyo?");
    request.mutable_options()->set_auto_execute(false);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "session_create RAC_SUCCESS with auto_execute=false");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 0, "no tool_call event when auto_execute=false");
    CHECK(sink.count_kind(EvCase::kFinalResult) == 1, "emits final_result immediately");

    const auto* final_ev = sink.find_first(EvCase::kFinalResult);
    CHECK(final_ev != nullptr, "final captured");
    if (final_ev) {
        const auto& result = final_ev->final_result();
        CHECK(result.is_complete() == false, "is_complete is false when auto_execute=false");
        CHECK(result.tool_calls_size() == 1, "has parsed tool_call");
        CHECK(result.tool_results_size() == 0, "has no tool_results");
    }

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

int test_max_tool_calls_allows_final_synthesis() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"A"}}</tool_call>)",
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"B"}}</tool_call>)",
        "Final answer after two tool calls.",
    });

    EventSink sink;
    auto request = make_request("weather everywhere", 2);
    request.mutable_options()->set_keep_tools_available(true);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "session_create RAC_SUCCESS");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 1, "paused on first tool_call");

    runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
    step.set_session_handle(handle);
    step.set_tool_call_id(sink.find_last(EvCase::kToolCall)->tool_call().id());
    step.set_result_json("{\"ok\":true}");
    std::vector<uint8_t> step_bytes;
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "first step resumed");

    step.Clear();
    step.set_session_handle(handle);
    step.set_tool_call_id(sink.find_last(EvCase::kToolCall)->tool_call().id());
    step.set_result_json("{\"ok\":true}");
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "second step resumed");

    CHECK(sink.count_kind(EvCase::kFinalResult) == 1,
          "final synthesis emitted after max_tool_calls");
    const auto* final_ev = sink.find_first(EvCase::kFinalResult);
    if (final_ev) {
        CHECK(final_ev->final_result().iterations_used() == 3,
              "two tool calls plus final synthesis use three generations");
        CHECK(final_ev->final_result().tool_calls_size() == 2,
              "max_tool_calls limits invocations, not generation turns");
        CHECK(final_ev->final_result().text() == "Final answer after two tool calls.",
              "final synthesis text is preserved");
    }
    CHECK(generate_calls() == 3, "final synthesis runs after second tool result");

    rac_tool_calling_session_destroy_proto(handle);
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

        EventSink sink;
        auto request = make_request("Weather in Tokyo and Osaka?", /*max_tool_calls=*/2);
        request.mutable_options()->set_keep_tools_available(true);
        request.mutable_options()->set_tool_choice(mode);
        if (mode == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC) {
            request.mutable_options()->set_forced_tool_name("get_weather");
        }
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "forced budget session_create RAC_SUCCESS");

        using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
        const auto* first_ev = sink.find_first(EvCase::kToolCall);
        CHECK(first_ev != nullptr, "forced budget session pauses on first call");
        std::string first_id = first_ev ? first_ev->tool_call().id() : std::string();

        runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
        step.set_session_handle(handle);
        step.set_tool_call_id(first_id);
        step.set_result_json(R"({"temp":25})");
        std::vector<uint8_t> step_bytes;
        serialize(step, &step_bytes);
        rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
        CHECK(rc == RAC_SUCCESS, "forced budget first step resumes");

        const auto* second_ev = sink.find_last(EvCase::kToolCall);
        CHECK(second_ev != nullptr, "forced budget session pauses on second call");
        std::string second_id = second_ev ? second_ev->tool_call().id() : std::string();

        step.Clear();
        step.set_session_handle(handle);
        step.set_tool_call_id(second_id);
        step.set_result_json(R"({"temp":20})");
        serialize(step, &step_bytes);
        rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
        CHECK(rc == RAC_SUCCESS, "forced budget second step resumes");

        CHECK(sink.count_kind(EvCase::kFinalResult) == 1,
              "forced budget session finishes with a final result");
        const auto* final_ev = sink.find_first(EvCase::kFinalResult);
        if (final_ev) {
            CHECK(final_ev->final_result().is_complete(),
                  "forced budget final result is complete");
            CHECK(final_ev->final_result().tool_calls_size() == 2,
                  "forced budget session records two calls");
            CHECK(final_ev->final_result().text() == "The weather is sunny in both cities.",
                  "forced budget session preserves the final answer");
        }
        const auto grammars = generated_grammars();
        CHECK(grammars.size() == 3, "forced budget session runs three generations");
        if (grammars.size() == 3) {
            CHECK(grammars[0] == "toolcall:get_weather",
                  "forced budget session constrains the initial turn");
            CHECK(grammars[1] == "toolcall_opt:get_weather",
                  "forced budget session relaxes to the optional grammar after the first call");
            CHECK(grammars[2].empty(),
                  "forced budget session drops the grammar at the budget");
        }
        rac_tool_calling_session_destroy_proto(handle);
    }
    cleanup_environment();
    return 0;
}

// #1688: REQUIRED/SPECIFIC mean at least one call, not a call on every turn.
// After one successful call, a follow-up turn can answer in plain text while
// budget remains, using the optional-call (AUTO) grammar.
int test_forced_choice_allows_plain_text_after_first_call() {
    const std::string kHint = "call a tool only when the user's request genuinely requires it";
    for (const auto mode : {runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED,
                            runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC}) {
        // QHexRT (grammar backend): must-call spec first, optional spec after.
        if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
            return 1;
        set_responses({
            R"([get_weather(location="Tokyo")])",
            "The weather in Tokyo is sunny.",
        });
        {
            EventSink sink;
            auto request = make_request("Weather in Tokyo?", /*max_tool_calls=*/3);
            request.mutable_options()->set_keep_tools_available(true);
            request.mutable_options()->set_tool_choice(mode);
            if (mode == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC) {
                request.mutable_options()->set_forced_tool_name("get_weather");
            }
            std::vector<uint8_t> bytes;
            serialize(request, &bytes);
            uint64_t handle = 0;
            rac_result_t rc = rac_tool_calling_session_create_proto(
                bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
            CHECK(rc == RAC_SUCCESS, "forced plain-text session_create RAC_SUCCESS");

            using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
            const auto* first_ev = sink.find_first(EvCase::kToolCall);
            CHECK(first_ev != nullptr, "forced plain-text session pauses on the first call");
            std::string first_id = first_ev ? first_ev->tool_call().id() : std::string();

            runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
            step.set_session_handle(handle);
            step.set_tool_call_id(first_id);
            step.set_result_json(R"({"temp":25})");
            std::vector<uint8_t> step_bytes;
            serialize(step, &step_bytes);
            rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(),
                                                                 step_bytes.size());
            CHECK(rc == RAC_SUCCESS, "forced plain-text first step resumes");

            CHECK(sink.count_kind(EvCase::kToolCall) == 1,
                  "forced plain-text session does not emit a second call");
            CHECK(sink.count_kind(EvCase::kErrorBytes) == 0,
                  "forced plain-text session emits no policy error");
            CHECK(sink.count_kind(EvCase::kFinalResult) == 1,
                  "forced plain-text session finishes with a final result");
            const auto* final_ev = sink.find_first(EvCase::kFinalResult);
            if (final_ev) {
                CHECK(final_ev->final_result().is_complete(),
                      "forced plain-text final result is complete");
                CHECK(final_ev->final_result().tool_calls_size() == 1,
                      "forced plain-text session records one call");
                CHECK(final_ev->final_result().text() == "The weather in Tokyo is sunny.",
                      "forced plain-text session preserves the final answer");
            }
            const auto grammars = generated_grammars();
            CHECK(grammars.size() == 2, "forced plain-text session runs two generations");
            if (grammars.size() == 2) {
                CHECK(grammars[0] == "toolcall:get_weather",
                      "forced plain-text session constrains the initial turn");
                CHECK(grammars[1] == "toolcall_opt:get_weather",
                      "forced plain-text session uses the optional grammar after the call");
            }
            const auto systems = generated_system_prompts();
            CHECK(systems.size() == 2, "forced plain-text session captures two system prompts");
            if (systems.size() == 2) {
                CHECK(systems[0].find(kHint) == std::string::npos,
                      "forced plain-text session withholds the hint while forcing a call");
                CHECK(systems[1].find(kHint) != std::string::npos,
                      "forced plain-text session adds the decision hint on the follow-up");
            }
            const auto prompts = generated_prompts();
            CHECK(prompts.size() == 2, "forced plain-text session captures two prompts");
            if (prompts.size() == 2) {
                CHECK(prompts[1].find("You may use additional tools if needed") !=
                          std::string::npos,
                      "forced plain-text session follow-up invites an optional call");
            }
            rac_tool_calling_session_destroy_proto(handle);
        }

        // llama.cpp (GBNF): must-call grammar first, unconstrained after.
        if (!load_mock_llm())
            return 1;
        set_responses({
            R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
            "The weather in Tokyo is sunny.",
        });
        {
            EventSink sink;
            auto request = make_request("Weather in Tokyo?", /*max_tool_calls=*/3);
            request.mutable_options()->set_keep_tools_available(true);
            request.mutable_options()->set_tool_choice(mode);
            if (mode == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC) {
                request.mutable_options()->set_forced_tool_name("get_weather");
            }
            std::vector<uint8_t> bytes;
            serialize(request, &bytes);
            uint64_t handle = 0;
            rac_result_t rc = rac_tool_calling_session_create_proto(
                bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
            CHECK(rc == RAC_SUCCESS, "forced plain-text GBNF session_create RAC_SUCCESS");

            using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
            const auto* first_ev = sink.find_first(EvCase::kToolCall);
            CHECK(first_ev != nullptr,
                  "forced plain-text GBNF session pauses on the first call");
            std::string first_id = first_ev ? first_ev->tool_call().id() : std::string();

            runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
            step.set_session_handle(handle);
            step.set_tool_call_id(first_id);
            step.set_result_json(R"({"temp":25})");
            std::vector<uint8_t> step_bytes;
            serialize(step, &step_bytes);
            rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(),
                                                                 step_bytes.size());
            CHECK(rc == RAC_SUCCESS, "forced plain-text GBNF first step resumes");

            CHECK(sink.count_kind(EvCase::kToolCall) == 1,
                  "forced plain-text GBNF session does not emit a second call");
            CHECK(sink.count_kind(EvCase::kErrorBytes) == 0,
                  "forced plain-text GBNF session emits no policy error");
            CHECK(sink.count_kind(EvCase::kFinalResult) == 1,
                  "forced plain-text GBNF session finishes with a final result");
            const auto* final_ev = sink.find_first(EvCase::kFinalResult);
            if (final_ev) {
                CHECK(final_ev->final_result().is_complete(),
                      "forced plain-text GBNF final result is complete");
                CHECK(final_ev->final_result().tool_calls_size() == 1,
                      "forced plain-text GBNF session records one call");
                CHECK(final_ev->final_result().text() == "The weather in Tokyo is sunny.",
                      "forced plain-text GBNF session preserves the final answer");
            }
            const auto grammars = generated_grammars();
            CHECK(grammars.size() == 2,
                  "forced plain-text GBNF session runs two generations");
            if (grammars.size() == 2) {
                CHECK(!grammars[0].empty(),
                      "forced plain-text GBNF session constrains the initial turn");
                CHECK(grammars[1].empty(),
                      "forced plain-text GBNF session drops the GBNF grammar after the call");
            }
            rac_tool_calling_session_destroy_proto(handle);
        }
    }
    cleanup_environment();
    return 0;
}

int test_forced_tool_name_only_promotes_session_to_specific() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
    });

    EventSink sink;
    auto request = make_request("Use the selected tool.");
    request.mutable_options()->set_forced_tool_name("get_weather");
    *request.mutable_options()->add_tools() = make_calculate_tool();
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    const rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "forced-name-only session create succeeds");
    CHECK(handle != 0, "forced-name-only session publishes handle");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 1,
          "forced-name-only session emits selected tool call");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 0,
          "forced-name-only session has no policy error");
    const auto prompts = generated_prompts();
    CHECK(prompts.size() == 1, "forced-name-only session generates once");
    if (prompts.size() == 1) {
        CHECK(prompts[0].find("get_weather") != std::string::npos,
              "forced-name-only session advertises selected tool");
        CHECK(prompts[0].find("calculate") == std::string::npos,
              "forced-name-only session narrows away unrelated tools");
    }
    const auto max_tokens = generated_max_tokens();
    const auto stops = generated_stop_sequences();
    CHECK(max_tokens.size() == 1 && max_tokens[0] == 192,
          "single-call forced decision keeps the 192-token cap");
    CHECK(stops.size() == 1 && stops[0] == std::vector<std::string>{"</tool_call>"},
          "single-call forced decision keeps the closing-tag stop");

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

int test_none_vetoes_forced_name_in_session() {
    if (!load_mock_llm())
        return 1;
    set_responses({"No tool is needed."});

    EventSink sink;
    auto request = make_request("Answer directly without tools.");
    request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_NONE);
    request.mutable_options()->set_forced_tool_name("get_weather");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    const rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "NONE plus forced name session create succeeds");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kFinalResult) == 1,
          "NONE plus forced name permits a plain final response");
    CHECK(sink.count_kind(EvCase::kToolCall) == 0, "NONE plus forced name emits no tool call");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 0, "NONE plus forced name emits no error");
    const auto prompts = generated_prompts();
    CHECK(prompts.size() == 1, "NONE plus forced name session generates once");
    if (prompts.size() == 1) {
        CHECK(prompts[0] == request.prompt(), "NONE veto suppresses session tool schemas");
    }

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

int test_none_blocks_session_call_when_validation_disabled() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
    });

    EventSink sink;
    auto request = make_request("Answer directly without tools.");
    request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_NONE);
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    const rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "NONE session policy failure is emitted asynchronously");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 0,
          "NONE session never publishes a call for host execution");
    CHECK(sink.count_kind(EvCase::kLlmStreamEventBytes) == 0,
          "NONE hallucinated call emits no completed LLM event");
    CHECK(sink.count_kind(EvCase::kFinalResult) == 0,
          "NONE hallucinated call is not reported as successful");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 1,
          "NONE hallucinated call emits one policy error");
    runanywhere::v1::SDKError error;
    CHECK(parse_first_error(sink, &error), "NONE session error decodes");
    CHECK(error.c_abi_code() == RAC_ERROR_VALIDATION_FAILED,
          "NONE session error carries validation failure");
    CHECK(error.message() == "Tool calls are disabled by tool_choice=NONE",
          "NONE session error carries deterministic policy message");

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

int test_forced_target_blocks_wrong_session_call_when_validation_disabled() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
    });

    EventSink sink;
    auto request = make_request("Use calculate only.");
    *request.mutable_options()->add_tools() = make_calculate_tool();
    request.mutable_options()->set_forced_tool_name("calculate");
    request.mutable_options()->set_validate_calls(false);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    const rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "wrong forced-target session call emits asynchronously");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 0,
          "wrong forced-target session call is never published to host");
    CHECK(sink.count_kind(EvCase::kLlmStreamEventBytes) == 0,
          "wrong forced-target session call emits no completed LLM event");
    CHECK(sink.count_kind(EvCase::kFinalResult) == 0,
          "wrong forced-target session call is not reported as successful");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 1,
          "wrong forced-target session call emits one policy error");
    runanywhere::v1::SDKError error;
    CHECK(parse_first_error(sink, &error), "forced-target session error decodes");
    CHECK(error.c_abi_code() == RAC_ERROR_VALIDATION_FAILED,
          "forced-target session error carries validation failure");
    CHECK(error.message() == "Tool call must use tool_choice=SPECIFIC target: calculate",
          "forced-target session error carries deterministic policy message");

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

int test_specific_session_target_must_be_nonempty_and_present() {
    if (!load_mock_llm())
        return 1;

    const auto run_invalid_request = [](runanywhere::v1::ToolCallingSessionCreateRequest request,
                                        const char* label) {
        EventSink sink;
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        const rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, label);
        CHECK(handle == 0, "invalid SPECIFIC session does not publish handle");
        using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
        CHECK(sink.count_kind(EvCase::kToolCall) == 0,
              "invalid SPECIFIC session emits no tool call");
    };

    auto empty_target = make_request("Use a specific tool.");
    empty_target.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC);
    run_invalid_request(empty_target, "SPECIFIC session without target is rejected");

    auto missing_target = make_request("Use the missing tool.");
    missing_target.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC);
    missing_target.mutable_options()->set_forced_tool_name("missing_tool");
    run_invalid_request(missing_target, "SPECIFIC session target absent from tools is rejected");
    CHECK(generate_calls() == 0, "invalid SPECIFIC sessions fail before generation");

    cleanup_environment();
    return 0;
}

int test_specific_and_required_sessions_reject_initial_no_call() {
    if (!load_mock_llm())
        return 1;

    const auto run_required_choice = [](runanywhere::v1::ToolChoiceMode mode,
                                        const std::string& expected_message, const char* label) {
        set_responses({"I decided not to call a tool."});
        EventSink sink;
        auto request = make_request("A tool call is mandatory.");
        request.mutable_options()->set_tool_choice(mode);
        if (mode == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC) {
            request.mutable_options()->set_forced_tool_name("get_weather");
        }
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        const rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, label);

        using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
        CHECK(sink.count_kind(EvCase::kToolCall) == 0,
              "required session no-call emits no host-executable call");
        CHECK(sink.count_kind(EvCase::kLlmStreamEventBytes) == 0,
              "required session no-call emits no completed LLM event");
        CHECK(sink.count_kind(EvCase::kFinalResult) == 0,
              "required session no-call is not reported as successful");
        CHECK(sink.count_kind(EvCase::kErrorBytes) == 1,
              "required session no-call emits one policy error");
        runanywhere::v1::SDKError error;
        CHECK(parse_first_error(sink, &error), "required session error decodes");
        CHECK(error.c_abi_code() == RAC_ERROR_VALIDATION_FAILED,
              "required session error carries validation failure");
        CHECK(error.message() == expected_message,
              "required session error carries deterministic policy message");

        rac_tool_calling_session_destroy_proto(handle);
    };

    run_required_choice(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC,
                        "tool_choice=SPECIFIC requires a tool call",
                        "SPECIFIC session no-call emits a policy failure");
    run_required_choice(runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED,
                        "tool_choice=REQUIRED requires a tool call",
                        "REQUIRED session no-call emits a policy failure");

    cleanup_environment();
    return 0;
}

int test_step_rejects_mismatched_tool_call_id_without_mutation() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        "The weather in Tokyo is sunny.",
    });

    EventSink sink;
    auto request = make_request("What's the weather in Tokyo?");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "identity test session create succeeds");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    const auto* tool_event = sink.find_first(EvCase::kToolCall);
    CHECK(tool_event != nullptr, "identity test captures pending tool call");
    const std::string pending_tool_call_id = tool_event ? tool_event->tool_call().id() : "";

    runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
    step.set_session_handle(handle);
    step.set_tool_call_id("different-call-id");
    step.set_result_json(R"({"temperature":25})");
    std::vector<uint8_t> step_bytes;
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_ERROR_VALIDATION_FAILED, "mismatched tool_call_id is rejected");
    CHECK(generate_calls() == 1, "mismatched result does not start another generation");
    CHECK(sink.count_kind(EvCase::kFinalResult) == 0,
          "mismatched result does not complete the session");

    if (tool_event) {
        step.set_tool_call_id(pending_tool_call_id);
        serialize(step, &step_bytes);
        rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
        CHECK(rc == RAC_SUCCESS, "correct pending tool_call_id remains accepted");
        CHECK(generate_calls() == 2, "correct result resumes generation exactly once");
        const auto* final_event = sink.find_first(EvCase::kFinalResult);
        CHECK(final_event != nullptr, "correct result completes the session");
        if (final_event) {
            CHECK(final_event->final_result().tool_results_size() == 1,
                  "rejected result did not mutate accumulated tool results");
            if (final_event->final_result().tool_results_size() == 1) {
                CHECK(final_event->final_result().tool_results(0).tool_call_id() ==
                          pending_tool_call_id,
                      "accepted result retains pending call identity");
            }
        }
    }

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

int test_reentrant_destroy_stops_remaining_queued_events() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
    });

    auto request = make_request("What's the weather in Tokyo?");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    DestroyOnFirstEventSink sink;
    sink.handle = &handle;
    const rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), destroy_on_first_event_callback, &sink, capture_session_handle,
        &handle);

    CHECK(rc == RAC_SUCCESS, "create returns after reentrant destroy");
    CHECK(sink.destroy_called, "first queued callback destroys its own session");
    CHECK(sink.destroy_result == RAC_SUCCESS, "reentrant destroy succeeds");
    CHECK(sink.callback_count == 1, "reentrant destroy stops the remaining payload batch");
    CHECK(sink.tool_call_count == 0, "destroyed session publishes no queued tool call");

    cleanup_environment();
    return 0;
}

int test_nested_reentrant_step_and_destroy_does_not_deadlock() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        "The weather in Tokyo is sunny.",
    });

    auto request = make_request("What's the weather in Tokyo?");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    NestedStepDestroySink sink;
    sink.handle = &handle;
    const rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), nested_step_destroy_callback, &sink, capture_session_handle,
        &handle);

    CHECK(rc == RAC_SUCCESS, "create returns after nested reentrant step/destroy");
    CHECK(sink.step_started, "tool callback starts a nested step");
    CHECK(sink.step_serialized, "nested step request serializes");
    CHECK(sink.step_result == RAC_SUCCESS, "nested step returns after nested destroy");
    CHECK(sink.destroy_called, "nested step callback destroys its session");
    CHECK(sink.destroy_result == RAC_SUCCESS, "nested reentrant destroy succeeds");
    CHECK(sink.tool_call_count == 1, "only the admitted outer tool call is published");
    CHECK(sink.final_result_count == 0, "destroy suppresses the nested queued final result");

    cleanup_environment();
    return 0;
}

int test_cancel_before_tool_dispatch_prevents_host_side_effect() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
    });

    auto request = make_request("What's the weather in Tokyo?");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    CancelBeforeToolDispatchSink sink;
    sink.handle = &handle;
    const rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), cancel_before_tool_dispatch_callback, &sink,
        capture_session_handle, &handle);

    CHECK(rc == RAC_SUCCESS, "create returns after cancel from earlier queued event");
    CHECK(sink.cancel_called, "LLM event cancels before queued tool dispatch");
    CHECK(sink.cancel_result == RAC_SUCCESS, "cancel before tool dispatch succeeds");
    CHECK(sink.callback_count == 1, "cancelled queued tool event is not published");
    CHECK(sink.tool_side_effect_count == 0, "cancel prevents host tool side effects");

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

int test_destroy_clears_state() {
    if (!load_mock_llm())
        return 1;
    set_responses({"plain text no tool call"});
    EventSink sink;
    auto request = make_request("hello");
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "session_create succeeds");
    CHECK(handle != 0, "handle non-zero");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kFinalResult) == 1, "final for plain text");

    rc = rac_tool_calling_session_destroy_proto(handle);
    CHECK(rc == RAC_SUCCESS, "destroy RAC_SUCCESS");
    rc = rac_tool_calling_session_destroy_proto(handle);
    CHECK(rc == RAC_SUCCESS, "destroy idempotent");
    rc = rac_tool_calling_session_destroy_proto(0);
    CHECK(rc == RAC_SUCCESS, "destroy(0) no-op");

    runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
    step.set_session_handle(handle);
    step.set_result_json("{}");
    std::vector<uint8_t> step_bytes;
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_ERROR_INVALID_HANDLE, "step after destroy INVALID_HANDLE");

    cleanup_environment();
    return 0;
}

// RUN-80 (review follow-up): the session path is a PARALLEL grammar wiring to the
// run loop. Prove the capability gate here too: a QHexRT-framework session's
// decision generate is constrained with "toolcall_opt:<names>", while a
// non-grammar engine gets none.
int test_session_grammar_gated_on_framework() {
    // Grammar backend (QHexRT): decision generate is grammar-constrained.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({"Paris is the capital of France."});
    {
        EventSink sink;
        auto request = make_request("What is the capital of France?");
        *request.mutable_options()->add_tools() = make_calculate_tool();  // tools: get_weather, calculate
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        const rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "grammar-backend session create");
        const auto grammars = generated_grammars();
        CHECK(grammars.size() == 1, "one decision generate");
        if (grammars.size() == 1) {
            CHECK(grammars[0] == "toolcall_opt:get_weather,calculate",
                  "session decision turn is grammar-constrained on QHexRT");
        }
        rac_tool_calling_session_destroy_proto(handle);
    }

    // Non-grammar backend (llama.cpp): no grammar attached.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP))
        return 1;
    set_responses({"Paris is the capital of France."});
    {
        EventSink sink;
        auto request = make_request("What is the capital of France?");
        *request.mutable_options()->add_tools() = make_calculate_tool();
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        const rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "non-grammar session create");
        const auto grammars = generated_grammars();
        CHECK(grammars.size() == 1, "one generate");
        if (grammars.size() == 1) {
            CHECK(grammars[0].empty(), "non-grammar session gets no grammar");
        }
        rac_tool_calling_session_destroy_proto(handle);
    }

    // QHexRT + tool_choice=NONE: no grammar attached (calls are forbidden).
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({"A direct answer."});
    {
        EventSink sink;
        auto request = make_request("Answer directly.");
        *request.mutable_options()->add_tools() = make_calculate_tool();
        request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_NONE);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        const rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "NONE session create");
        const auto grammars = generated_grammars();
        CHECK(grammars.size() == 1, "NONE generates once");
        if (grammars.size() == 1) {
            CHECK(grammars[0].empty(), "session NONE attaches no grammar");
        }
        rac_tool_calling_session_destroy_proto(handle);
    }

    // QHexRT tool-call then synthesis: decision turn constrained, synthesis not.
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        "The weather in Tokyo is sunny.",
    });
    {
        EventSink sink;
        auto request = make_request("Weather in Tokyo?");  // one tool: get_weather
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "synthesis session create");
        using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
        const auto* tool_ev = sink.find_first(EvCase::kToolCall);
        CHECK(tool_ev != nullptr, "paused on tool_call");
        runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
        step.set_session_handle(handle);
        if (tool_ev)
            step.set_tool_call_id(tool_ev->tool_call().id());
        step.set_result_json(R"({"temp":25})");
        std::vector<uint8_t> step_bytes;
        serialize(step, &step_bytes);
        rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
        CHECK(rc == RAC_SUCCESS, "step_with_result ok");
        const auto grammars = generated_grammars();
        CHECK(grammars.size() == 2, "decision + synthesis generations");
        if (grammars.size() == 2) {
            CHECK(grammars[0] == "toolcall_opt:get_weather", "session decision turn constrained");
            CHECK(grammars[1].empty(), "session synthesis turn unconstrained");
        }
        rac_tool_calling_session_destroy_proto(handle);
    }

    cleanup_environment();
    return 0;
}

// RUN-80: the session path is a PARALLEL wiring of the tool-decision system hint. Prove
// it here too: the AUTO decision generate carries the hint (any engine), preserves a
// caller system prompt, and is withheld on NONE and on the synthesis turn.
int test_session_decision_hint_on_auto_path() {
    const std::string kHint = "call a tool only when the user's request genuinely requires it";

    // A) AUTO decision generate carries the hint.
    if (!load_mock_llm())
        return 1;
    set_responses({"Paris is the capital of France."});
    {
        EventSink sink;
        auto request = make_request("What is the capital of France?");
        *request.mutable_options()->add_tools() = make_calculate_tool();
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        const rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "AUTO session create");
        const auto systems = generated_system_prompts();
        CHECK(systems.size() == 1, "one decision generate");
        if (systems.size() == 1) {
            CHECK(systems[0].find(kHint) != std::string::npos,
                  "session AUTO decision turn carries the tool-decision hint");
        }
        rac_tool_calling_session_destroy_proto(handle);
    }

    // B) Caller system prompt is preserved, hint appended after it.
    if (!load_mock_llm())
        return 1;
    set_responses({"Paris is the capital of France."});
    {
        EventSink sink;
        auto request = make_request("What is the capital of France?");
        *request.mutable_options()->add_tools() = make_calculate_tool();
        request.mutable_options()->set_system_prompt("You are Halo, a concise assistant.");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        const rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "AUTO+sys session create");
        const auto systems = generated_system_prompts();
        CHECK(systems.size() == 1, "one decision generate");
        if (systems.size() == 1) {
            const auto caller_pos = systems[0].find("You are Halo");
            const auto hint_pos = systems[0].find(kHint);
            CHECK(caller_pos != std::string::npos, "caller system prompt preserved");
            CHECK(hint_pos != std::string::npos, "hint appended");
            CHECK(caller_pos < hint_pos, "caller content precedes the hint");
        }
        rac_tool_calling_session_destroy_proto(handle);
    }

    // C) NONE → no hint (tools vetoed).
    if (!load_mock_llm())
        return 1;
    set_responses({"A direct answer."});
    {
        EventSink sink;
        auto request = make_request("Answer directly.");
        *request.mutable_options()->add_tools() = make_calculate_tool();
        request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_NONE);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        const rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "NONE session create");
        const auto systems = generated_system_prompts();
        CHECK(systems.size() == 1, "NONE generates once");
        if (systems.size() == 1) {
            CHECK(systems[0].find(kHint) == std::string::npos, "session NONE withholds the hint");
        }
        rac_tool_calling_session_destroy_proto(handle);
    }

    // D) Tool call then synthesis: decision turn has the hint, synthesis turn does not.
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        "The weather in Tokyo is sunny.",
    });
    {
        EventSink sink;
        auto request = make_request("Weather in Tokyo?");
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "synthesis session create");
        using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
        const auto* tool_ev = sink.find_first(EvCase::kToolCall);
        CHECK(tool_ev != nullptr, "paused on tool_call");
        runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
        step.set_session_handle(handle);
        if (tool_ev)
            step.set_tool_call_id(tool_ev->tool_call().id());
        step.set_result_json(R"({"temp":25})");
        std::vector<uint8_t> step_bytes;
        serialize(step, &step_bytes);
        rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
        CHECK(rc == RAC_SUCCESS, "step_with_result ok");
        const auto systems = generated_system_prompts();
        CHECK(systems.size() == 2, "decision + synthesis generations");
        if (systems.size() == 2) {
            CHECK(systems[0].find(kHint) != std::string::npos, "decision turn carries the hint");
            CHECK(systems[1].find(kHint) == std::string::npos, "synthesis turn drops the hint");
        }
        rac_tool_calling_session_destroy_proto(handle);
    }

    cleanup_environment();
    return 0;
}

// RUN-80 (grammar-engage): the SESSION path builds + parses bare-Pythonic on a grammar
// backend across turns. With keep_tools_available, the follow-up prompt must ALSO render
// bare `[name(args)]` (not <tool_call>), and a bare reply must parse into a call.
int test_session_grammar_keep_tools_bare_pythonic() {
    if (!load_mock_llm(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT))
        return 1;
    set_responses({
        R"([get_weather(location="Tokyo")])",
        R"([get_weather(location="Osaka")])",
    });
    {
        EventSink sink;
        auto request = make_request("Weather in Tokyo then Osaka?");
        request.mutable_options()->set_keep_tools_available(true);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "keep-tools grammar session create");
        using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
        const auto* tool_ev = sink.find_first(EvCase::kToolCall);
        CHECK(tool_ev != nullptr, "first bare [name(args)] reply parsed on the session path");
        if (tool_ev) {
            CHECK(tool_ev->tool_call().name() == "get_weather", "parsed the get_weather call");
        }
        runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
        step.set_session_handle(handle);
        if (tool_ev) {
            step.set_tool_call_id(tool_ev->tool_call().id());
        }
        step.set_result_json(R"({"temp":25})");
        std::vector<uint8_t> step_bytes;
        serialize(step, &step_bytes);
        rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
        CHECK(rc == RAC_SUCCESS, "step_with_result ok");
        const auto prompts = generated_prompts();
        CHECK(prompts.size() >= 2, "decision + keep-tools follow-up prompts");
        if (prompts.size() >= 2) {
            CHECK(prompts[0].find("[tool_name(") != std::string::npos,
                  "session decision prompt is bare-Pythonic");
            CHECK(prompts[1].find("[tool_name(") != std::string::npos,
                  "session keep-tools follow-up prompt is bare-Pythonic");
            CHECK(prompts[1].find("<tool_call>") == std::string::npos,
                  "session follow-up carries no <tool_call> tag");
        }
        rac_tool_calling_session_destroy_proto(handle);
    }

    cleanup_environment();
    return 0;
}

// #1415: with parallel_tool_calls a single generation can yield several calls.
// The session issues them one at a time, keeps every result, and builds the
// follow-up prompt from the whole batch.
int test_session_parallel_tool_calls_runs_batch_in_order() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool_calls":[)"
        R"({"name":"get_weather","arguments":{"location":"Tokyo"}},)"
        R"({"name":"calculate","arguments":{"expression":"6*7"}}]}</tool_call>)",
        "Tokyo is sunny and 6*7 is 42.",
    });

    EventSink sink;
    auto request = make_request("Weather in Tokyo and 6*7?");
    *request.mutable_options()->add_tools() = make_calculate_tool();
    request.mutable_options()->set_parallel_tool_calls(true);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "parallel session_create RAC_SUCCESS");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 1,
          "only the first call of the batch is issued before its result");
    const auto* first_ev = sink.find_first(EvCase::kToolCall);
    CHECK(first_ev != nullptr && first_ev->tool_call().name() == "get_weather",
          "first batch call is get_weather");
    CHECK(first_ev != nullptr &&
              first_ev->tool_call().arguments_json().find("Tokyo") != std::string::npos,
          "first batch call carries its arguments");
    const std::string first_id = first_ev ? first_ev->tool_call().id() : std::string();

    runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
    step.set_session_handle(handle);
    step.set_tool_call_id(first_id);
    step.set_result_json(R"({"temp":25})");
    std::vector<uint8_t> step_bytes;
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "first batch step accepted");

    CHECK(sink.count_kind(EvCase::kToolCall) == 2,
          "second call of the batch is issued after the first result");
    CHECK(generate_calls() == 1, "no follow-up generation while the batch is in flight");
    CHECK(sink.count_kind(EvCase::kFinalResult) == 0, "batch is not complete after one result");

    const auto* second_ev = sink.find_last(EvCase::kToolCall);
    CHECK(second_ev != nullptr && second_ev->tool_call().name() == "calculate",
          "second batch call is calculate");
    CHECK(second_ev != nullptr &&
              second_ev->tool_call().arguments_json().find("6*7") != std::string::npos,
          "second batch call carries its arguments");
    const std::string second_id = second_ev ? second_ev->tool_call().id() : std::string();
    CHECK(!first_id.empty() && !second_id.empty() && first_id != second_id,
          "batch calls have distinct ids");

    step.Clear();
    step.set_session_handle(handle);
    step.set_tool_call_id(second_id);
    step.set_result_json(R"({"value":42})");
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "second batch step accepted");

    CHECK(generate_calls() == 2, "one follow-up generation after the whole batch");
    CHECK(sink.count_kind(EvCase::kFinalResult) == 1, "one final_result after the batch");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 0, "no error for a valid batch");
    const auto* final_ev = sink.find_first(EvCase::kFinalResult);
    if (final_ev) {
        const auto& result = final_ev->final_result();
        CHECK(result.is_complete() == true, "parallel batch completes");
        CHECK(result.tool_calls_size() == 2, "final carries both tool calls");
        if (result.tool_calls_size() == 2) {
            CHECK(result.tool_calls(0).name() == "get_weather", "call order preserved (1)");
            CHECK(result.tool_calls(1).name() == "calculate", "call order preserved (2)");
        }
        CHECK(result.tool_results_size() == 2, "final carries both tool results");
        if (result.tool_results_size() == 2) {
            CHECK(result.tool_results(0).name() == "get_weather", "result order preserved (1)");
            CHECK(result.tool_results(1).name() == "calculate", "result order preserved (2)");
            CHECK(result.tool_results(0).tool_call_id() == first_id,
                  "first result keeps its call id");
            CHECK(result.tool_results(1).tool_call_id() == second_id,
                  "second result keeps its call id");
        }
        CHECK(result.iterations_used() == 2, "batch turn plus synthesis turn");
        CHECK(result.text().find("42") != std::string::npos, "synthesis text preserved");
    }

    const auto prompts = generated_prompts();
    CHECK(prompts.size() == 2, "decision + one follow-up generation");
    if (prompts.size() == 2) {
        CHECK(prompts[1].find("get_weather") != std::string::npos &&
                  prompts[1].find("\"temp\":25") != std::string::npos,
              "follow-up prompt includes the first result");
        CHECK(prompts[1].find("calculate") != std::string::npos &&
                  prompts[1].find("\"value\":42") != std::string::npos,
              "follow-up prompt includes the second result");
    }

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

// #1415: schema validation runs for every call in the batch, not only the first.
int test_session_parallel_tool_calls_validates_each_queued_call() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool_calls":[)"
        R"({"name":"get_weather","arguments":{"location":"Tokyo"}},)"
        R"({"name":"get_weather","arguments":{}}]}</tool_call>)",
    });

    EventSink sink;
    auto request = make_request("Weather in Tokyo?");
    request.mutable_options()->set_parallel_tool_calls(true);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "parallel validation session_create RAC_SUCCESS");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 1, "first call passes validation and is issued");

    runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
    step.set_session_handle(handle);
    if (const auto* first_ev = sink.find_first(EvCase::kToolCall)) {
        step.set_tool_call_id(first_ev->tool_call().id());
    }
    step.set_result_json(R"({"temp":25})");
    std::vector<uint8_t> step_bytes;
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "step reports the queued validation failure via events");

    CHECK(sink.count_kind(EvCase::kToolCall) == 1,
          "invalid queued call is never published to the host");
    CHECK(sink.count_kind(EvCase::kFinalResult) == 0, "failed batch emits no final_result");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 1, "invalid queued call emits one error");
    runanywhere::v1::SDKError error;
    CHECK(parse_first_error(sink, &error), "queued validation error decodes");
    CHECK(error.c_abi_code() == RAC_ERROR_VALIDATION_FAILED,
          "queued validation error carries validation failure");
    CHECK(error.message().find("location") != std::string::npos,
          "queued validation error names the missing argument");
    CHECK(generate_calls() == 1, "invalid queued call does not start another generation");

    step.Clear();
    step.set_session_handle(handle);
    step.set_result_json("{}");
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_ERROR_INVALID_STATE, "failed batch rejects further steps");

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

// #1415: the max_tool_calls budget applies to every call in the batch, including
// when the batch is parsed in a later turn with only one slot left.
int test_session_parallel_tool_calls_respects_max_tool_calls() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)",
        R"(<tool_call>{"tool_calls":[)"
        R"({"name":"get_weather","arguments":{"location":"Osaka"}},)"
        R"({"name":"calculate","arguments":{"expression":"6*7"}}]}</tool_call>)",
        "should not be generated",
    });

    EventSink sink;
    auto request = make_request("Weather in Tokyo then Osaka and 6*7?", 2);
    *request.mutable_options()->add_tools() = make_calculate_tool();
    request.mutable_options()->set_keep_tools_available(true);
    request.mutable_options()->set_parallel_tool_calls(true);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "budget session_create RAC_SUCCESS");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 1, "first turn issues one call");

    runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
    step.set_session_handle(handle);
    if (const auto* first_ev = sink.find_first(EvCase::kToolCall)) {
        step.set_tool_call_id(first_ev->tool_call().id());
    }
    step.set_result_json(R"({"temp":25})");
    std::vector<uint8_t> step_bytes;
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "first turn result accepted");

    CHECK(generate_calls() == 2, "second turn generated");
    CHECK(sink.count_kind(EvCase::kToolCall) == 2,
          "only the batch call within the remaining budget is issued");

    const auto* second_ev = sink.find_last(EvCase::kToolCall);
    CHECK(second_ev != nullptr && second_ev->tool_call().name() == "get_weather" &&
              second_ev->tool_call().arguments_json().find("Osaka") != std::string::npos,
          "second turn issues the first batch call");

    step.Clear();
    step.set_session_handle(handle);
    if (second_ev) {
        step.set_tool_call_id(second_ev->tool_call().id());
    }
    step.set_result_json(R"({"temp":26})");
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "second turn result accepted");

    CHECK(sink.count_kind(EvCase::kToolCall) == 2, "over-budget batch call is never issued");
    CHECK(sink.count_kind(EvCase::kFinalResult) == 0, "over-budget batch emits no final_result");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 1, "over-budget batch emits one error");
    runanywhere::v1::SDKError error;
    CHECK(parse_first_error(sink, &error), "budget error decodes");
    CHECK(error.c_abi_code() == RAC_ERROR_VALIDATION_FAILED,
          "budget error carries validation failure");
    CHECK(error.message() == "model requested another tool after max_tool_calls was reached",
          "budget error carries the max_tool_calls message");
    CHECK(generate_calls() == 2, "over-budget batch does not start another generation");

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

// #1415: both session grammar builds receive parallel_tool_calls, so a
// REQUIRED/SPECIFIC llama.cpp grammar admits one-or-more back-to-back calls.
int test_session_parallel_tool_calls_grammar_allows_batches() {
    if (!load_mock_llm())
        return 1;
    const auto grammar_for = [](runanywhere::v1::ToolChoiceMode mode) -> std::string {
        set_responses({
            R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)"
            R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Osaka"}}</tool_call>)",
        });
        EventSink sink;
        auto request = make_request("Weather in Tokyo and Osaka?");
        request.mutable_options()->set_auto_execute(false);
        request.mutable_options()->set_tool_choice(mode);
        if (mode == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC) {
            request.mutable_options()->set_forced_tool_name("get_weather");
        }
        request.mutable_options()->set_parallel_tool_calls(true);
        std::vector<uint8_t> bytes;
        serialize(request, &bytes);
        uint64_t handle = 0;
        const rac_result_t rc = rac_tool_calling_session_create_proto(
            bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
        CHECK(rc == RAC_SUCCESS, "grammar session_create RAC_SUCCESS");
        using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
        const auto* final = sink.find_first(EvCase::kFinalResult);
        CHECK(final && final->final_result().tool_calls_size() == 2 &&
                  final->final_result().tool_calls(1).arguments_json().find("Osaka") !=
                      std::string::npos,
              "both envelopes survive the backend stop sequences");
        const auto grammars = generated_grammars();
        CHECK(grammars.size() == 1, "one decision generate");
        const auto max_tokens = generated_max_tokens();
        const auto stops = generated_stop_sequences();
        CHECK(max_tokens.size() == 1 && max_tokens[0] == 512,
              "parallel decision is not capped at the single-call token budget");
        CHECK(stops.size() == 1 && stops[0].empty(),
              "parallel decision does not stop at the first closing tag");
        rac_tool_calling_session_destroy_proto(handle);
        return grammars.empty() ? std::string() : grammars[0];
    };

    const std::string required_grammar = grammar_for(runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED);
    CHECK(required_grammar.find("root ::= call+\n") != std::string::npos,
          "REQUIRED with parallel_tool_calls builds a one-or-more call grammar");
    const std::string specific_grammar = grammar_for(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC);
    CHECK(specific_grammar.find("root ::= call+\n") != std::string::npos,
          "SPECIFIC with parallel_tool_calls rebuilds a one-or-more call grammar");
    CHECK(specific_grammar.find(R"("\"get_weather\"")") != std::string::npos,
          "SPECIFIC parallel grammar still narrows to the forced tool");

    cleanup_environment();
    return 0;
}

// #1415: a forced parallel decision can emit two calls to the forced tool back
// to back; neither the closing-tag stop nor the single-call token cap may drop
// the second call.
int test_session_parallel_specific_runs_consecutive_calls() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Tokyo"}}</tool_call>)"
        R"(<tool_call>{"tool":"get_weather","arguments":{"location":"Osaka"}}</tool_call>)",
        "Tokyo and Osaka are both sunny.",
    });

    EventSink sink;
    auto request = make_request("Weather in Tokyo and Osaka?");
    request.mutable_options()->set_tool_choice(runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC);
    request.mutable_options()->set_forced_tool_name("get_weather");
    request.mutable_options()->set_parallel_tool_calls(true);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "parallel SPECIFIC session_create RAC_SUCCESS");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 1,
          "parallel SPECIFIC issues only the first call");
    const auto* first_ev = sink.find_first(EvCase::kToolCall);
    CHECK(first_ev != nullptr && first_ev->tool_call().name() == "get_weather" &&
              first_ev->tool_call().arguments_json().find("Tokyo") != std::string::npos,
          "first forced call reaches the host");
    const std::string first_id = first_ev ? first_ev->tool_call().id() : std::string();

    runanywhere::v1::ToolCallingSessionStepWithResultRequest step;
    step.set_session_handle(handle);
    step.set_tool_call_id(first_id);
    step.set_result_json(R"({"temp":25})");
    std::vector<uint8_t> step_bytes;
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "first forced call result accepted");

    CHECK(sink.count_kind(EvCase::kToolCall) == 2,
          "second forced call survives the first closing tag");
    const auto* second_ev = sink.find_last(EvCase::kToolCall);
    CHECK(second_ev != nullptr && second_ev->tool_call().name() == "get_weather" &&
              second_ev->tool_call().arguments_json().find("Osaka") != std::string::npos,
          "second forced call reaches the host");
    const std::string second_id = second_ev ? second_ev->tool_call().id() : std::string();
    CHECK(generate_calls() == 1, "no follow-up generation while the forced batch is in flight");

    step.Clear();
    step.set_session_handle(handle);
    step.set_tool_call_id(second_id);
    step.set_result_json(R"({"temp":27})");
    serialize(step, &step_bytes);
    rc = rac_tool_calling_session_step_with_result_proto(step_bytes.data(), step_bytes.size());
    CHECK(rc == RAC_SUCCESS, "second forced call result accepted");

    CHECK(generate_calls() == 2, "one follow-up generation after the forced batch");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 0, "forced batch emits no error");
    const auto* final_ev = sink.find_first(EvCase::kFinalResult);
    CHECK(final_ev != nullptr, "forced batch emits final_result");
    if (final_ev) {
        const auto& result = final_ev->final_result();
        CHECK(result.is_complete() == true, "forced batch completes");
        CHECK(result.tool_calls_size() == 2, "final carries both forced calls");
        CHECK(result.tool_results_size() == 2, "final carries both forced results");
        CHECK(result.text().find("sunny") != std::string::npos, "forced batch synthesis preserved");
    }

    const auto max_tokens = generated_max_tokens();
    const auto stops = generated_stop_sequences();
    CHECK(max_tokens.size() == 2 && max_tokens[0] == 512,
          "forced parallel decision skips the 192-token cap");
    CHECK(stops.size() == 2 && stops[0].empty(),
          "forced parallel decision has no closing-tag stop");

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

// #1415: with auto_execute=false every call in a parallel batch is handed back
// in final_result and none is issued to the host.
int test_session_parallel_tool_calls_auto_execute_false_returns_batch() {
    if (!load_mock_llm())
        return 1;
    set_responses({
        R"(<tool_call>{"tool_calls":[)"
        R"({"name":"get_weather","arguments":{"location":"Tokyo"}},)"
        R"({"name":"calculate","arguments":{"expression":"6*7"}}]}</tool_call>)",
    });

    EventSink sink;
    auto request = make_request("Weather in Tokyo and 6*7?");
    *request.mutable_options()->add_tools() = make_calculate_tool();
    request.mutable_options()->set_parallel_tool_calls(true);
    request.mutable_options()->set_auto_execute(false);
    std::vector<uint8_t> bytes;
    serialize(request, &bytes);

    uint64_t handle = 0;
    rac_result_t rc = rac_tool_calling_session_create_proto(
        bytes.data(), bytes.size(), sink_callback, &sink, capture_session_handle, &handle);
    CHECK(rc == RAC_SUCCESS, "auto_execute=false parallel session_create RAC_SUCCESS");

    using EvCase = runanywhere::v1::ToolCallingSessionEvent::KindCase;
    CHECK(sink.count_kind(EvCase::kToolCall) == 0, "no tool_call event when auto_execute=false");
    CHECK(sink.count_kind(EvCase::kFinalResult) == 1, "emits final_result immediately");
    CHECK(sink.count_kind(EvCase::kErrorBytes) == 0, "valid batch emits no error");
    CHECK(generate_calls() == 1, "batch is not followed by a synthesis generation");

    const auto* final_ev = sink.find_first(EvCase::kFinalResult);
    CHECK(final_ev != nullptr, "final captured");
    if (final_ev) {
        const auto& result = final_ev->final_result();
        CHECK(result.is_complete() == false, "is_complete is false when auto_execute=false");
        CHECK(result.tool_calls_size() == 2, "final carries both parsed calls");
        if (result.tool_calls_size() == 2) {
            CHECK(result.tool_calls(0).name() == "get_weather", "batch call order preserved (1)");
            CHECK(result.tool_calls(1).name() == "calculate", "batch call order preserved (2)");
        }
        CHECK(result.tool_results_size() == 0, "has no tool_results");
    }

    rac_tool_calling_session_destroy_proto(handle);
    cleanup_environment();
    return 0;
}

#endif

}  // namespace

int main() {
    try {
        std::fprintf(stdout, "test_tool_calling_session_proto\n");
#if !defined(RAC_HAVE_PROTOBUF)
        std::fprintf(stdout, "  skip: no protobuf\n");
        return 0;
#else
        test_session_emits_tool_call();
        test_session_repaired_key_collision_never_emits_call();
        test_step_with_result_emits_final();
        test_step_with_result_emits_final("\xC3\x28", "\xEF\xBF\xBD(");
        test_auto_execute_unset_defaults_to_true_and_pauses_for_tool_execution();
        test_auto_execute_false_in_session_completes_without_pausing();
        test_max_tool_calls_allows_final_synthesis();
        fail_count += test_forced_choice_grammar_drops_at_budget();
        fail_count += test_forced_choice_allows_plain_text_after_first_call();
        test_forced_tool_name_only_promotes_session_to_specific();
        test_none_vetoes_forced_name_in_session();
        test_none_blocks_session_call_when_validation_disabled();
        test_session_grammar_gated_on_framework();
        test_session_decision_hint_on_auto_path();
        test_session_grammar_keep_tools_bare_pythonic();
        fail_count += test_session_parallel_tool_calls_runs_batch_in_order();
        fail_count += test_session_parallel_tool_calls_validates_each_queued_call();
        fail_count += test_session_parallel_tool_calls_respects_max_tool_calls();
        fail_count += test_session_parallel_tool_calls_grammar_allows_batches();
        fail_count += test_session_parallel_specific_runs_consecutive_calls();
        fail_count += test_session_parallel_tool_calls_auto_execute_false_returns_batch();
        test_forced_target_blocks_wrong_session_call_when_validation_disabled();
        test_specific_session_target_must_be_nonempty_and_present();
        test_specific_and_required_sessions_reject_initial_no_call();
        test_step_rejects_mismatched_tool_call_id_without_mutation();
        test_reentrant_destroy_stops_remaining_queued_events();
        test_nested_reentrant_step_and_destroy_does_not_deadlock();
        test_cancel_before_tool_dispatch_prevents_host_side_effect();
        test_destroy_clears_state();
        if (g_registry) {
            rac_model_registry_destroy(g_registry);
            g_registry = nullptr;
        }
        std::fprintf(stdout, "  %d checks, %d failures\n", test_count, fail_count);
        return fail_count == 0 ? 0 : 1;
#endif
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FATAL: %s\n", e.what());
        return 1;
    } catch (...) {
        return 1;
    }
}

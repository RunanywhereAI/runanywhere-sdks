/**
 * @file tool_calling_session.cpp
 * @brief Tool-calling session state machine.
 *
 * Collapses the per-SDK 200-400 LOC tool-calling orchestration loop
 * (generate -> parse -> validate -> host-executes -> format follow-up
 * prompt -> generate) into one native session. SDK receives a stream
 * of ToolCallingSessionEvent (LLMStreamEvent / tool_call / final_result
 * / error) through a single callback.
 *
 * Reuses the existing proto primitives from tool_calling.cpp:
 *   - rac_tool_call_parse_proto       -> parse LLM output for tool calls
 *   - rac_tool_call_validate_proto    -> validate against registered tools
 *   - rac_tool_call_format_prompt_proto -> build initial + follow-up prompts
 *
 * And the existing LLM lifecycle-owned generation path:
 *   - acquire_lifecycle_llm + ops->generate
 *
 * SINGLE SOURCE OF TRUTH: the loop lives here. No per-SDK duplication.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "features/llm/rac_llm_lifecycle_bridge.h"
#include "features/llm/rac_llm_stream_internal.h"
#include "features/llm/tool_calling_generation_internal.h"
#include "features/llm/tool_calling_grammar.h"
#include "features/llm/tool_calling_internal.h"
#include "features/llm/tool_calling_result_internal.h"
#include "rac/core/rac_logger.h"
#include "rac/features/llm/rac_tool_calling.h"
#include "rac/foundation/rac_proto_buffer.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "errors.pb.h"
#include "llm_service.pb.h"
#include "tool_calling.pb.h"
#endif

namespace {

constexpr const char* kTag = "ToolCallingSession";
constexpr uint32_t kDefaultMaxToolCalls = 5;

#if defined(RAC_HAVE_PROTOBUF)

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

enum class SessionState {
    kIdle,
    kGenerating,
    kWaitingForTool,
    kCompleted,
    kFailed,
    kCancelled,
};

struct ToolCallingSession {
    uint64_t handle = 0;
    std::mutex mu;

    // In-flight LifecycleLlmRef tracking for cancel. The
    // generate caller holds `mu` while ops->generate runs; cancel calls must
    // come from another thread and CANNOT take `mu` (would deadlock). Instead
    // we publish a pointer to the in-flight ref under `active_ref_mu` (a
    // distinct mutex) and a `cancel_requested` atomic that latches a
    // pre-generate cancel so a cancel that arrives before active_ref is
    // published is still honored when generate eventually starts.
    std::mutex active_ref_mu;
    rac::llm::LifecycleLlmRef* active_ref = nullptr;
    bool generation_started = false;  // guarded by active_ref_mu
    std::recursive_mutex side_effect_admission_mu;
    std::atomic<bool> cancel_requested{false};
    std::atomic<bool> destroy_requested{false};

    rac_tool_calling_session_event_callback_fn callback = nullptr;
    void* user_data = nullptr;

    SessionState state = SessionState::kIdle;

    std::string user_prompt;
    runanywhere::v1::ToolCallFormatName format = runanywhere::v1::TOOL_CALL_FORMAT_NAME_JSON;
    uint32_t max_tool_calls = kDefaultMaxToolCalls;
    bool auto_execute = true;
    bool replace_system_prompt = false;
    bool require_json_arguments = false;
    bool keep_tools_available = false;
    bool validate_calls = true;
    // When true, one generation may yield several tool calls; they are issued
    // to the host one at a time before a single follow-up prompt.
    bool parallel_tool_calls = false;
    // Backend consumes rac_llm_options_t.grammar (QHexRT). Probed once at session
    // create; when true the tool prompt is built AND parsed in the bare-Pythonic
    // `[name(args)]` format the toolcall_opt grammar enforces (RUN-80).
    bool grammar_backend = false;

    rac::llm::tool_calling::GenerationState generation;
    rac::llm::tool_calling::GenerationTelemetryAgg telemetry;
    bool telemetry_published = false;  // guarded by mu

    // Request-level tool_choice / forced_tool_name overrides.
    bool has_tool_choice = false;
    runanywhere::v1::ToolChoiceMode tool_choice = runanywhere::v1::TOOL_CHOICE_MODE_UNSPECIFIED;
    std::string forced_tool_name;

    runanywhere::v1::ToolCallingOptions tool_options;

    uint32_t iteration = 0;
    uint64_t seq = 0;
    std::string current_prompt;
    std::vector<runanywhere::v1::ToolCall> all_tool_calls;
    std::vector<runanywhere::v1::ToolResult> all_tool_results;
    std::string final_text;
    std::string final_thinking_content;
    // Last producer/commons terminal reason. Never derived from tool call count.
    runanywhere::v1::FinishReason last_finish_reason =
        runanywhere::v1::FINISH_REASON_UNSPECIFIED;

    std::string pending_tool_call_id;
    std::string pending_tool_name;
    // Remaining calls parsed from the same generation under parallel_tool_calls.
    // Each is admitted once the previous pending call's result is collected.
    std::vector<runanywhere::v1::ToolCall> pending_tool_calls;

    // Deferred-dispatch queue. emit_event runs
    // under session->mu (held by create_proto / step_with_result_proto while
    // run_generate_loop runs); invoking session.callback directly would
    // deadlock if the host callback re-entered rac_tool_calling_session_*
    // on the same handle. Instead we serialize the event under the lock,
    // append the bytes here, and dispatch after the lock is released by the
    // outer scope (see drain_and_dispatch).
    std::vector<std::vector<uint8_t>> pending_dispatches;
    std::atomic<int> callbacks_in_flight{0};
};

bool is_terminal(SessionState state) {
    return state == SessionState::kCompleted || state == SessionState::kFailed ||
           state == SessionState::kCancelled;
}

void publish_session_telemetry_once(ToolCallingSession& session) {
    if (session.telemetry_published) {
        return;
    }
    session.telemetry_published = true;
    rac::llm::tool_calling::publish_tool_loop_telemetry(session.telemetry);
}

struct SessionTelemetryTerminalScope {
    ToolCallingSession& session;
    ~SessionTelemetryTerminalScope() {
        if (is_terminal(session.state)) {
            publish_session_telemetry_once(session);
        }
    }
};

bool apply_explicit_tool_choice(ToolCallingSession* session, std::string* out_error) {
    if (!session) {
        return false;
    }

    // NONE is an authorization veto and must win over forced_tool_name.
    if (session->has_tool_choice &&
        session->tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_NONE) {
        session->forced_tool_name.clear();
        return true;
    }

    // REQUIRED with no tools advertised can never be satisfied — reject up front rather
    // than emit a "you must call a tool" prompt that fails downstream (mirrors run-loop).
    if (session->has_tool_choice &&
        session->tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED &&
        session->tool_options.tools_size() == 0 && session->forced_tool_name.empty()) {
        if (out_error) {
            *out_error = "tool_choice=REQUIRED requires at least one tool";
        }
        return false;
    }

    if (!session->forced_tool_name.empty()) {
        session->has_tool_choice = true;
        session->tool_choice = runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC;
    }

    if (!session->has_tool_choice ||
        session->tool_choice != runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC) {
        return true;
    }
    if (session->forced_tool_name.empty()) {
        if (out_error) {
            *out_error = "tool_choice=SPECIFIC requires a non-empty forced_tool_name";
        }
        return false;
    }
    for (const auto& tool : session->tool_options.tools()) {
        if (tool.name() == session->forced_tool_name) {
            return true;
        }
    }
    if (out_error) {
        *out_error = "tool_choice=SPECIFIC target is not present in request.tools: " +
                     session->forced_tool_name;
    }
    return false;
}

bool tool_choice_requires_call(const ToolCallingSession& session) {
    return session.has_tool_choice &&
           (session.tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED ||
            session.tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC);
}

std::string missing_required_tool_call_error(const ToolCallingSession& session) {
    return session.tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC
               ? "tool_choice=SPECIFIC requires a tool call"
               : "tool_choice=REQUIRED requires a tool call";
}

std::string tool_choice_policy_error(const ToolCallingSession& session,
                                     const runanywhere::v1::ToolCall& tool_call) {
    if (session.has_tool_choice && session.tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_NONE) {
        return "Tool calls are disabled by tool_choice=NONE";
    }
    if (session.has_tool_choice &&
        session.tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC &&
        tool_call.name() != session.forced_tool_name) {
        return "Tool call must use tool_choice=SPECIFIC target: " + session.forced_tool_name;
    }
    return {};
}

struct SessionRegistry {
    std::mutex mu;
    std::atomic<uint64_t> next_handle{1};
    std::unordered_map<uint64_t, std::shared_ptr<ToolCallingSession>> sessions;
};

SessionRegistry& registry() {
    static SessionRegistry inst;
    return inst;
}

std::shared_ptr<ToolCallingSession> lookup_session(uint64_t handle) {
    auto& reg = registry();
    std::lock_guard<std::mutex> lg(reg.mu);
    auto it = reg.sessions.find(handle);
    return it == reg.sessions.end() ? nullptr : it->second;
}

thread_local std::vector<ToolCallingSession*> g_dispatch_stack;

int current_thread_dispatch_depth(const ToolCallingSession* session) {
    int depth = 0;
    for (const auto* active_session : g_dispatch_stack) {
        if (active_session == session) {
            ++depth;
        }
    }
    return depth;
}

void emit_event(ToolCallingSession& session, runanywhere::v1::ToolCallingSessionEvent event) {
    event.set_seq(++session.seq);
    // Serialize under the lock the caller holds,
    // queue bytes for deferred dispatch. drain_and_dispatch (invoked after the
    // outer session_lock is released) fires session.callback for each entry.
    const size_t size = event.ByteSizeLong();
    std::vector<uint8_t> bytes(size);
    if (size > 0) {
        (void)event.SerializeToArray(bytes.data(), static_cast<int>(bytes.size()));
    }
    session.pending_dispatches.push_back(std::move(bytes));
}

// Dispatch queued events after the caller has
// released session->mu. Snapshots the callback/user_data and pending bytes
// under the registry mutex via session.mu, then releases before invoking the
// host callback so a re-entrant call into rac_tool_calling_session_* on the
// same handle does not self-deadlock.
//
// The per-session in-flight count lets destroy wait only for callbacks that
// belong to this handle. The thread-local stack tracks nested dispatches for
// this session so a re-entrant destroy never waits for callback frames on its
// own thread.
void drain_and_dispatch(const std::shared_ptr<ToolCallingSession>& session) {
    if (!session)
        return;
    session->callbacks_in_flight.fetch_add(1, std::memory_order_acq_rel);
    struct DispatchGuard {
        ToolCallingSession& session;
        ~DispatchGuard() { session.callbacks_in_flight.fetch_sub(1, std::memory_order_acq_rel); }
    } dispatch_guard{*session};
    std::vector<std::vector<uint8_t>> drained;
    rac_tool_calling_session_event_callback_fn cb = nullptr;
    void* ud = nullptr;
    {
        std::lock_guard<std::mutex> lock(session->mu);
        if (session->pending_dispatches.empty()) {
            return;
        }
        drained.swap(session->pending_dispatches);
        cb = session->callback;
        ud = session->user_data;
    }
    if (!cb)
        return;
    struct DispatchMarker {
        explicit DispatchMarker(ToolCallingSession* current) {
            g_dispatch_stack.push_back(current);
        }
        ~DispatchMarker() { g_dispatch_stack.pop_back(); }
    } dispatch_marker{session.get()};
    for (auto& payload : drained) {
        if (session->destroy_requested.load(std::memory_order_acquire)) {
            break;
        }

        runanywhere::v1::ToolCallingSessionEvent event;
        const bool is_tool_call =
            !payload.empty() &&
            event.ParseFromArray(payload.data(), static_cast<int>(payload.size())) &&
            event.kind_case() == runanywhere::v1::ToolCallingSessionEvent::kToolCall;
        if (is_tool_call) {
            // The callback is the host-execution admission boundary. Holding
            // this recursive mutex through publication gives cancel/destroy a
            // deterministic winner while allowing either operation to be
            // called re-entrantly by the callback itself.
            std::lock_guard<std::recursive_mutex> admission_guard(
                session->side_effect_admission_mu);
            if (session->cancel_requested.load(std::memory_order_acquire) ||
                session->destroy_requested.load(std::memory_order_acquire)) {
                continue;
            }
            cb(payload.data(), payload.size(), ud);
        } else {
            cb(payload.empty() ? nullptr : payload.data(), payload.size(), ud);
        }

        // A callback may destroy its own session and free user_data as soon as
        // destroy returns. Never publish a later payload from this snapshot.
        if (session->destroy_requested.load(std::memory_order_acquire)) {
            break;
        }
    }
}

void emit_error_event(ToolCallingSession& session, int32_t c_abi_code, const std::string& message) {
    runanywhere::v1::SDKError sdk_error;
    sdk_error.set_message(message);
    sdk_error.set_c_abi_code(c_abi_code);
    sdk_error.set_component("llm");
    sdk_error.set_timestamp_ms(now_ms());
    std::string error_bytes;
    (void)sdk_error.SerializeToString(&error_bytes);

    runanywhere::v1::ToolCallingSessionEvent event;
    event.set_error_bytes(error_bytes);
    emit_event(session, std::move(event));
}

void emit_final_event(ToolCallingSession& session, bool is_complete) {
    runanywhere::v1::ToolCallingSessionEvent event;
    auto* final_result = event.mutable_final_result();
    final_result->set_text(session.final_text);
    if (!session.final_thinking_content.empty()) {
        final_result->set_thinking_content(session.final_thinking_content);
    }
    for (const auto& tc : session.all_tool_calls) {
        *final_result->add_tool_calls() = tc;
    }
    for (const auto& tr : session.all_tool_results) {
        *final_result->add_tool_results() = tr;
    }
    final_result->set_is_complete(is_complete);
    final_result->set_iterations_used(static_cast<int32_t>(session.iteration));
    // Propagate the last producer/commons reason. Never invent TOOL_CALLS /
    // STOP from the call-list size.
    final_result->set_finish_reason(session.last_finish_reason);
    rac::llm::tool_calling::set_tool_result_usage(final_result, session.telemetry);
    rac::llm::tool_calling::ensure_web_search_attribution(final_result);
    emit_event(session, std::move(event));
}

void emit_llm_chunk(ToolCallingSession& session, const std::string& text, bool is_final,
                    const std::string& finish_reason) {
    // timestamp_us/is_final/kind were all deleted from LLMStreamEvent
    // (idl/llm_service.proto): event_kind is now the sole discriminator, and
    // finish_reason widened from a bare string to the FinishReason enum.
    runanywhere::v1::LLMStreamEvent stream;
    stream.set_seq(session.seq + 1);
    stream.set_token(text);
    if (is_final) {
        stream.set_event_kind(runanywhere::v1::LLM_STREAM_EVENT_KIND_COMPLETED);
        stream.set_finish_reason(static_cast<runanywhere::v1::FinishReason>(
            rac::llm::finish_reason_from_string(finish_reason.c_str())));
    } else {
        stream.set_event_kind(runanywhere::v1::LLM_STREAM_EVENT_KIND_TOKEN);
    }
    std::string stream_bytes;
    (void)stream.SerializeToString(&stream_bytes);

    runanywhere::v1::ToolCallingSessionEvent event;
    event.set_llm_stream_event_bytes(stream_bytes);
    emit_event(session, std::move(event));
}

void emit_tool_call_event(ToolCallingSession& session, const runanywhere::v1::ToolCall& call) {
    runanywhere::v1::ToolCallingSessionEvent event;
    *event.mutable_tool_call() = call;
    emit_event(session, std::move(event));
}

runanywhere::v1::ToolCallingOptions build_options_snapshot(const ToolCallingSession& session) {
    runanywhere::v1::ToolCallingOptions options = session.tool_options;
    options.set_format(session.format);
    options.set_max_tool_calls(static_cast<int32_t>(session.max_tool_calls));
    options.set_keep_tools_available(session.keep_tools_available);
    // ToolCallingOptions.max_tokens/temperature were deleted outright
    // (idl/tool_calling.proto, llm-tool-options-no-shadow) — they duplicated
    // the enclosing LLMGenerationOptions wherever one exists; there is no
    // field here to forward session.generation.{max_tokens,temperature} onto.
    if (!session.generation.system_prompt.empty()) {
        options.set_system_prompt(session.generation.system_prompt);
    }
    // Honor request-level tool_choice / forced_tool_name on the
    // snapshot consumed by the format/validate proto helpers.
    if (session.has_tool_choice) {
        options.set_tool_choice(session.tool_choice);
    }
    if (!session.forced_tool_name.empty()) {
        options.set_forced_tool_name(session.forced_tool_name);
    }
    options.set_auto_execute(session.auto_execute);
    options.set_replace_system_prompt(session.replace_system_prompt);
    options.set_require_json_arguments(session.require_json_arguments);
    options.set_parallel_tool_calls(session.parallel_tool_calls);
    return options;
}

std::string build_initial_prompt(const ToolCallingSession& session) {
    runanywhere::v1::ToolPromptFormatRequest request;
    request.set_user_prompt(session.user_prompt);
    *request.mutable_options() = build_options_snapshot(session);

    const size_t req_size = request.ByteSizeLong();
    std::vector<uint8_t> req_bytes(req_size);
    if (req_size > 0 &&
        !request.SerializeToArray(req_bytes.data(), static_cast<int>(req_bytes.size()))) {
        return {};
    }

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    // Grammar backends build in the bare-Pythonic format (RUN-80); see run-loop path.
    rac_result_t rc = session.grammar_backend
                          ? rac_tool_call_format_prompt_grammar_proto(
                                req_bytes.empty() ? nullptr : req_bytes.data(), req_bytes.size(),
                                &out)
                          : rac_tool_call_format_prompt_proto(
                                req_bytes.empty() ? nullptr : req_bytes.data(), req_bytes.size(),
                                &out);
    if (rc != RAC_SUCCESS) {
        rac_proto_buffer_free(&out);
        return {};
    }

    runanywhere::v1::ToolPromptFormatResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    rac_proto_buffer_free(&out);
    return result.formatted_prompt();
}

std::string build_followup_prompt(const ToolCallingSession& session, bool keep_tools_available) {
    runanywhere::v1::ToolPromptFormatRequest request;
    request.set_user_prompt(session.user_prompt);
    *request.mutable_options() = build_options_snapshot(session);
    request.mutable_options()->set_keep_tools_available(keep_tools_available);
    for (const auto& tool_result : session.all_tool_results) {
        *request.add_tool_results() = tool_result;
    }

    const size_t req_size = request.ByteSizeLong();
    std::vector<uint8_t> req_bytes(req_size);
    if (req_size > 0 &&
        !request.SerializeToArray(req_bytes.data(), static_cast<int>(req_bytes.size()))) {
        return {};
    }

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    // Grammar backends build in the bare-Pythonic format (RUN-80); see run-loop path.
    rac_result_t rc = session.grammar_backend
                          ? rac_tool_call_format_prompt_grammar_proto(
                                req_bytes.empty() ? nullptr : req_bytes.data(), req_bytes.size(),
                                &out)
                          : rac_tool_call_format_prompt_proto(
                                req_bytes.empty() ? nullptr : req_bytes.data(), req_bytes.size(),
                                &out);
    if (rc != RAC_SUCCESS) {
        rac_proto_buffer_free(&out);
        return {};
    }

    runanywhere::v1::ToolPromptFormatResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    rac_proto_buffer_free(&out);
    return result.formatted_prompt();
}

bool parse_tool_call_from_output(const ToolCallingSession& session, const std::string& llm_output,
                                 std::string* out_clean_text,
                                 std::vector<runanywhere::v1::ToolCall>* out_tool_calls) {
    // Strip a leading thinking block before the bare-Pythonic detector, which is
    // anchored at the first non-space character (deliberately, so prose and
    // markdown links can never look like a call). A reasoning model always emits
    // its thinking first, so without this its perfectly-formed call is invisible
    // and is returned to the user as the answer instead of being executed. Same
    // reasoning, same fix, as the run-loop path.
    std::string body = llm_output;
    if (session.grammar_backend) {
        std::string thinking;
        rac::llm::tool_calling::split_display_text_and_thinking(llm_output, &body, &thinking,
                                                                session.generation);
    }

    runanywhere::v1::ToolParseRequest request;
    request.set_text(body);
    auto* options = request.mutable_options();
    *options = build_options_snapshot(session);
    // Grammar backends emit bare `[name(args)]` (no format tag) — drop the format hint so
    // the parser auto-detects it (bare call -> Pythonic parser; plain text -> no call).
    if (session.grammar_backend) {
        options->clear_format();
    }

    const size_t req_size = request.ByteSizeLong();
    std::vector<uint8_t> req_bytes(req_size);
    if (req_size > 0 &&
        !request.SerializeToArray(req_bytes.data(), static_cast<int>(req_bytes.size()))) {
        return false;
    }

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_tool_call_parse_proto(req_bytes.empty() ? nullptr : req_bytes.data(),
                                                req_bytes.size(), &out);
    if (rc != RAC_SUCCESS) {
        rac_proto_buffer_free(&out);
        return false;
    }

    runanywhere::v1::ToolParseResult result;
    if (out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    }
    rac_proto_buffer_free(&out);

    // No call: the RAW output, unchanged, so the display split downstream still
    // sees the thinking block. A call: the decision turn's pre-call text is
    // superseded by the synthesis turn, so the parser's remainder is enough.
    if (out_clean_text) {
        *out_clean_text = (result.has_tool_call() && result.tool_calls_size() > 0)
                              ? result.remaining_text()
                              : llm_output;
    }
    if (result.has_tool_call() && result.tool_calls_size() > 0) {
        if (out_tool_calls) {
            out_tool_calls->clear();
            // The parse ABI emits one call unless parallel_tool_calls was set
            // on the options snapshot; either way, forward everything.
            const int limit = session.parallel_tool_calls ? result.tool_calls_size() : 1;
            out_tool_calls->reserve(static_cast<size_t>(limit));
            for (int i = 0; i < limit; ++i) {
                out_tool_calls->push_back(result.tool_calls(i));
            }
        }
        return true;
    }
    return false;
}

runanywhere::v1::ToolCallValidationResult
validate_tool_call(const ToolCallingSession& session, const runanywhere::v1::ToolCall& tool_call) {
    runanywhere::v1::ToolCallValidationRequest request;
    *request.mutable_tool_call() = tool_call;
    *request.mutable_options() = build_options_snapshot(session);

    runanywhere::v1::ToolCallValidationResult empty_result;
    const size_t req_size = request.ByteSizeLong();
    std::vector<uint8_t> req_bytes(req_size);
    if (req_size > 0 &&
        !request.SerializeToArray(req_bytes.data(), static_cast<int>(req_bytes.size()))) {
        empty_result.set_is_valid(false);
        empty_result.set_error_message("failed to serialize validation request");
        return empty_result;
    }

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_tool_call_validate_proto(req_bytes.empty() ? nullptr : req_bytes.data(),
                                                   req_bytes.size(), &out);

    runanywhere::v1::ToolCallValidationResult result;
    if (rc == RAC_SUCCESS && out.data && out.size > 0) {
        (void)result.ParseFromArray(out.data, static_cast<int>(out.size));
    } else {
        result.set_is_valid(false);
        result.set_error_message(out.error_message ? out.error_message
                                                   : "validation proto call failed");
    }
    rac_proto_buffer_free(&out);
    return result;
}

// Records a call rejected by tool-choice policy or schema validation: the call
// and a failed ToolResult stay in the transcript, the error is published, and
// the session becomes terminal.
void fail_tool_call(ToolCallingSession& session, const runanywhere::v1::ToolCall& tool_call,
                    const std::string& message) {
    runanywhere::v1::ToolResult failed;
    failed.set_tool_call_id(tool_call.id());
    failed.set_name(tool_call.name());
    failed.set_error(message);
    failed.set_is_error(true);
    failed.set_started_at_ms(now_ms());
    failed.set_completed_at_ms(now_ms());
    session.all_tool_calls.push_back(tool_call);
    session.all_tool_results.push_back(failed);

    emit_error_event(session, RAC_ERROR_VALIDATION_FAILED, message);
    session.pending_tool_calls.clear();
    session.pending_tool_call_id.clear();
    session.pending_tool_name.clear();
    session.state = SessionState::kFailed;
}

bool can_call_more_tools(const ToolCallingSession& session) {
    return session.keep_tools_available &&
           session.all_tool_calls.size() < session.max_tool_calls;
}

bool check_tool_call_budget(ToolCallingSession& session) {
    if (session.all_tool_calls.size() < session.max_tool_calls) {
        return true;
    }
    emit_error_event(session, RAC_ERROR_VALIDATION_FAILED,
                     "model requested another tool after max_tool_calls was reached");
    session.pending_tool_calls.clear();
    session.pending_tool_call_id.clear();
    session.pending_tool_name.clear();
    session.state = SessionState::kFailed;
    return false;
}

bool validate_parsed_call(ToolCallingSession& session, runanywhere::v1::ToolCall& tool_call) {
    if (!session.validate_calls) {
        return true;
    }
    auto validation = validate_tool_call(session, tool_call);
    if (!validation.is_valid()) {
        std::string msg = validation.error_message();
        if (msg.empty() && validation.validation_errors_size() > 0) {
            msg = validation.validation_errors(0);
        }
        if (msg.empty()) {
            msg = "tool call validation failed";
        }
        fail_tool_call(session, tool_call, msg);
        return false;
    }
    if (!validation.normalized_arguments_json().empty()) {
        tool_call.set_arguments_json(validation.normalized_arguments_json());
    }
    return true;
}

// Admits the next call queued from the current generation's parallel batch.
// Budget, tool-choice policy and schema validation run per call, then the call
// is published to the host and the session waits for its result. Caller holds
// session.mu.
void dispatch_queued_tool_call(ToolCallingSession& session) {
    runanywhere::v1::ToolCall tool_call = std::move(session.pending_tool_calls.front());
    session.pending_tool_calls.erase(session.pending_tool_calls.begin());

    if (!check_tool_call_budget(session)) {
        return;
    }
    // Tool-choice policy is an authorization constraint, not optional
    // schema validation. It must run even when validate_calls=false.
    const std::string policy_error = tool_choice_policy_error(session, tool_call);
    if (!policy_error.empty()) {
        fail_tool_call(session, tool_call, policy_error);
        return;
    }
    if (!validate_parsed_call(session, tool_call)) {
        return;
    }

    std::lock_guard<std::recursive_mutex> admission_guard(session.side_effect_admission_mu);
    if (session.cancel_requested.load(std::memory_order_acquire)) {
        emit_error_event(session, RAC_ERROR_CANCELLED, "LLM generation cancelled");
        session.pending_tool_calls.clear();
        session.pending_tool_call_id.clear();
        session.pending_tool_name.clear();
        session.state = SessionState::kCancelled;
        return;
    }
    session.all_tool_calls.push_back(tool_call);
    session.pending_tool_call_id = tool_call.id();
    session.pending_tool_name = tool_call.name();
    emit_tool_call_event(session, tool_call);
    session.state = SessionState::kWaitingForTool;
}

void run_generate_loop(ToolCallingSession& session) {
    // A session may suspend for host tool execution between generations. Keep
    // one aggregate across every step and publish only when the logical
    // request becomes terminal (or is explicitly destroyed while suspended).
    SessionTelemetryTerminalScope telemetry_scope{session};

    session.iteration++;
    RAC_LOG_DEBUG(kTag, "generation iteration %u; tool calls %zu/%u", session.iteration,
                  session.all_tool_calls.size(), session.max_tool_calls);

    std::string response;
    rac_result_t rc = RAC_SUCCESS;
    auto step_generation = rac::llm::tool_calling::generation_for_tool_step(
        session.generation, session.iteration, session.has_tool_choice, session.tool_choice,
        session.format, session.parallel_tool_calls);
    const bool call_requirement_met = !session.all_tool_calls.empty();
    // Tools are "live" this turn when a call is still possible: not vetoed by
    // tool_choice=NONE and not a pure post-call synthesis turn. Drives BOTH the QHexRT
    // grammar gate and the tool-decision system hint below; the shared predicate keeps
    // this in lockstep with the run-loop path.
    const bool more_tools_allowed = can_call_more_tools(session);
    const bool tools_live_this_turn = rac::llm::tool_calling::tool_grammar_constrained_this_turn(
        session.has_tool_choice && session.tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_NONE,
        call_requirement_met, more_tools_allowed);
    if (!tools_live_this_turn) {
        step_generation.grammar_gbnf.clear();
        step_generation.grammar_qhexrt.clear();
    } else if (session.has_tool_choice &&
               session.tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_SPECIFIC &&
               !session.forced_tool_name.empty() &&
               (session.format == runanywhere::v1::TOOL_CALL_FORMAT_NAME_JSON ||
                session.grammar_backend)) {
        // tool_choice=SPECIFIC: rebuild grammars narrowed to the ONE forced tool
        // so decoding can only emit that call (see the run-loop path). Once the
        // call requirement is met, use the optional-call form.
        auto grammar = rac::llm::tool_calling::build_tool_call_grammar(
            session.tool_options, session.has_tool_choice, session.tool_choice,
            session.forced_tool_name, session.parallel_tool_calls,
            /*require_call=*/!call_requirement_met);
        step_generation.grammar_gbnf =
            session.grammar_backend ? std::string() : std::move(grammar.gbnf);
        step_generation.grammar_qhexrt = std::move(grammar.qhexrt);
    } else if (call_requirement_met && session.has_tool_choice &&
               session.tool_choice == runanywhere::v1::TOOL_CHOICE_MODE_REQUIRED &&
               (session.format == runanywhere::v1::TOOL_CALL_FORMAT_NAME_JSON ||
                session.grammar_backend)) {
        // REQUIRED is satisfied by the first call; follow-up turns may answer
        // in plain text or optionally call another tool.
        auto grammar = rac::llm::tool_calling::build_tool_call_grammar(
            session.tool_options, session.has_tool_choice, session.tool_choice, std::string(),
            session.parallel_tool_calls, /*require_call=*/false);
        step_generation.grammar_gbnf =
            session.grammar_backend ? std::string() : std::move(grammar.gbnf);
        step_generation.grammar_qhexrt = std::move(grammar.qhexrt);
    }
    // Stop over-calling (RUN-80): on the AUTO decision path add the device-proven
    // "only call when genuinely needed" hint to the system prompt (see the run-loop path).
    // Skipped while a REQUIRED/SPECIFIC call is still required; once it has been made,
    // follow-up turns are AUTO-like and may answer in plain text.
    const bool force_a_call = !call_requirement_met && tool_choice_requires_call(session);
    if (rac::llm::tool_calling::tool_decision_hint_this_turn(tools_live_this_turn, force_a_call)) {
        rac::llm::tool_calling::append_tool_decision_hint(&step_generation.system_prompt);
    }
    rac::llm::tool_calling::GenerationCancelBinding cancel_binding{
        &session.active_ref_mu, &session.active_ref, &session.cancel_requested,
        &session.generation_started};
    if (!rac::llm::tool_calling::run_generate_once(step_generation, cancel_binding,
                                                   session.current_prompt, &response, &rc,
                                                   &session.telemetry,
                                                   &session.last_finish_reason)) {
        // Distinguish cancel from other generate failures.
        // A cancel that landed before or during generate makes the session
        // terminal — emit a cancel error and mark state kCancelled so the
        // public step_with_result_proto guard rejects further steps.
        const bool cancelled = session.cancel_requested.load(std::memory_order_acquire);
        const char* msg = cancelled ? "LLM generation cancelled" : "LLM generation failed";
        session.last_finish_reason = cancelled ? runanywhere::v1::FINISH_REASON_CANCELLED
                                               : runanywhere::v1::FINISH_REASON_ERROR;
        emit_error_event(session, static_cast<int32_t>(rc), msg);
        session.state = cancelled ? SessionState::kCancelled : SessionState::kFailed;
        return;
    }

    session.generation.thinking_tags_resolved = step_generation.thinking_tags_resolved;
    session.generation.thinking_open_tag = std::move(step_generation.thinking_open_tag);
    session.generation.thinking_close_tag = std::move(step_generation.thinking_close_tag);

    if (session.cancel_requested.load(std::memory_order_acquire)) {
        emit_error_event(session, RAC_ERROR_CANCELLED, "LLM generation cancelled");
        session.state = SessionState::kCancelled;
        return;
    }

    std::string clean_text;
    std::vector<runanywhere::v1::ToolCall> parsed_calls;
    const bool has_call =
        parse_tool_call_from_output(session, response, &clean_text, &parsed_calls);

    rac::llm::tool_calling::split_display_text_and_thinking(
        clean_text, &session.final_text, &session.final_thinking_content, session.generation);

    if (!has_call) {
        if (session.all_tool_calls.empty() && tool_choice_requires_call(session)) {
            emit_error_event(session, RAC_ERROR_VALIDATION_FAILED,
                             missing_required_tool_call_error(session));
            session.state = SessionState::kFailed;
            return;
        }
        emit_llm_chunk(session, session.final_text, true, "stop");
        RAC_LOG_DEBUG(kTag, "no tool call found; loop complete");
        emit_final_event(session, true);
        session.state = SessionState::kCompleted;
        return;
    }

    // The first call keeps the single-call ordering: budget and tool-choice
    // policy are checked before the completed LLM chunk is published, schema
    // validation after it. Further calls from the same parallel batch run the
    // same checks one at a time in dispatch_queued_tool_call.
    if (!check_tool_call_budget(session)) {
        return;
    }
    const std::string policy_error = tool_choice_policy_error(session, parsed_calls.front());
    if (!policy_error.empty()) {
        fail_tool_call(session, parsed_calls.front(), policy_error);
        return;
    }

    emit_llm_chunk(session, session.final_text, true, "stop");

    // Cross-turn constraint: every call parsed from this generation is one
    // batch, so the check keys off the count recorded before the batch.
    if (!session.all_tool_calls.empty() && !session.keep_tools_available) {
        emit_error_event(session, RAC_ERROR_VALIDATION_FAILED,
                         "model requested another tool after tools were removed");
        session.pending_tool_calls.clear();
        session.state = SessionState::kFailed;
        return;
    }

    if (!validate_parsed_call(session, parsed_calls.front())) {
        return;
    }

    if (!session.auto_execute) {
        std::lock_guard<std::recursive_mutex> admission_guard(session.side_effect_admission_mu);
        if (session.cancel_requested.load(std::memory_order_acquire)) {
            emit_error_event(session, RAC_ERROR_CANCELLED, "LLM generation cancelled");
            session.state = SessionState::kCancelled;
            return;
        }
        session.all_tool_calls.push_back(parsed_calls.front());
        // Hand back every call from the batch and execute none.
        for (size_t i = 1; i < parsed_calls.size(); ++i) {
            auto& call = parsed_calls[i];
            if (!check_tool_call_budget(session)) {
                return;
            }
            const std::string queued_policy_error = tool_choice_policy_error(session, call);
            if (!queued_policy_error.empty()) {
                fail_tool_call(session, call, queued_policy_error);
                return;
            }
            if (!validate_parsed_call(session, call)) {
                return;
            }
            session.all_tool_calls.push_back(call);
        }
        emit_final_event(session, false);
        session.state = SessionState::kCompleted;
        return;
    }

    {
        std::lock_guard<std::recursive_mutex> admission_guard(session.side_effect_admission_mu);
        if (session.cancel_requested.load(std::memory_order_acquire)) {
            emit_error_event(session, RAC_ERROR_CANCELLED, "LLM generation cancelled");
            session.state = SessionState::kCancelled;
            return;
        }
        session.all_tool_calls.push_back(parsed_calls.front());
        session.pending_tool_call_id = parsed_calls.front().id();
        session.pending_tool_name = parsed_calls.front().name();
        emit_tool_call_event(session, parsed_calls.front());
        session.state = SessionState::kWaitingForTool;
        // The rest of a parallel batch is issued as each pending result comes
        // back (see step_with_result_proto).
        session.pending_tool_calls.assign(std::make_move_iterator(parsed_calls.begin() + 1),
                                          std::make_move_iterator(parsed_calls.end()));
    }
    return;
}

#endif  // RAC_HAVE_PROTOBUF

}  // namespace

extern "C" rac_result_t rac_tool_calling_session_create_proto(
    const uint8_t* request_proto_bytes, size_t request_proto_size,
    rac_tool_calling_session_event_callback_fn callback, void* user_data,
    rac_tool_calling_handle_published_callback_fn on_handle_published, void* on_handle_user_data) {
    if (!callback || !on_handle_published) {
        return RAC_ERROR_NULL_POINTER;
    }

#if !defined(RAC_HAVE_PROTOBUF)
    (void)request_proto_bytes;
    (void)request_proto_size;
    (void)user_data;
    (void)on_handle_user_data;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    if (request_proto_size > 0 && !request_proto_bytes) {
        return RAC_ERROR_NULL_POINTER;
    }

    runanywhere::v1::ToolCallingSessionCreateRequest request;
    if (request_proto_size > 0 &&
        !request.ParseFromArray(request_proto_bytes, static_cast<int>(request_proto_size))) {
        return RAC_ERROR_DECODING_ERROR;
    }
    if (request.prompt().empty()) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // ToolCallingSessionCreateRequest is now 3 fields — prompt(1), history(2),
    // ToolCallingOptions options(3) — after tools-collapse-options-and-session-request
    // (idl/tool_calling.proto). Every knob that used to be re-published here
    // lives on `options` alone now (temperature/max_tokens have no home at
    // all — see the comment on build_options_snapshot above).
    const runanywhere::v1::ToolCallingOptions& req_options = request.options();

    auto session = std::make_shared<ToolCallingSession>();
    session->callback = callback;
    session->user_data = user_data;

    session->user_prompt = request.prompt();
    session->generation.top_p = req_options.top_p();
    session->generation.system_prompt = req_options.system_prompt();
    session->generation.disable_thinking = req_options.disable_thinking();
    // Prior conversation turns. ToolCallingSessionCreateRequest.history is now
    // `repeated ToolCallingHistoryTurn` (role + content) instead of
    // `repeated string` (tools-typed-history) — flatten USER/ASSISTANT turns
    // into the role-less alternating string list GenerationState still
    // carries; SYSTEM turns are dropped since options.system_prompt is the
    // system-prompt channel. The session path shares run_generate_once (via
    // generation_for_tool_step), which flattens generation.history into
    // options.history for EVERY generate — so setting it here gives
    // Web/Flutter (session ABI) the same multi-turn context the run-loop ABI
    // already threads. request.history already EXCLUDES the current turn;
    // drop a dangling trailing turn on an odd count so the positional role
    // assignment stays aligned (mirrors tool_calling_run_loop.cpp).
    session->generation.history.clear();
    session->generation.history.reserve(static_cast<size_t>(request.history_size()));
    for (const auto& turn : request.history()) {
        if (turn.role() == runanywhere::v1::TOOL_CALLING_ROLE_USER ||
            turn.role() == runanywhere::v1::TOOL_CALLING_ROLE_ASSISTANT) {
            session->generation.history.push_back(turn.content());
        }
    }
    if (session->generation.history.size() % 2 != 0) {
        session->generation.history.pop_back();
    }

    // Derive the wire format from the loaded model when the caller left it
    // UNSPECIFIED (same contract as the run-loop path) so LFM2 and other
    // non-JSON dialects get an aligned prompt + grammar + parser.
    session->format = rac::llm::tool_calling::resolve_tool_call_format_for_model(
        req_options.format(), rac::llm::lifecycle_llm_model_id());
    // Probe grammar capability once (cheap acquire/release): grammar backends build +
    // parse the tool prompt in the bare-Pythonic format the QHexRT grammar enforces.
    // Non-grammar engines keep the declared format — a strict no-op for them (RUN-80).
    session->grammar_backend = rac::llm::lifecycle_llm_supports_grammar();
    session->max_tool_calls =
        req_options.max_tool_calls() == 0 ? kDefaultMaxToolCalls : req_options.max_tool_calls();
    session->auto_execute = req_options.has_auto_execute() ? req_options.auto_execute() : true;
    session->replace_system_prompt = req_options.replace_system_prompt();
    session->require_json_arguments = req_options.require_json_arguments();
    session->keep_tools_available = req_options.keep_tools_available();
    // Honor ToolCallingOptions.validate_calls (idl/tool_calling.proto, moved
    // here from ToolCallingSessionCreateRequest). The field is `optional
    // bool` so we can preserve the documented default (validate=true) when
    // the caller did not set it, while still letting hosts that delegate
    // validation/authorization to their executor opt out by explicitly
    // setting validate_calls=false.
    session->validate_calls = req_options.has_validate_calls() ? req_options.validate_calls() : true;
    session->parallel_tool_calls = req_options.parallel_tool_calls();
    // Pick up the OpenAI-style request-level tool_choice and forced_tool_name
    // knobs (now on ToolCallingOptions fields 13/14).
    if (req_options.tool_choice() != runanywhere::v1::TOOL_CHOICE_MODE_UNSPECIFIED) {
        session->has_tool_choice = true;
        session->tool_choice = req_options.tool_choice();
    }
    if (req_options.has_forced_tool_name()) {
        session->forced_tool_name = req_options.forced_tool_name();
    }

    for (const auto& tool : req_options.tools()) {
        *session->tool_options.add_tools() = tool;
    }

    std::string tool_choice_error;
    if (!apply_explicit_tool_choice(session.get(), &tool_choice_error)) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // TC-1: pre-build grammar dialects (same contract as the run-loop path).
    if (session->format == runanywhere::v1::TOOL_CALL_FORMAT_NAME_JSON ||
        session->grammar_backend) {
        auto grammar = rac::llm::tool_calling::build_tool_call_grammar(
            session->tool_options, session->has_tool_choice, session->tool_choice,
            session->forced_tool_name, session->parallel_tool_calls);
        session->generation.grammar_gbnf =
            session->grammar_backend ? std::string() : std::move(grammar.gbnf);
        session->generation.grammar_qhexrt = std::move(grammar.qhexrt);
    }

    auto& reg = registry();
    uint64_t handle = reg.next_handle.fetch_add(1, std::memory_order_relaxed);
    session->handle = handle;
    {
        std::lock_guard<std::mutex> lg(reg.mu);
        reg.sessions[handle] = session;
    }
    // Publish the handle before generation can suspend through Asyncify/JSPI
    // or block a worker isolate. Every SDK can therefore cancel the initial
    // generation while this function is still in flight.
    on_handle_published(handle, on_handle_user_data);

    // Hold session->mu while run_generate_loop
    // queues events into session.pending_dispatches, then release the lock
    // BEFORE drain_and_dispatch fires the host callback so a re-entrant
    // step_with_result_proto / cancel / destroy from inside the callback
    // does not deadlock on session->mu.
    {
        std::lock_guard<std::mutex> session_lock(session->mu);

        session->current_prompt = build_initial_prompt(*session);
        if (session->current_prompt.empty()) {
            session->current_prompt = session->user_prompt;
        }

        session->state = SessionState::kGenerating;
        run_generate_loop(*session);
    }
    drain_and_dispatch(session);

    return RAC_SUCCESS;
#endif
}

extern "C" rac_result_t
rac_tool_calling_session_step_with_result_proto(const uint8_t* request_proto_bytes,
                                                size_t request_proto_size) {
#if !defined(RAC_HAVE_PROTOBUF)
    (void)request_proto_bytes;
    (void)request_proto_size;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    if (request_proto_size > 0 && !request_proto_bytes) {
        return RAC_ERROR_NULL_POINTER;
    }

    runanywhere::v1::ToolCallingSessionStepWithResultRequest request;
    if (request_proto_size > 0 &&
        !request.ParseFromArray(request_proto_bytes, static_cast<int>(request_proto_size))) {
        return RAC_ERROR_DECODING_ERROR;
    }

    auto session = lookup_session(request.session_handle());
    if (!session) {
        return RAC_ERROR_INVALID_HANDLE;
    }

    // Hold session->mu only while we mutate
    // session state and let run_generate_loop queue events. Drop the lock
    // BEFORE dispatching queued events so a host callback that re-enters
    // step_with_result_proto / cancel / destroy on the same handle does not
    // deadlock on session->mu.
    {
        std::lock_guard<std::mutex> session_lock(session->mu);
        // A cancelled session is terminal. Once
        // rac_tool_calling_session_cancel_proto has latched cancel_requested, any
        // follow-up step_with_result_proto must be rejected so the host cannot
        // silently feed the cancelled session more iterations (which would then
        // auto-cancel at the first generate boundary because the per-session
        // atomic survives every state transition). The host must destroy and
        // recreate the session to continue.
        if (session->cancel_requested.load(std::memory_order_acquire) ||
            session->state == SessionState::kCancelled) {
            RAC_LOG_WARNING(kTag, "step_with_result called on cancelled session");
            return RAC_ERROR_INVALID_STATE;
        }
        if (session->state != SessionState::kWaitingForTool) {
            RAC_LOG_WARNING(kTag, "step_with_result called in state %d (expected kWaitingForTool)",
                            static_cast<int>(session->state));
            return RAC_ERROR_INVALID_STATE;
        }
        if (!request.tool_call_id().empty() &&
            request.tool_call_id() != session->pending_tool_call_id) {
            RAC_LOG_WARNING(kTag, "step_with_result tool_call_id does not match pending call");
            return RAC_ERROR_VALIDATION_FAILED;
        }

        runanywhere::v1::ToolResult tr;
        tr.set_tool_call_id(request.tool_call_id().empty() ? session->pending_tool_call_id
                                                           : request.tool_call_id());
        tr.set_name(session->pending_tool_name);
        const bool has_error = request.has_error() && !request.error().empty();
        if (has_error) {
            tr.set_error(request.error());
            tr.set_is_error(true);
        } else {
            tr.set_result_json(request.result_json().empty() ? std::string("{}")
                                                             : request.result_json());
            tr.set_is_error(false);
        }
        tr.set_started_at_ms(now_ms());
        tr.set_completed_at_ms(now_ms());
        session->all_tool_results.push_back(tr);

        if (!session->pending_tool_calls.empty()) {
            // Same-turn parallel batch: issue the next queued call. The
            // follow-up prompt waits until every call in the batch has a result.
            // A rejected queued call makes the session terminal here, outside
            // run_generate_loop, so this path needs the same terminal publish.
            SessionTelemetryTerminalScope telemetry_scope{*session};
            dispatch_queued_tool_call(*session);
        } else {
            const bool more_tools_allowed = can_call_more_tools(*session);
            session->current_prompt = build_followup_prompt(*session, more_tools_allowed);
            if (session->current_prompt.empty()) {
                session->current_prompt = session->user_prompt;
            }

            session->pending_tool_call_id.clear();
            session->pending_tool_name.clear();
            session->state = SessionState::kGenerating;
            run_generate_loop(*session);
        }
    }
    drain_and_dispatch(session);

    return RAC_SUCCESS;
#endif
}

extern "C" rac_result_t rac_tool_calling_session_destroy_proto(uint64_t session_handle) {
#if !defined(RAC_HAVE_PROTOBUF)
    (void)session_handle;
    return RAC_SUCCESS;  // idempotent — protobuf-less builds never create a session
#else
    if (session_handle == 0) {
        return RAC_SUCCESS;
    }
    // Quiesce before returning. Two races to
    // close:
    //   (a) a concurrent rac_tool_calling_session_step_with_result_proto /
    //       create_proto is still inside run_generate_loop holding
    //       session->mu — the inner session_lock acquire/release below
    //       serializes against that path; AND
    //   (b) drain_and_dispatch is between releasing session->mu and firing
    //       cb(payload, size, ud). A per-session in-flight counter closes that
    //       gap without coupling teardown to unrelated sessions.
    std::shared_ptr<ToolCallingSession> session;
    auto& reg = registry();
    {
        std::lock_guard<std::mutex> lg(reg.mu);
        auto it = reg.sessions.find(session_handle);
        if (it == reg.sessions.end()) {
            return RAC_SUCCESS;  // idempotent
        }
        session = it->second;
        reg.sessions.erase(it);
    }
    if (!session) {
        return RAC_SUCCESS;
    }
    // Latch cancel so any in-flight generate exits at the next cancel
    // boundary instead of dragging out the destroy by max_tool_calls.
    {
        std::lock_guard<std::recursive_mutex> admission_guard(session->side_effect_admission_mu);
        session->destroy_requested.store(true, std::memory_order_release);
        session->cancel_requested.store(true, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> guard(session->active_ref_mu);
        if (session->active_ref) {
            rac::llm::request_lifecycle_llm_cancel(session->active_ref);
            if (session->generation_started && session->active_ref->ops &&
                session->active_ref->ops->cancel) {
                (void)session->active_ref->ops->cancel(session->active_ref->impl);
            }
        }
    }
    // Block until the in-flight create/step releases session->mu, then null
    // out the host callback/user_data so any NEW drain_and_dispatch cycle
    // that races us (e.g. a dispatch the in-flight generate had not yet
    // queued when we acquired the lock) snapshots cb=nullptr and exits
    // without invoking the host. The shared_ptr we hold keeps
    // pending_dispatches bytes alive long enough for that snapshot.
    {
        std::lock_guard<std::mutex> session_lock(session->mu);
        publish_session_telemetry_once(*session);
        session->callback = nullptr;
        session->user_data = nullptr;
    }
    // Wait only for this session's callbacks. When destroy is called through
    // nested callbacks, every frame for this session on the current thread is
    // allowed to unwind naturally; waiting for any of them would deadlock.
    // Other threads' callbacks must still drain.
    const int own_callback_depth = current_thread_dispatch_depth(session.get());
    while (session->callbacks_in_flight.load(std::memory_order_acquire) > own_callback_depth) {
        std::this_thread::yield();
    }
    // session shared_ptr goes out of scope here; if no other thread holds it,
    // the ToolCallingSession is freed and any leftover pending_dispatches
    // bytes are released along with it. The host can now safely free user_data.
    return RAC_SUCCESS;
#endif  // RAC_HAVE_PROTOBUF
}

extern "C" rac_result_t rac_tool_calling_session_cancel_proto(uint64_t session_handle) {
#if !defined(RAC_HAVE_PROTOBUF)
    (void)session_handle;
    return RAC_SUCCESS;  // idempotent — protobuf-less builds never start a session
#else
    if (session_handle == 0) {
        // Idempotent — zero handle means the SDK adapter raced cancel
        // against create/destroy. Treat as a successful no-op so adapters
        // can fan structured-concurrency cancels in without coordinating
        // with session lifetime (matches run_loop_cancel_proto semantics).
        return RAC_SUCCESS;
    }
    auto session = lookup_session(session_handle);
    if (!session) {
        // Idempotent — handle already retired or never published. The SDK
        // adapters fan structured-concurrency cancels into this entry point
        // without coordinating with session destroy, so a stale handle is
        // the normal race-loser path. Return success (matches
        // run_loop_cancel_proto semantics).
        return RAC_SUCCESS;
    }
    // Latch the cancel request first so a generate that
    // hasn't yet published active_ref will pick it up when it starts, then
    // forward to the in-flight ref if one is currently published. We hold
    // active_ref_mu (NOT session.mu, which the generate caller holds).
    //
    // Setting cancel_requested makes the session terminal —
    // subsequent rac_tool_calling_session_step_with_result_proto calls will
    // be rejected with RAC_ERROR_INVALID_STATE (see the guard at the top of
    // that function). Hosts must destroy the session and create a new one
    // to continue tool-calling after a cancel. We cannot also write
    // session->state here because the generate caller holds session.mu;
    // run_generate_loop maps the cancelled-generate exit to
    // SessionState::kCancelled when it observes cancel_requested.
    {
        std::lock_guard<std::recursive_mutex> admission_guard(session->side_effect_admission_mu);
        session->cancel_requested.store(true, std::memory_order_release);
    }
    std::lock_guard<std::mutex> guard(session->active_ref_mu);
    if (session->active_ref) {
        rac::llm::request_lifecycle_llm_cancel(session->active_ref);
        if (session->generation_started && session->active_ref->ops &&
            session->active_ref->ops->cancel) {
            (void)session->active_ref->ops->cancel(session->active_ref->impl);
        }
    }
    return RAC_SUCCESS;
#endif
}

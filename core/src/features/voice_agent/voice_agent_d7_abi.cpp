/**
 * @file voice_agent_d7_abi.cpp
 * @brief Full-session voice-agent C ABI — proto-byte streaming
 *        path used by SDK frontends to drive a complete voice turn with
 *        session/turn/request correlation.
 *
 * Hosts the SDK-facing surface:
 *   - `rac_voice_agent_process_turn_proto`,
 *   - `rac_voice_agent_cancel_turn_proto`,
 *   - `rac_voice_agent_transcribe_proto`,
 *   - `rac_voice_agent_synthesize_speech_proto`,
 *   - `rac_voice_agent_component_create_proto`,
 *   - `rac_voice_agent_component_destroy_proto`,
 *   - and the d7_emit_* helpers used to fan a `VoiceEvent` out to (a) the
 *     per-call turn-event callback, (b) the per-handle proto callback
 *     registered via `rac_voice_agent_set_proto_callback`, and (c) the
 *     global SDKEvent publisher.
 */

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "features/llm/rac_llm_lifecycle_bridge.h"
#include "features/rac_nonllm_lifecycle_bridge.h"
#include "rac/core/rac_audio_utils.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_platform_adapter.h"
#include "rac/core/rac_structured_error.h"
#include "rac/features/llm/rac_llm_component.h"
#include "rac/features/llm/rac_llm_service.h"
#include "rac/features/llm/rac_llm_types.h"
#include "features/stt/stt_transcript_text.h"
#include "rac/features/stt/rac_stt_component.h"
#include "rac/features/stt/rac_stt_service.h"
#include "rac/features/stt/rac_stt_types.h"
#include "rac/features/tts/rac_tts_component.h"
#include "rac/features/tts/rac_tts_service.h"
#include "rac/features/tts/rac_tts_types.h"
#include "rac/features/vad/rac_vad_component.h"
#include "rac/features/vad/rac_vad_types.h"
#include "rac/features/voice_agent/rac_voice_agent.h"
#include "rac/features/voice_agent/rac_voice_event_abi.h"
#include "rac/foundation/rac_proto_buffer.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "errors.pb.h"
#include "stt_options.pb.h"
#include "tts_options.pb.h"
#include "voice_agent_service.pb.h"
#include "voice_events.pb.h"
#endif

#include "rac_voice_event_abi_internal.h"
#include "voice_agent_internal.h"
#include "voice_agent_internal_helpers.h"

#if defined(RAC_HAVE_PROTOBUF)

namespace {

void d7_emit_voice_event(rac_voice_agent_handle_t handle, runanywhere::v1::VoiceEvent* event,
                         const std::string& session_id, const std::string& turn_id,
                         const std::string& request_id, rac_voice_agent_turn_event_callback_fn cb,
                         void* user_data) {
    if (!event)
        return;
    // VoiceEvent.timestamp_us was renamed to timestamp_ms.
    if (event->timestamp_ms() == 0) {
        event->set_timestamp_ms(rac_get_current_time_ms());
    }
    if (!session_id.empty() && event->session_id().empty())
        event->set_session_id(session_id);
    if (!turn_id.empty() && event->turn_id().empty())
        event->set_turn_id(turn_id);
    if (!request_id.empty() && event->request_id().empty())
        event->set_request_id(request_id);

    if (cb) {
        const size_t size = event->ByteSizeLong();
        std::vector<uint8_t> bytes(size);
        if (size == 0 || event->SerializeToArray(bytes.data(), static_cast<int>(bytes.size()))) {
            cb(bytes.empty() ? nullptr : bytes.data(), bytes.size(), user_data);
        }
    }
    rac::voice_agent::dispatch_proto_voice_event(handle, *event);
    rac::voice_agent::detail::publish_voice_pipeline_sdk_event(
        *event, event->severity() == runanywhere::v1::ERROR_SEVERITY_ERROR
                    ? runanywhere::v1::ERROR_SEVERITY_ERROR
                    : runanywhere::v1::ERROR_SEVERITY_INFO);
}

// Map a proto PipelineState to the C audio-pipeline-state enum used by
// rac_audio_pipeline_is_valid_transition. Returns RAC_AUDIO_PIPELINE_ERROR
// (the "any-target-is-valid" sink) for proto states that don't have a
// direct counterpart in the C enum, so we never spuriously reject a
// transition the C validator wasn't designed to cover.
rac_audio_pipeline_state_t d7_proto_state_to_audio_state(runanywhere::v1::PipelineState state) {
    switch (state) {
        case runanywhere::v1::PIPELINE_STATE_IDLE:
            return RAC_AUDIO_PIPELINE_IDLE;
        case runanywhere::v1::PIPELINE_STATE_LISTENING:
            return RAC_AUDIO_PIPELINE_LISTENING;
        case runanywhere::v1::PIPELINE_STATE_PROCESSING_SPEECH:
            return RAC_AUDIO_PIPELINE_PROCESSING_SPEECH;
        case runanywhere::v1::PIPELINE_STATE_GENERATING_RESPONSE:
            return RAC_AUDIO_PIPELINE_GENERATING_RESPONSE;
        case runanywhere::v1::PIPELINE_STATE_PLAYING_TTS:
            return RAC_AUDIO_PIPELINE_PLAYING_TTS;
        case runanywhere::v1::PIPELINE_STATE_COOLDOWN:
            return RAC_AUDIO_PIPELINE_COOLDOWN;
        case runanywhere::v1::PIPELINE_STATE_WAITING_WAKEWORD:
            return RAC_AUDIO_PIPELINE_WAITING_WAKEWORD;
        case runanywhere::v1::PIPELINE_STATE_ERROR:
            return RAC_AUDIO_PIPELINE_ERROR;
        default:
            return RAC_AUDIO_PIPELINE_ERROR;
    }
}

void d7_emit_state(rac_voice_agent_handle_t handle, runanywhere::v1::PipelineState previous,
                   runanywhere::v1::PipelineState current, const std::string& session_id,
                   const std::string& turn_id, const std::string& request_id,
                   rac_voice_agent_turn_event_callback_fn cb, void* user_data) {
    // Gate against the documented state machine
    // (rac_audio_pipeline_is_valid_transition). Invalid transitions still
    // emit so downstream subscribers see the desync, but we log a warning
    // so frontend authors notice when the pipeline takes an unsanctioned
    // shortcut (e.g. PLAYING_TTS -> IDLE skipping COOLDOWN).
    const rac_audio_pipeline_state_t from = d7_proto_state_to_audio_state(previous);
    const rac_audio_pipeline_state_t to = d7_proto_state_to_audio_state(current);
    if (rac_audio_pipeline_is_valid_transition(from, to) != RAC_TRUE) {
        RAC_LOG_WARNING("VoiceAgent",
                        "Invalid pipeline transition %s -> %s; emitting anyway for observability",
                        rac_audio_pipeline_state_name(from), rac_audio_pipeline_state_name(to));
    }

    runanywhere::v1::VoiceEvent event;
    event.set_category(runanywhere::v1::EVENT_CATEGORY_VOICE_AGENT);
    event.set_severity(runanywhere::v1::ERROR_SEVERITY_INFO);
    event.set_component(runanywhere::v1::VOICE_PIPELINE_COMPONENT_AGENT);
    auto* s = event.mutable_state();
    s->set_previous(previous);
    s->set_current(current);
    d7_emit_voice_event(handle, &event, session_id, turn_id, request_id, cb, user_data);
}

void d7_emit_vad(rac_voice_agent_handle_t handle, runanywhere::v1::VADStreamEventKind kind,
                 bool is_speech, const std::string& session_id, const std::string& turn_id,
                 const std::string& request_id, rac_voice_agent_turn_event_callback_fn cb,
                 void* user_data) {
    runanywhere::v1::VoiceEvent event;
    event.set_category(runanywhere::v1::EVENT_CATEGORY_VAD);
    event.set_severity(runanywhere::v1::ERROR_SEVERITY_INFO);
    event.set_component(runanywhere::v1::VOICE_PIPELINE_COMPONENT_VAD);
    auto* v = event.mutable_vad();
    v->set_type(kind);
    v->set_is_speech(is_speech);
    d7_emit_voice_event(handle, &event, session_id, turn_id, request_id, cb, user_data);
}

void d7_emit_user_said(rac_voice_agent_handle_t handle, const char* text, const std::string& lang,
                       const std::string& session_id, const std::string& turn_id,
                       const std::string& request_id, rac_voice_agent_turn_event_callback_fn cb,
                       void* user_data) {
    runanywhere::v1::VoiceEvent event;
    event.set_category(runanywhere::v1::EVENT_CATEGORY_STT);
    event.set_severity(runanywhere::v1::ERROR_SEVERITY_INFO);
    event.set_component(runanywhere::v1::VOICE_PIPELINE_COMPONENT_STT);
    auto* u = event.mutable_user_said();
    if (text)
        u->set_text(text);
    u->set_is_final(true);
    if (!lang.empty())
        u->set_language(lang);
    d7_emit_voice_event(handle, &event, session_id, turn_id, request_id, cb, user_data);
}

void d7_emit_assistant_token(rac_voice_agent_handle_t handle, const char* text, bool is_final,
                             runanywhere::v1::TokenKind kind, const std::string& session_id,
                             const std::string& turn_id, const std::string& request_id,
                             rac_voice_agent_turn_event_callback_fn cb, void* user_data) {
    runanywhere::v1::VoiceEvent event;
    event.set_category(runanywhere::v1::EVENT_CATEGORY_LLM);
    event.set_severity(runanywhere::v1::ERROR_SEVERITY_INFO);
    event.set_component(runanywhere::v1::VOICE_PIPELINE_COMPONENT_LLM);
    auto* t = event.mutable_assistant_token();
    if (text)
        t->set_text(text);
    t->set_is_final(is_final);
    t->set_kind(kind);
    d7_emit_voice_event(handle, &event, session_id, turn_id, request_id, cb, user_data);
}

void d7_emit_audio(rac_voice_agent_handle_t handle, const void* data, size_t size,
                   int32_t sample_rate, bool is_final, const std::string& session_id,
                   const std::string& turn_id, const std::string& request_id,
                   rac_voice_agent_turn_event_callback_fn cb, void* user_data) {
    runanywhere::v1::VoiceEvent event;
    event.set_category(runanywhere::v1::EVENT_CATEGORY_TTS);
    event.set_severity(runanywhere::v1::ERROR_SEVERITY_INFO);
    event.set_component(runanywhere::v1::VOICE_PIPELINE_COMPONENT_TTS);
    auto* a = event.mutable_audio();
    if (data && size > 0)
        a->set_pcm(data, size);
    a->set_sample_rate_hz(sample_rate > 0 ? sample_rate : RAC_TTS_DEFAULT_SAMPLE_RATE);
    a->set_channels(1);
    a->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE);
    a->set_is_final(is_final);
    d7_emit_voice_event(handle, &event, session_id, turn_id, request_id, cb, user_data);
}

// `recoverable` says whether the SESSION survived this — see the contract on
// `emit_component_failure`. It defaults to false because the pre-flight
// rejections (agent shutting down, agent not configured, a modality not loaded)
// really are terminal: nothing the user does at the panel will make the next
// utterance work. A failure of one pipeline STAGE is the opposite and must say
// so, or a single unlucky turn strands the user behind a red pill with the
// microphone released.
void d7_emit_error(rac_voice_agent_handle_t handle, rac_result_t code, const char* component_name,
                   const char* message, const std::string& session_id, const std::string& turn_id,
                   const std::string& request_id, rac_voice_agent_turn_event_callback_fn cb,
                   void* user_data, bool recoverable = false) {
    runanywhere::v1::VoiceEvent event;
    event.set_category(runanywhere::v1::EVENT_CATEGORY_ERROR);
    event.set_severity(runanywhere::v1::ERROR_SEVERITY_ERROR);
    event.set_component(runanywhere::v1::VOICE_PIPELINE_COMPONENT_AGENT);
    // VoiceEvent.error was deleted; the one error payload in this domain is
    // now the session_error oneof arm (VoiceSessionError).
    auto* e = event.mutable_session_error();
    const int32_t signed_code = static_cast<int32_t>(code);
    const int32_t abs_code = signed_code < 0 ? -signed_code : signed_code;
    e->set_code(static_cast<runanywhere::v1::ErrorCode>(abs_code));
    e->set_message(message ? message : rac_error_message(code));
    e->set_failed_component(component_name ? component_name : "voice_agent");
    e->set_c_abi_code(signed_code);
    e->set_recoverable(recoverable);
    d7_emit_voice_event(handle, &event, session_id, turn_id, request_id, cb, user_data);
}

std::string d7_pick_turn_id(const std::string& request_id) {
    return request_id.empty() ? rac::voice_agent::detail::event_id("turn") : request_id;
}

constexpr size_t kMaxRememberedTurnCancellations = 64;

/// Registers one request id for the lifetime of a turn and exposes the
/// lock-independent cancellation latch to each blocking pipeline boundary.
/// The voice-agent operation mutex still serializes the actual pipeline; this
/// scope deliberately uses the separate cancellation mutex so `onCancel` can
/// interrupt an active LLM/TTS call instead of waiting for the turn to finish.
class D7TurnCancellationScope {
   public:
    D7TurnCancellationScope(rac_voice_agent_handle_t handle, std::string request_id)
        : handle_(handle), request_id_(std::move(request_id)) {}

    ~D7TurnCancellationScope() {
        auto& state = handle_->turn_cancellation;
        std::unique_lock<std::mutex> lock(state.mutex);
        state.interrupt_finished.wait(lock,
                                      [&] { return state.interrupt_request_id != request_id_; });
        if (state.active_request_id == request_id_) {
            state.active_request_id.clear();
            state.active_stage = rac_voice_agent_turn_stage::none;
            state.backend_started = false;
        }
        state.cancelled_request_ids.erase(request_id_);
        state.cancellation_order.erase(std::remove(state.cancellation_order.begin(),
                                                   state.cancellation_order.end(), request_id_),
                                       state.cancellation_order.end());
    }

    void activate() {
        auto& state = handle_->turn_cancellation;
        std::lock_guard<std::mutex> lock(state.mutex);
        state.active_request_id = request_id_;
        state.active_stage = rac_voice_agent_turn_stage::none;
        state.backend_started = false;
    }

    bool begin_stage(rac_voice_agent_turn_stage stage) {
        auto& state = handle_->turn_cancellation;
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.active_request_id != request_id_ ||
            state.cancelled_request_ids.contains(request_id_)) {
            return false;
        }
        state.active_stage = stage;
        state.backend_started = false;
        return true;
    }

    bool begin_backend() {
        auto& state = handle_->turn_cancellation;
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.active_request_id != request_id_ ||
            state.cancelled_request_ids.contains(request_id_)) {
            return false;
        }
        state.backend_started = true;
        return true;
    }

    void end_stage() {
        auto& state = handle_->turn_cancellation;
        std::unique_lock<std::mutex> lock(state.mutex);
        if (state.active_request_id == request_id_) {
            // Close backend admission before waiting for a dispatch that
            // already claimed this request. A cancellation arriving after the
            // callback returned must not target the next backend operation.
            state.backend_started = false;
            state.active_stage = rac_voice_agent_turn_stage::none;
        }
        state.interrupt_finished.wait(lock,
                                      [&] { return state.interrupt_request_id != request_id_; });
    }

    bool cancelled() const {
        auto& state = handle_->turn_cancellation;
        std::lock_guard<std::mutex> lock(state.mutex);
        return state.cancelled_request_ids.contains(request_id_);
    }

   private:
    rac_voice_agent_handle_t handle_;
    std::string request_id_;
};

void d7_request_cancellation(rac_voice_agent_handle_t handle, const std::string& request_id) {
    auto& state = handle->turn_cancellation;
    rac_voice_agent_turn_stage stage = rac_voice_agent_turn_stage::none;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        const bool first_request = state.cancelled_request_ids.insert(request_id).second;
        if (first_request) {
            state.cancellation_order.push_back(request_id);
        }
        while (state.cancellation_order.size() > kMaxRememberedTurnCancellations) {
            const std::string stale = std::move(state.cancellation_order.front());
            state.cancellation_order.pop_front();
            if (stale != state.active_request_id) {
                state.cancelled_request_ids.erase(stale);
            }
        }

        if (!first_request || state.active_request_id != request_id || !state.backend_started ||
            (state.active_stage != rac_voice_agent_turn_stage::llm &&
             state.active_stage != rac_voice_agent_turn_stage::tts)) {
            return;
        }
        stage = state.active_stage;
        state.interrupt_request_id = request_id;
    }

    // A backend cancel may need a mutex held by the active inference call
    // (MLX is one example), so never invoke it under the voice cancellation
    // mutex. end_stage() waits for this dispatch before the turn can advance,
    // preserving request/stage identity without a lock inversion.
    if (stage == rac_voice_agent_turn_stage::llm) {
        rac::llm::LifecycleLlmRef llm_ref{};
        if (rac::llm::acquire_lifecycle_llm(&llm_ref) == RAC_SUCCESS) {
            rac::llm::request_lifecycle_llm_cancel(&llm_ref);
            if (llm_ref.ops && llm_ref.ops->cancel) {
                (void)llm_ref.ops->cancel(llm_ref.impl);
            }
            rac::llm::release_lifecycle_llm(&llm_ref);
        } else if (handle->llm_handle) {
            (void)rac_llm_component_cancel(handle->llm_handle);
        }
    } else if (stage == rac_voice_agent_turn_stage::tts) {
        rac::lifecycle::LifecycleTtsRef tts_ref{};
        if (rac::lifecycle::acquire_lifecycle_tts(&tts_ref) == RAC_SUCCESS) {
            if (tts_ref.ops && tts_ref.ops->stop) {
                (void)tts_ref.ops->stop(tts_ref.impl);
            }
            rac::lifecycle::release_lifecycle_tts(&tts_ref);
        } else if (handle->tts_handle) {
            (void)rac_tts_component_stop(handle->tts_handle);
        }
    }

    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.interrupt_request_id == request_id) {
            state.interrupt_request_id.clear();
        }
    }
    state.interrupt_finished.notify_all();
}

void d7_emit_cancelled(rac_voice_agent_handle_t handle,
                       runanywhere::v1::PipelineState previous_state, const std::string& session_id,
                       const std::string& turn_id, const std::string& request_id,
                       rac_voice_agent_turn_event_callback_fn event_callback, void* user_data) {
    runanywhere::v1::VoiceEvent event;
    event.set_category(runanywhere::v1::EVENT_CATEGORY_VOICE_AGENT);
    event.set_severity(runanywhere::v1::ERROR_SEVERITY_INFO);
    event.set_component(runanywhere::v1::VOICE_PIPELINE_COMPONENT_AGENT);
    auto* interrupted = event.mutable_interrupted();
    interrupted->set_reason(runanywhere::v1::INTERRUPT_REASON_APP_STOP);
    interrupted->set_detail("voice turn cancelled by the caller");
    d7_emit_voice_event(handle, &event, session_id, turn_id, request_id, event_callback, user_data);

    d7_emit_state(handle, previous_state, runanywhere::v1::PIPELINE_STATE_STOPPED, session_id,
                  turn_id, request_id, event_callback, user_data);
    d7_emit_state(handle, runanywhere::v1::PIPELINE_STATE_STOPPED,
                  runanywhere::v1::PIPELINE_STATE_IDLE, session_id, turn_id, request_id,
                  event_callback, user_data);
    rac::voice_agent::detail::emit_turn_lifecycle(
        handle, runanywhere::v1::TURN_LIFECYCLE_EVENT_KIND_CANCELLED);
}

}  // namespace

namespace rac::voice_agent::detail {

/**
 * @brief Processes a single voice utterance end-to-end (VAD -> STT -> LLM -> TTS).
 *
 * Runs voice activity validation, speech transcription, conversational response generation
 * with history preservation, and speech synthesis under handle mutex synchronization.
 *
 * @param handle Voice agent handle instance.
 * @param audio Raw audio buffer for the closed utterance.
 * @param session_id Tracking session ID.
 * @param turn_id Unique turn identifier.
 * @param request_id Request correlation identifier.
 * @param language_code Optional spoken language code override.
 * @param event_callback Optional per-turn event listener callback.
 * @param user_data User context forwarded to callback.
 * @param out_result Output VoiceAgentResult containing synthesized response and transcript.
 * @return RAC_SUCCESS on successful processing, or an error code on failure/cancellation.
 */
rac_result_t d7_process_utterance(rac_voice_agent_handle_t handle, const std::string& audio,
                                  const std::string& session_id, const std::string& turn_id,
                                  const std::string& request_id, const std::string& language_code,
                                  rac_voice_agent_turn_event_callback_fn event_callback,
                                  void* user_data, runanywhere::v1::VoiceAgentResult* out_result) {
    if (audio.empty()) {
        d7_emit_error(handle, RAC_ERROR_INVALID_ARGUMENT, "voice_agent",
                      "voice turn buffer is empty", session_id, turn_id, request_id, event_callback,
                      user_data);
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // The request id is the cancellation key. Older callers may omit it, in
    // which case the already-unique generated turn id is the safe fallback.
    const std::string cancellation_id = request_id.empty() ? turn_id : request_id;
    D7TurnCancellationScope cancellation(handle, cancellation_id);
    if (cancellation.cancelled()) {
        d7_emit_cancelled(handle, runanywhere::v1::PIPELINE_STATE_IDLE, session_id, turn_id,
                          request_id, event_callback, user_data);
        return RAC_ERROR_CANCELLED;
    }

    runanywhere::v1::VoiceAgentComponentStates component_states;
    fill_component_states(handle, &component_states);
    const struct {
        runanywhere::v1::ComponentLifecycleState state;
        const char* name;
        const char* message;
    } required[] = {
        {.state = component_states.stt_state(),
         .name = "stt",
         .message = "STT component is not loaded"},
        {.state = component_states.llm_state(),
         .name = "llm",
         .message = "LLM component is not loaded"},
        {.state = component_states.tts_state(),
         .name = "tts",
         .message = "TTS component is not loaded"},
        {.state = component_states.vad_state(),
         .name = "vad",
         .message = "VAD component is not initialized"},
    };
    for (const auto& entry : required) {
        if (entry.state != runanywhere::v1::COMPONENT_LIFECYCLE_STATE_READY) {
            d7_emit_error(handle, RAC_ERROR_NOT_INITIALIZED, entry.name, entry.message, session_id,
                          turn_id, request_id, event_callback, user_data);
            emit_component_failure(handle, entry.name, RAC_ERROR_NOT_INITIALIZED, entry.message);
            return RAC_ERROR_NOT_INITIALIZED;
        }
    }

    // Per-turn telemetry: publish a MetricsEvent on every exit (success or any
    // failure) so the turn lands under the "voice" modality. This path uses
    // early `return rc` at each stage, so an RAII guard is the clean way to
    // cover all exits. Declared BEFORE the lock so it destructs (and publishes)
    // AFTER the handle mutex is released. `armed` gates it to turns that
    // actually started (not the pre-flight config rejections above).
    struct TurnMetricsGuard {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        double stt_ms = 0.0;
        double llm_ms = 0.0;
        double tts_ms = 0.0;
        int64_t tokens = 0;
        std::string session_id;
        std::string model_id;
        std::string framework;
        int32_t transcript_chars = 0;
        int32_t response_chars = 0;
        int32_t turn_index = 0;
        bool armed = false;
        rac_result_t error_code = RAC_SUCCESS;
        std::string error_message;
        ~TurnMetricsGuard() {
            if (!armed)
                return;
            const double e2e_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                    .count();
            rac::voice_agent::detail::publish_voice_turn_metrics(
                stt_ms, llm_ms, tts_ms, e2e_ms, tokens,
                session_id.empty() ? nullptr : session_id.c_str(),
                model_id.empty() ? nullptr : model_id.c_str(),
                framework.empty() ? nullptr : framework.c_str(), transcript_chars, response_chars,
                turn_index, error_code == RAC_ERROR_CANCELLED ? RAC_TRUE : RAC_FALSE, error_code,
                error_message.empty() ? nullptr : error_message.c_str());
        }
    } turn_metrics;
    turn_metrics.session_id = session_id;
    turn_metrics.turn_index = handle->turn_counter.fetch_add(1, std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(handle->mutex);

    cancellation.activate();
    if (cancellation.cancelled()) {
        d7_emit_cancelled(handle, runanywhere::v1::PIPELINE_STATE_IDLE, session_id, turn_id,
                          request_id, event_callback, user_data);
        return RAC_ERROR_CANCELLED;
    }

    emit_component_states(handle);
    emit_turn_lifecycle(handle, runanywhere::v1::TURN_LIFECYCLE_EVENT_KIND_STARTED);
    turn_metrics.armed = true;
    d7_emit_state(handle, runanywhere::v1::PIPELINE_STATE_IDLE,
                  runanywhere::v1::PIPELINE_STATE_LISTENING, session_id, turn_id, request_id,
                  event_callback, user_data);

    // Ask the VAD whether this buffer contains a voice, and mean it.
    //
    // The detector was already being run here, and its answer was already
    // wrong twice over. First the question: `process()` streams windows into
    // Silero and then reports `Detected()`, which is the detector's state AFTER
    // the last window — and the last window of a closed utterance is always part
    // of the 800 ms of silence that closed it, so a single whole-buffer call
    // answers "is the user speaking right now", to which the answer at the end of
    // every utterance is no. Sweeping the buffer and taking the union of the
    // answers asks the question the turn actually cares about: was anybody
    // talking at any point in here. Second the use: the verdict only decided
    // whether to emit a VAD event. The turn ran regardless, so the pipeline's one
    // real speech classifier had no say in whether there was a turn, and the
    // decision was left to "did the recognizer return any string" — which for a
    // silent room is the string Whisper hallucinates from noise.
    enum class TurnVadVerdict {
        // No detector could answer (none loaded, or a buffer we cannot frame).
        unavailable,
        speech,
        no_speech,
        error,
    };
    rac_result_t vad_error = RAC_SUCCESS;
    auto run_turn_vad = [&]() -> TurnVadVerdict {
        const size_t bytes = audio.size();
        if (bytes < sizeof(int16_t) || (bytes % sizeof(int16_t)) != 0)
            return TurnVadVerdict::unavailable;
        const int16_t* pcm = reinterpret_cast<const int16_t*>(audio.data());
        const size_t count = bytes / sizeof(int16_t);
        std::vector<float> floats(count);
        constexpr float kInv = 1.0f / 32768.0f;
        for (size_t i = 0; i < count; ++i) {
            floats[i] = static_cast<float>(pcm[i]) * kInv;
        }
        // One Silero window at 16 kHz. The backend buffers whatever it is given
        // and consumes whole windows itself, so this only controls how often the
        // verdict is sampled, never whether the audio is analysed.
        constexpr size_t kVadSweepSamples = 512;

        rac::lifecycle::LifecycleVadRef vad_ref{};
        const rac_result_t acquire_rc = rac::lifecycle::acquire_lifecycle_vad(&vad_ref);
        if (acquire_rc == RAC_ERROR_INVALID_STATE) {
            vad_error = acquire_rc;
            return TurnVadVerdict::error;
        }
        bool have_lifecycle_vad = acquire_rc == RAC_SUCCESS;
        if (have_lifecycle_vad && vad_ref.ops && vad_ref.ops->process) {
            bool heard_speech = false;
            bool processed = false;
            bool unusable = false;
            {
                // Serialize with lifecycle process/configure: a temporary
                // threshold override changes shared backend state.
                std::lock_guard<std::mutex> threshold_lock(
                    rac::lifecycle::lifecycle_vad_mutex());
                if (rac::lifecycle::lifecycle_vad_is_unusable(&vad_ref)) {
                    unusable = true;
                } else {
                    // Start from a clean detector: the previous turn's trailing state is
                    // not evidence about this one.
                    if (vad_ref.ops->reset) {
                        (void)vad_ref.ops->reset(vad_ref.impl);
                    }
                    size_t successful_windows = 0;
                    size_t failed_windows = 0;
                    for (size_t offset = 0; offset < count && !heard_speech;
                         offset += kVadSweepSamples) {
                        const size_t window = std::min(kVadSweepSamples, count - offset);
                        rac_bool_t window_speech = RAC_FALSE;
                        if (vad_ref.ops->process(vad_ref.impl, floats.data() + offset, window,
                                                 &window_speech) == RAC_SUCCESS) {
                            ++successful_windows;
                            if (window_speech == RAC_TRUE) {
                                heard_speech = true;
                            }
                        } else {
                            ++failed_windows;
                        }
                    }
                    processed = successful_windows > 0 && failed_windows == 0;
                }
            }
            rac::lifecycle::release_lifecycle_vad(&vad_ref);
            have_lifecycle_vad = false;
            if (unusable) {
                vad_error = RAC_ERROR_INVALID_STATE;
                return TurnVadVerdict::error;
            }
            if (heard_speech) {
                return TurnVadVerdict::speech;
            }
            if (processed) {
                return TurnVadVerdict::no_speech;
            }
        }
        if (have_lifecycle_vad) {
            rac::lifecycle::release_lifecycle_vad(&vad_ref);
        }
        if (handle->vad_handle) {
            rac_bool_t is_speech = RAC_FALSE;
            (void)rac_vad_component_process(handle->vad_handle, floats.data(), count, &is_speech);
            // A positive from the component is worth reporting, but a negative
            // is NOT a veto: with no model loaded the component falls back to its
            // own energy threshold, which is the same measurement the segmenter
            // already made on the same samples. Letting it overrule the turn
            // would double-count one opinion and would silence a quiet talker
            // that the segmenter — which judges relative to this room — correctly
            // let through.
            return is_speech == RAC_TRUE ? TurnVadVerdict::speech : TurnVadVerdict::unavailable;
        }
        return TurnVadVerdict::unavailable;
    };
    if (!cancellation.begin_stage(rac_voice_agent_turn_stage::vad)) {
        turn_metrics.error_code = RAC_ERROR_CANCELLED;
        turn_metrics.error_message = "Voice turn cancelled";
        d7_emit_cancelled(handle, runanywhere::v1::PIPELINE_STATE_LISTENING, session_id, turn_id,
                          request_id, event_callback, user_data);
        return RAC_ERROR_CANCELLED;
    }
    const TurnVadVerdict vad_verdict = run_turn_vad();
    const bool turn_has_speech = vad_verdict == TurnVadVerdict::speech;
    RAC_LOG_INFO("VoiceAgent", "turn VAD verdict: %s (%zu bytes)",
                 vad_verdict == TurnVadVerdict::speech
                     ? "speech"
                     : (vad_verdict == TurnVadVerdict::no_speech
                            ? "no speech"
                            : (vad_verdict == TurnVadVerdict::error ? "error" : "unavailable")),
                 audio.size());
    cancellation.end_stage();
    if (cancellation.cancelled()) {
        turn_metrics.error_code = RAC_ERROR_CANCELLED;
        turn_metrics.error_message = "Voice turn cancelled";
        d7_emit_cancelled(handle, runanywhere::v1::PIPELINE_STATE_LISTENING, session_id, turn_id,
                          request_id, event_callback, user_data);
        return RAC_ERROR_CANCELLED;
    }
    if (vad_verdict == TurnVadVerdict::error) {
        constexpr const char* kMessage = "VAD model is unusable after a threshold restore failure";
        turn_metrics.error_code = vad_error;
        turn_metrics.error_message = kMessage;
        d7_emit_error(handle, vad_error, "vad", kMessage, session_id, turn_id, request_id,
                      event_callback, user_data, /*recoverable=*/false);
        emit_component_failure(handle, "vad", vad_error, kMessage, /*recoverable=*/false);
        return vad_error;
    }
    // A speech detector that has looked at the buffer and found no voice in it
    // ends the turn here — before STT, before the LLM, before anything is said
    // out loud. This is the gate that stops a noisy room becoming a sentence: the
    // energy segmenter can and does open on a fan or a chair, but Silero does not
    // mistake either for a person. Nothing is reported to the frontend beyond the
    // turn closing, because nothing went wrong.
    if (vad_verdict == TurnVadVerdict::no_speech) {
        turn_metrics.error_code = RAC_ERROR_INSUFFICIENT_AUDIO_DATA;
        turn_metrics.error_message = "no speech in the captured utterance";
        RAC_LOG_INFO("VoiceAgent",
                     "VAD found no speech in the captured utterance; no turn, still listening");
        emit_turn_lifecycle(handle, runanywhere::v1::TURN_LIFECYCLE_EVENT_KIND_COMPLETED);
        return RAC_ERROR_INSUFFICIENT_AUDIO_DATA;
    }
    if (turn_has_speech) {
        d7_emit_vad(handle, runanywhere::v1::VAD_STREAM_EVENT_KIND_SPEECH_ACTIVITY,
                    /*is_speech=*/true, session_id, turn_id, request_id, event_callback, user_data);
    }

    d7_emit_state(handle, runanywhere::v1::PIPELINE_STATE_LISTENING,
                  runanywhere::v1::PIPELINE_STATE_PROCESSING_SPEECH, session_id, turn_id,
                  request_id, event_callback, user_data);

    // Dispatch through lifecycle refs when the
    // canonical lifecycle bridge owns the loaded models; fall back to the
    // voice-agent's per-handle component for legacy load paths.
    rac::lifecycle::LifecycleSttRef stt_ref{};
    const bool have_lifecycle_stt = rac::lifecycle::acquire_lifecycle_stt(&stt_ref) == RAC_SUCCESS;

    rac_stt_result_t stt = {};
    rac_result_t rc;
    const auto t_stt = std::chrono::steady_clock::now();
    if (!cancellation.begin_stage(rac_voice_agent_turn_stage::stt)) {
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = RAC_ERROR_CANCELLED;
        turn_metrics.error_message = "Voice turn cancelled";
        d7_emit_cancelled(handle, runanywhere::v1::PIPELINE_STATE_PROCESSING_SPEECH, session_id,
                          turn_id, request_id, event_callback, user_data);
        return RAC_ERROR_CANCELLED;
    }
    if (have_lifecycle_stt) {
        rac_stt_service_t stt_service{stt_ref.ops, stt_ref.impl, stt_ref.model_id};
        rc = rac_stt_transcribe(&stt_service, audio.data(), audio.size(), nullptr, &stt);
    } else {
        rc = rac_stt_component_transcribe(handle->stt_handle, audio.data(), audio.size(), nullptr,
                                          &stt);
    }
    cancellation.end_stage();
    turn_metrics.stt_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_stt).count();
    if (cancellation.cancelled()) {
        rac_stt_result_free(&stt);
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = RAC_ERROR_CANCELLED;
        turn_metrics.error_message = "Voice turn cancelled";
        d7_emit_cancelled(handle, runanywhere::v1::PIPELINE_STATE_PROCESSING_SPEECH, session_id,
                          turn_id, request_id, event_callback, user_data);
        return RAC_ERROR_CANCELLED;
    }
    if (rc != RAC_SUCCESS) {
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = rc;
        turn_metrics.error_message = "STT transcription failed";
        d7_emit_error(handle, rc, "stt", "STT transcription failed", session_id, turn_id,
                      request_id, event_callback, user_data, /*recoverable=*/true);
        emit_component_failure(handle, "stt", rc, "STT transcription failed",
                               /*recoverable=*/true);
        return rc;
    }
    // A no-speech engine marker is not something the user said. Whisper answers
    // silence with `[BLANK_AUDIO]` / `[ Silence ]` / `(wind)` — non-empty, so it
    // passed the old `stt.text[0] == '\0'` check and became the turn: shown as
    // the user's own words, then handed to the LLM as the prompt, so the agent
    // answered a question nobody asked, out loud. The predicate treats it as
    // what it is: no speech.
    //
    // And "no speech" is not a failure. This used to raise a session error
    // (RAC_ERROR_INVALID_STATE / -231, "STT transcription was empty") through
    // BOTH error channels, which is how a quiet room ended a live macOS session:
    // the panel latched a terminal red "Error" pill reading "STT transcription
    // was empty / Click to try again", released the microphone, and left the user
    // with no way back except restarting the conversation. The segmenter is
    // allowed to be wrong occasionally about what was worth transcribing — that
    // is why the recognizer gets a look at all — and the correct answer when it
    // was is to drop the turn and carry on listening, silently.
    if (rac::stt::transcript_is_non_speech(stt.text)) {
        rac_stt_result_free(&stt);
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = RAC_ERROR_INSUFFICIENT_AUDIO_DATA;
        turn_metrics.error_message = "no speech in the captured utterance";
        RAC_LOG_INFO("VoiceAgent",
                     "Captured utterance carried no speech; dropping the turn and listening on");
        // The turn already announced PROCESSING_SPEECH, so it owes the frontend
        // the way back. Without this the panel sits on "Working out a reply…"
        // over a pipeline that has stopped working on anything.
        d7_emit_state(handle, runanywhere::v1::PIPELINE_STATE_PROCESSING_SPEECH,
                      runanywhere::v1::PIPELINE_STATE_LISTENING, session_id, turn_id, request_id,
                      event_callback, user_data);
        emit_turn_lifecycle(handle, runanywhere::v1::TURN_LIFECYCLE_EVENT_KIND_COMPLETED);
        return RAC_ERROR_INSUFFICIENT_AUDIO_DATA;
    }
    // Only emit the matching "speech ended" event if we
    // previously emitted "speech started" for this turn. Emitting
    // SPEECH_ENDED unconditionally would still desynchronize frontends
    // tracking VAD state when the turn contained no detected speech.
    if (turn_has_speech) {
        d7_emit_vad(handle, runanywhere::v1::VAD_STREAM_EVENT_KIND_SPEECH_ACTIVITY,
                    /*is_speech=*/false, session_id, turn_id, request_id, event_callback,
                    user_data);
    }
    turn_metrics.transcript_chars = stt.text ? static_cast<int32_t>(std::strlen(stt.text)) : 0;
    d7_emit_user_said(handle, stt.text, language_code, session_id, turn_id, request_id,
                      event_callback, user_data);

    d7_emit_state(handle, runanywhere::v1::PIPELINE_STATE_PROCESSING_SPEECH,
                  runanywhere::v1::PIPELINE_STATE_GENERATING_RESPONSE, session_id, turn_id,
                  request_id, event_callback, user_data);

    rac::llm::LifecycleLlmRef llm_ref{};
    const bool have_lifecycle_llm = rac::llm::acquire_lifecycle_llm(&llm_ref) == RAC_SUCCESS;
    if (have_lifecycle_llm) {
        if (llm_ref.model_id != nullptr)
            turn_metrics.model_id = llm_ref.model_id;
        if (llm_ref.framework_name != nullptr)
            turn_metrics.framework = llm_ref.framework_name;
    }
    // Build a proper voice-assistant turn: a spoken-style system prompt, a
    // brevity cap, and the prior conversation so replies stay short, on-topic,
    // and context-aware — instead of feeding the raw transcript with no guidance
    // (which is why responses were rambly/useless).
    //
    // Snapshot into local storage while handle->mutex is held so string pointers
    // remain safely bounded to this stack frame during LLM generation.
    const std::vector<VoiceConversationTurn> history_snapshot = handle->conversation_history;
    std::vector<const char*> history_ptrs;
    history_ptrs.reserve(history_snapshot.size() * 2);
    for (const auto& turn : history_snapshot) {
        if (turn.user_text.empty()) {
            continue;
        }
        history_ptrs.push_back(turn.user_text.c_str());
        history_ptrs.push_back(turn.assistant_text.c_str());
    }
    rac_llm_options_t llm_opts = make_voice_llm_options();
    if (!history_ptrs.empty()) {
        llm_opts.history = history_ptrs.data();
        llm_opts.n_history = static_cast<int32_t>(history_ptrs.size());
    }

    rac_llm_result_t llm = {};
    const auto t_llm = std::chrono::steady_clock::now();
    if (have_lifecycle_llm) {
        // Every turn owns a fresh cancellation scope. Clear only the
        // lifecycle bookkeeping bit here; each backend resets its own
        // request-scoped cancel state when generation begins.
        rac::llm::clear_lifecycle_llm_cancel(&llm_ref);
    }
    if (!cancellation.begin_stage(rac_voice_agent_turn_stage::llm) ||
        !cancellation.begin_backend()) {
        rac_stt_result_free(&stt);
        if (have_lifecycle_llm) {
            rac::llm::release_lifecycle_llm(&llm_ref);
        }
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = RAC_ERROR_CANCELLED;
        turn_metrics.error_message = "Voice turn cancelled";
        d7_emit_cancelled(handle, runanywhere::v1::PIPELINE_STATE_GENERATING_RESPONSE, session_id,
                          turn_id, request_id, event_callback, user_data);
        return RAC_ERROR_CANCELLED;
    }
    if (have_lifecycle_llm) {
        rac_llm_service_t llm_service{llm_ref.ops, llm_ref.impl, llm_ref.model_id};
        rc = rac_llm_generate(&llm_service, stt.text, &llm_opts, &llm);
    } else {
        rc = rac_llm_component_generate(handle->llm_handle, stt.text, &llm_opts, &llm);
    }
    cancellation.end_stage();
    turn_metrics.llm_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_llm).count();
    turn_metrics.tokens = llm.completion_tokens;
    if (cancellation.cancelled()) {
        rac_stt_result_free(&stt);
        rac_llm_result_free(&llm);
        if (have_lifecycle_llm) {
            rac::llm::release_lifecycle_llm(&llm_ref);
        }
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = RAC_ERROR_CANCELLED;
        turn_metrics.error_message = "Voice turn cancelled";
        d7_emit_cancelled(handle, runanywhere::v1::PIPELINE_STATE_GENERATING_RESPONSE, session_id,
                          turn_id, request_id, event_callback, user_data);
        return RAC_ERROR_CANCELLED;
    }
    if (rc != RAC_SUCCESS) {
        if (have_lifecycle_llm) {
            rac::llm::release_lifecycle_llm(&llm_ref);
        }
        rac_stt_result_free(&stt);
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = rc;
        turn_metrics.error_message = "LLM generation failed";
        d7_emit_error(handle, rc, "llm", "LLM generation failed", session_id, turn_id, request_id,
                      event_callback, user_data, /*recoverable=*/true);
        emit_component_failure(handle, "llm", rc, "LLM generation failed", /*recoverable=*/true);
        return rc;
    }
    const VoiceResponseParts response = split_voice_response(llm.text);
    turn_metrics.response_chars = static_cast<int32_t>(response.answer.size());
    const rac_result_t response_status = validate_voice_response(response);
    if (response_status != RAC_SUCCESS) {
        rac_stt_result_free(&stt);
        rac_llm_result_free(&llm);
        if (have_lifecycle_llm) {
            rac::llm::release_lifecycle_llm(&llm_ref);
        }
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = response_status;
        turn_metrics.error_message = kVoiceAgentEmptyResponseMessage;
        d7_emit_error(handle, response_status, "llm", kVoiceAgentEmptyResponseMessage, session_id,
                      turn_id, request_id, event_callback, user_data, /*recoverable=*/true);
        emit_component_failure(handle, "llm", response_status, kVoiceAgentEmptyResponseMessage,
                               /*recoverable=*/true);
        return response_status;
    }

    // Remember this turn so the next one has context. The typed turn is
    // flattened into rac_llm_options_t.history as alternating user,assistant.
    // Bound to the same flattened-entry budget so the prompt stays within the
    // context window.
    if (stt.text != nullptr && stt.text[0] != '\0') {
        handle->conversation_history.push_back(
            VoiceConversationTurn{.user_text = stt.text, .assistant_text = response.answer});
        const size_t max_turns = kVoiceAgentMaxHistoryEntries / 2;
        if (handle->conversation_history.size() > max_turns) {
            const size_t excess = handle->conversation_history.size() - max_turns;
            handle->conversation_history.erase(handle->conversation_history.begin(),
                                               handle->conversation_history.begin() +
                                                   static_cast<std::ptrdiff_t>(excess));
        }
    }

    if (!response.thinking.empty()) {
        d7_emit_assistant_token(handle, response.thinking.c_str(), false,
                                runanywhere::v1::TOKEN_KIND_THOUGHT, session_id, turn_id,
                                request_id, event_callback, user_data);
    }
    d7_emit_assistant_token(handle, response.answer.c_str(), true,
                            runanywhere::v1::TOKEN_KIND_ANSWER, session_id, turn_id, request_id,
                            event_callback, user_data);

    d7_emit_state(handle, runanywhere::v1::PIPELINE_STATE_GENERATING_RESPONSE,
                  runanywhere::v1::PIPELINE_STATE_PLAYING_TTS, session_id, turn_id, request_id,
                  event_callback, user_data);

    rac::lifecycle::LifecycleTtsRef tts_ref{};
    const bool have_lifecycle_tts = rac::lifecycle::acquire_lifecycle_tts(&tts_ref) == RAC_SUCCESS;
    rac_tts_result_t tts = {};
    const auto t_tts = std::chrono::steady_clock::now();
    if (!cancellation.begin_stage(rac_voice_agent_turn_stage::tts) ||
        !cancellation.begin_backend()) {
        if (have_lifecycle_tts) {
            rac::lifecycle::release_lifecycle_tts(&tts_ref);
        }
        rac_stt_result_free(&stt);
        rac_llm_result_free(&llm);
        if (have_lifecycle_llm) {
            rac::llm::release_lifecycle_llm(&llm_ref);
        }
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = RAC_ERROR_CANCELLED;
        turn_metrics.error_message = "Voice turn cancelled";
        d7_emit_cancelled(handle, runanywhere::v1::PIPELINE_STATE_PLAYING_TTS, session_id, turn_id,
                          request_id, event_callback, user_data);
        return RAC_ERROR_CANCELLED;
    }
    if (have_lifecycle_tts) {
        rac_tts_service_t tts_service{tts_ref.ops, tts_ref.impl, tts_ref.model_id};
        rc = rac_tts_synthesize(&tts_service, response.answer.c_str(), nullptr, &tts);
    } else {
        rc = rac_tts_component_synthesize(handle->tts_handle, response.answer.c_str(), nullptr,
                                          &tts);
    }
    cancellation.end_stage();
    turn_metrics.tts_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_tts).count();
    if (cancellation.cancelled()) {
        rac_tts_result_free(&tts);
        if (have_lifecycle_tts) {
            rac::lifecycle::release_lifecycle_tts(&tts_ref);
        }
        rac_stt_result_free(&stt);
        rac_llm_result_free(&llm);
        if (have_lifecycle_llm) {
            rac::llm::release_lifecycle_llm(&llm_ref);
        }
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = RAC_ERROR_CANCELLED;
        turn_metrics.error_message = "Voice turn cancelled";
        d7_emit_cancelled(handle, runanywhere::v1::PIPELINE_STATE_PLAYING_TTS, session_id, turn_id,
                          request_id, event_callback, user_data);
        return RAC_ERROR_CANCELLED;
    }
    if (rc != RAC_SUCCESS) {
        if (have_lifecycle_tts) {
            rac::lifecycle::release_lifecycle_tts(&tts_ref);
        }
        rac_stt_result_free(&stt);
        rac_llm_result_free(&llm);
        if (have_lifecycle_llm) {
            rac::llm::release_lifecycle_llm(&llm_ref);
        }
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        turn_metrics.error_code = rc;
        turn_metrics.error_message = "TTS synthesis failed";
        d7_emit_error(handle, rc, "tts", "TTS synthesis failed", session_id, turn_id, request_id,
                      event_callback, user_data, /*recoverable=*/true);
        emit_component_failure(handle, "tts", rc, "TTS synthesis failed", /*recoverable=*/true);
        return rc;
    }

    d7_emit_audio(handle, tts.audio_data && tts.audio_size > 0 ? tts.audio_data : nullptr,
                  tts.audio_data && tts.audio_size > 0 ? tts.audio_size : 0,
                  tts.sample_rate > 0 ? tts.sample_rate : RAC_TTS_DEFAULT_SAMPLE_RATE, true,
                  session_id, turn_id, request_id, event_callback, user_data);

    // When the caller wants the synthesized reply inline (the streaming
    // feed-audio ingress path), package transcript + response + TTS audio as
    // a VoiceAgentResult. The audio is converted to a self-describing WAV so
    // the SDK plays it directly without tracking raw float32 rate/encoding.
    if (out_result) {
        out_result->set_speech_detected(turn_has_speech);
        out_result->set_transcription(stt.text);
        if (!response.answer.empty()) {
            out_result->set_assistant_response(response.answer);
        }
        if (!response.thinking.empty()) {
            out_result->set_thinking_content(response.thinking);
        }
        if (tts.audio_data && tts.audio_size > 0) {
            void* wav_data = nullptr;
            size_t wav_size = 0;
            if (rac_audio_float32_to_wav(tts.audio_data, tts.audio_size,
                                         tts.sample_rate > 0 ? tts.sample_rate
                                                             : RAC_TTS_DEFAULT_SAMPLE_RATE,
                                         &wav_data, &wav_size) == RAC_SUCCESS &&
                wav_data && wav_size > 0) {
                out_result->set_synthesized_audio(wav_data, wav_size);
                std::free(wav_data);
            }
        }
        fill_component_states(handle, out_result->mutable_final_state());
    }

    // Honor the documented PLAYING_TTS -> COOLDOWN -> IDLE
    // pathway so frontends gating the microphone on
    // rac_audio_pipeline_can_activate_microphone() get the 800ms feedback-
    // prevention window the architecture promises. Skipping COOLDOWN here
    // let the mic reopen instantly after TTS, capturing TTS bleed-through.
    d7_emit_state(handle, runanywhere::v1::PIPELINE_STATE_PLAYING_TTS,
                  runanywhere::v1::PIPELINE_STATE_COOLDOWN, session_id, turn_id, request_id,
                  event_callback, user_data);
    d7_emit_state(handle, runanywhere::v1::PIPELINE_STATE_COOLDOWN,
                  runanywhere::v1::PIPELINE_STATE_IDLE, session_id, turn_id, request_id,
                  event_callback, user_data);
    emit_turn_lifecycle(handle, runanywhere::v1::TURN_LIFECYCLE_EVENT_KIND_COMPLETED, stt.text,
                        response.answer.c_str());

    rac_stt_result_free(&stt);
    rac_llm_result_free(&llm);
    rac_tts_result_free(&tts);
    if (have_lifecycle_tts) {
        rac::lifecycle::release_lifecycle_tts(&tts_ref);
    }
    if (have_lifecycle_llm) {
        rac::llm::release_lifecycle_llm(&llm_ref);
    }
    if (have_lifecycle_stt) {
        rac::lifecycle::release_lifecycle_stt(&stt_ref);
    }
    return RAC_SUCCESS;
}

}  // namespace rac::voice_agent::detail

#endif  // RAC_HAVE_PROTOBUF

extern "C" rac_result_t rac_voice_agent_process_turn_proto(
    rac_voice_agent_handle_t handle, const uint8_t* request_bytes, size_t request_size,
    rac_voice_agent_turn_event_callback_fn event_callback, void* user_data) {
#if !defined(RAC_HAVE_PROTOBUF)
    (void)handle;
    (void)request_bytes;
    (void)request_size;
    (void)event_callback;
    (void)user_data;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    using namespace rac::voice_agent::detail;
    if (!handle || !event_callback)
        return RAC_ERROR_INVALID_ARGUMENT;
    if (!proto_bytes_valid(request_bytes, request_size))
        return RAC_ERROR_DECODING_ERROR;

    runanywhere::v1::VoiceAgentTurnRequest request;
    if (!request.ParseFromArray(proto_parse_data(request_bytes, request_size),
                                static_cast<int>(request_size))) {
        return RAC_ERROR_DECODING_ERROR;
    }

    const std::string session_id = request.session_id();
    const std::string request_id = request.request_id();
    const std::string turn_id = d7_pick_turn_id(request_id);

    // Admit under the in-flight barrier so rac_voice_agent_destroy's
    // drain loop covers this full STT+LLM+TTS turn. The d7 path reads
    // is_configured below outside handle->mutex, so without the barrier a
    // concurrent destroy could flip is_shutting_down after that read and tear
    // the agent down mid-turn while this thread still emits events on it.
    InFlightGuard guard(handle);
    if (!guard.admitted()) {
        d7_emit_error(handle, RAC_ERROR_INVALID_STATE, "voice_agent",
                      "voice agent is shutting down", session_id, turn_id, request_id,
                      event_callback, user_data);
        return RAC_ERROR_INVALID_STATE;
    }

    if (!handle->is_configured.load(std::memory_order_acquire)) {
        d7_emit_error(handle, RAC_ERROR_NOT_INITIALIZED, "voice_agent",
                      "voice agent is not initialized", session_id, turn_id, request_id,
                      event_callback, user_data);
        emit_component_failure(handle, "voice_agent", RAC_ERROR_NOT_INITIALIZED,
                               "voice agent is not initialized");
        return RAC_ERROR_NOT_INITIALIZED;
    }

    // The VAD -> STT -> LLM -> TTS pipeline + event emission is shared with
    // the streaming feed-audio ingress path (rac_voice_agent_feed_audio_proto).
    // VoiceAgentTurnRequest.language is the per-turn override directly
    // (VoiceSessionConfig was deleted).
    const std::string language_code =
        request.has_language() ? request.language() : std::string();
    return rac::voice_agent::detail::d7_process_utterance(
        handle, request.audio_data(), session_id, turn_id, request_id, language_code,
        event_callback, user_data, /*out_result=*/nullptr);
#endif
}

extern "C" rac_result_t rac_voice_agent_cancel_turn_proto(rac_voice_agent_handle_t handle,
                                                          const uint8_t* request_bytes,
                                                          size_t request_size) {
#if !defined(RAC_HAVE_PROTOBUF)
    (void)handle;
    (void)request_bytes;
    (void)request_size;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    using namespace rac::voice_agent::detail;
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;
    if (!proto_bytes_valid(request_bytes, request_size))
        return RAC_ERROR_DECODING_ERROR;

    runanywhere::v1::VoiceAgentTurnRequest request;
    if (!request.ParseFromArray(proto_parse_data(request_bytes, request_size),
                                static_cast<int>(request_size))) {
        return RAC_ERROR_DECODING_ERROR;
    }
    if (request.request_id().empty())
        return RAC_ERROR_INVALID_ARGUMENT;

    InFlightGuard guard(handle);
    if (!guard.admitted())
        return RAC_ERROR_INVALID_STATE;

    // Latch the exact request before forwarding to a backend. If the worker
    // isolate has not entered the turn yet, d7_process_utterance observes this
    // id at its first boundary and exits without starting inference. If it is
    // already running, only the matching turn's active modality is interrupted.
    d7_request_cancellation(handle, request.request_id());

    RAC_LOG_INFO("VoiceAgent", "Cancellation requested for voice turn %s",
                 request.request_id().c_str());
    return RAC_SUCCESS;
#endif
}

extern "C" rac_result_t rac_voice_agent_transcribe_proto(rac_voice_agent_handle_t handle,
                                                         const uint8_t* request_bytes,
                                                         size_t request_size,
                                                         rac_proto_buffer_t* out_result) {
    if (!out_result)
        return RAC_ERROR_INVALID_ARGUMENT;
#if !defined(RAC_HAVE_PROTOBUF)
    (void)handle;
    (void)request_bytes;
    (void)request_size;
    return rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                      "protobuf support is not available");
#else
    using namespace rac::voice_agent::detail;
    if (!handle) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_HANDLE,
                                          "voice-agent handle is required");
    }
    if (!proto_bytes_valid(request_bytes, request_size)) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "transcribe request bytes are invalid");
    }
    runanywhere::v1::VoiceAgentTranscribeProtoRequest request;
    if (!request.ParseFromArray(proto_parse_data(request_bytes, request_size),
                                static_cast<int>(request_size))) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "failed to parse VoiceAgentTranscribeProtoRequest");
    }
    const std::string& audio = request.audio_data();
    if (audio.empty()) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_ARGUMENT,
                                          "transcribe request is missing audio_data");
    }

    // Admit under the in-flight barrier so destroy()'s drain loop
    // covers this STT inference call (which takes no handle->mutex at all).
    InFlightGuard guard(handle);
    if (!guard.admitted()) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_STATE,
                                          "voice agent is shutting down");
    }

    // Prefer the canonical lifecycle STT ref; fall back
    // to the component-handle path so legacy callers still work end-to-end.
    rac::lifecycle::LifecycleSttRef stt_ref{};
    const bool have_lifecycle_stt = rac::lifecycle::acquire_lifecycle_stt(&stt_ref) == RAC_SUCCESS;
    if (!have_lifecycle_stt &&
        (!handle->stt_handle ||
         rac_stt_component_get_state(handle->stt_handle) != RAC_LIFECYCLE_STATE_LOADED)) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_NOT_INITIALIZED,
                                          "STT component is not loaded");
    }

    rac_stt_result_t stt = {};
    rac_result_t rc;
    if (have_lifecycle_stt) {
        rac_stt_service_t stt_service{stt_ref.ops, stt_ref.impl, stt_ref.model_id};
        rc = rac_stt_transcribe(&stt_service, audio.data(), audio.size(), nullptr, &stt);
    } else {
        rc = rac_stt_component_transcribe(handle->stt_handle, audio.data(), audio.size(), nullptr,
                                          &stt);
    }
    if (rc != RAC_SUCCESS) {
        if (have_lifecycle_stt) {
            rac::lifecycle::release_lifecycle_stt(&stt_ref);
        }
        return rac_proto_buffer_set_error(out_result, rc, "STT transcription failed");
    }
    runanywhere::v1::STTOutput output;
    // Same normalisation as `fill_stt_output` on the proto path: an engine's
    // no-speech marker is published as empty so every SDK renders its own honest
    // empty state instead of showing `[BLANK_AUDIO]` as words the speaker said.
    if (stt.text)
        output.set_text(rac::stt::transcript_for_display(stt.text));
    output.set_confidence(stt.confidence);
    if (stt.detected_language)
        output.set_language(stt.detected_language);
    if (stt.processing_time_ms > 0) {
        auto* metadata = output.mutable_metadata();
        metadata->set_processing_time_ms(stt.processing_time_ms);
    }
    output.set_timestamp_ms(rac_get_current_time_ms());
    rac_stt_result_free(&stt);
    if (have_lifecycle_stt) {
        rac::lifecycle::release_lifecycle_stt(&stt_ref);
    }
    return copy_proto_message(output, out_result);
#endif
}

extern "C" rac_result_t rac_voice_agent_synthesize_speech_proto(rac_voice_agent_handle_t handle,
                                                                const uint8_t* request_bytes,
                                                                size_t request_size,
                                                                rac_proto_buffer_t* out_result) {
    if (!out_result)
        return RAC_ERROR_INVALID_ARGUMENT;
#if !defined(RAC_HAVE_PROTOBUF)
    (void)handle;
    (void)request_bytes;
    (void)request_size;
    return rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                      "protobuf support is not available");
#else
    using namespace rac::voice_agent::detail;
    if (!handle) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_HANDLE,
                                          "voice-agent handle is required");
    }
    if (!proto_bytes_valid(request_bytes, request_size)) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "synthesize request bytes are invalid");
    }
    runanywhere::v1::VoiceAgentSynthesizeSpeechProtoRequest request;
    if (!request.ParseFromArray(proto_parse_data(request_bytes, request_size),
                                static_cast<int>(request_size))) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "failed to parse VoiceAgentSynthesizeSpeechProtoRequest");
    }
    if (request.text().empty()) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_ARGUMENT,
                                          "synthesize request is missing text");
    }

    // Admit under the in-flight barrier so destroy()'s drain loop
    // covers this TTS synthesis call (which takes no handle->mutex at all).
    InFlightGuard guard(handle);
    if (!guard.admitted()) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_STATE,
                                          "voice agent is shutting down");
    }

    // Prefer the canonical lifecycle TTS ref; fall back
    // to the component-handle path so legacy callers still work end-to-end.
    rac::lifecycle::LifecycleTtsRef tts_ref{};
    const bool have_lifecycle_tts = rac::lifecycle::acquire_lifecycle_tts(&tts_ref) == RAC_SUCCESS;
    if (!have_lifecycle_tts &&
        (!handle->tts_handle ||
         rac_tts_component_get_state(handle->tts_handle) != RAC_LIFECYCLE_STATE_LOADED)) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_NOT_INITIALIZED,
                                          "TTS component is not loaded");
    }

    rac_tts_result_t tts = {};
    rac_result_t rc;
    if (have_lifecycle_tts) {
        rac_tts_service_t tts_service{tts_ref.ops, tts_ref.impl, tts_ref.model_id};
        rc = rac_tts_synthesize(&tts_service, request.text().c_str(), nullptr, &tts);
    } else {
        rc =
            rac_tts_component_synthesize(handle->tts_handle, request.text().c_str(), nullptr, &tts);
    }
    if (rc != RAC_SUCCESS) {
        if (have_lifecycle_tts) {
            rac::lifecycle::release_lifecycle_tts(&tts_ref);
        }
        return rac_proto_buffer_set_error(out_result, rc, "TTS synthesis failed");
    }
    runanywhere::v1::TTSOutput output;
    if (tts.audio_data && tts.audio_size > 0)
        output.set_audio_data(tts.audio_data, tts.audio_size);
    output.set_sample_rate(tts.sample_rate > 0 ? tts.sample_rate : RAC_TTS_DEFAULT_SAMPLE_RATE);
    output.set_duration_ms(tts.duration_ms);
    output.set_timestamp_ms(rac_get_current_time_ms());
    output.set_is_final(true);
    rac_tts_result_free(&tts);
    if (have_lifecycle_tts) {
        rac::lifecycle::release_lifecycle_tts(&tts_ref);
    }
    return copy_proto_message(output, out_result);
#endif
}

extern "C" rac_result_t
rac_voice_agent_component_create_proto(const uint8_t* config_bytes, size_t config_size,
                                       rac_voice_agent_handle_t* out_handle) {
    if (!out_handle)
        return RAC_ERROR_INVALID_ARGUMENT;
#if !defined(RAC_HAVE_PROTOBUF)
    (void)config_bytes;
    (void)config_size;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    using namespace rac::voice_agent::detail;
    if (!proto_bytes_valid(config_bytes, config_size))
        return RAC_ERROR_DECODING_ERROR;
    runanywhere::v1::VoiceAgentComposeConfig proto;
    if (config_size > 0 && !proto.ParseFromArray(proto_parse_data(config_bytes, config_size),
                                                 static_cast<int>(config_size))) {
        return RAC_ERROR_DECODING_ERROR;
    }
    rac_voice_agent_handle_t handle = nullptr;
    rac_result_t rc = rac_voice_agent_create_standalone(&handle);
    if (rc != RAC_SUCCESS)
        return rc;
    if (config_size > 0) {
        rac_voice_agent_config_t config = config_from_proto(proto);
        rc = rac_voice_agent_initialize(handle, &config);
        if (rc != RAC_SUCCESS) {
            rac_voice_agent_destroy(handle);
            return rc;
        }
    }
    *out_handle = handle;
    return RAC_SUCCESS;
#endif
}

extern "C" rac_result_t rac_voice_agent_component_destroy_proto(rac_voice_agent_handle_t handle) {
    if (handle)
        rac_voice_agent_destroy(handle);
    return RAC_SUCCESS;
}

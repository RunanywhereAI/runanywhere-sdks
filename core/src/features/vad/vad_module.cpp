/**
 * @file vad_module.cpp
 * @brief Unified VAD feature module.
 *
 * W4 component unification: merges the former vad_component.cpp (handle-based
 * dual-backend component path — always-on energy VAD + optional model VAD —
 * plus the *_component_*_proto verbs) with VAD's slice of
 * rac_nonllm_lifecycle_proto_abi.cpp (the handle-less
 * rac_vad_process_lifecycle_proto + configure/start/stop/reset verbs) into one
 * TU. The dual-backend dispatch (model-first, energy-fallback) is preserved.
 *
 * The component section is a direct translation of Swift's VADCapability.swift;
 * do NOT add features not present in the Swift code.
 */

#include "rac_vad_service_internal.h"
#include "vad_activity_internal.h"
#include "vad_threshold_registry.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "features/rac_nonllm_lifecycle_bridge.h"
#include "rac/core/capabilities/rac_lifecycle.h"
#include "rac/core/rac_core.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_platform_adapter.h"
#include "rac/core/rac_structured_error.h"
#include "rac/core/rac_types.h"
#include "rac/features/vad/rac_vad_component.h"
#include "rac/features/vad/rac_vad_energy.h"
#include "rac/features/vad/rac_vad_proto_adapters.h"
#include "rac/features/vad/rac_vad_service.h"
#include "rac/features/vad/rac_vad_stream.h"
#include "rac/foundation/rac_proto_adapters.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "sdk_events.pb.h"
#include "vad_options.pb.h"
#include "voice_events.pb.h"

#include "foundation/rac_proto_marshal_internal.h"
#include "infrastructure/events/sdk_event_publish.h"
#endif

// =============================================================================
// INTERNAL STRUCTURES
// =============================================================================

static constexpr float kDefaultModelVadThreshold = 0.5f;

static bool is_valid_vad_threshold(float threshold) {
    return std::isfinite(threshold) && threshold >= 0.0f && threshold <= 1.0f;
}

struct ActivityCallbackRegistration {
    rac_vad_activity_callback_fn callback = nullptr;
    void* user_data = nullptr;
    std::shared_ptr<void> owned_state;
    std::mutex mutex;
    std::condition_variable idle_cv;
    int in_flight = 0;
};

struct ActivityEvent {
    rac_speech_activity_t activity = RAC_SPEECH_STARTED;
    std::shared_ptr<ActivityCallbackRegistration> registration;
};

struct rac_vad_component {
    /** Energy VAD service handle (built-in fallback) */
    rac_energy_vad_handle_t vad_service;

    /** Model-loaded VAD service (from service registry, e.g. ONNX Silero) */
    rac_vad_service_t* model_service;

    /** Whether a model-based VAD service is loaded */
    std::atomic<bool> is_model_loaded;

    /** Loaded model ID */
    char* loaded_model_id;

    /** Configuration */
    rac_vad_config_t config;

    /** Threshold reported for the active model detector. Kept separate from
     *  the energy fallback configuration so model tuning does not silently
     *  change fallback behavior after unload. */
    float model_threshold;

    /** Activity callback registration. Queued events keep a reference to the
     *  registration that was active when they were queued. */
    std::shared_ptr<ActivityCallbackRegistration> activity_registration;
    /** Activity events queued while mtx is held; dispatched after it releases. */
    std::deque<ActivityEvent> pending_activity;
    /** Thread currently draining pending_activity; empty when idle. Guarded by mtx. */
    std::thread::id activity_dispatcher;
    /** Registration whose callback is currently running; guarded by mtx. */
    std::shared_ptr<ActivityCallbackRegistration> activity_executing;
    /** Retired registrations that may still have callbacks in flight; guarded by mtx. */
    std::vector<std::shared_ptr<ActivityCallbackRegistration>> retired_activity_registrations;

    /** Audio callback */
    rac_vad_audio_callback_fn audio_callback;
    void* audio_user_data;

    /** Initialization state (atomic for lock-free query from callbacks) */
    std::atomic<bool> is_initialized;

    /** Set between start() and stop() so stop() on a never-started component
     *  doesn't emit an unpaired vad.stopped telemetry event. */
    bool is_running = false;

    /** Mutex for thread safety */
    std::mutex mtx;

    rac_vad_component()
        : vad_service(nullptr),
          model_service(nullptr),
          is_model_loaded(false),
          loaded_model_id(nullptr),
          model_threshold(kDefaultModelVadThreshold),
          audio_callback(nullptr),
          audio_user_data(nullptr),
          is_initialized(false) {
        // Initialize with defaults - matches rac_vad_types.h rac_vad_config_t
        config = RAC_VAD_CONFIG_DEFAULT;
    }
};

// =============================================================================
// HELPER FUNCTIONS
// =============================================================================

namespace {

// VAD utterance accumulator for telemetry enrichment. Keyed by an opaque
// pointer so both the component activity path (key = component) and the
// handle-less lifecycle process path (key = a static sentinel) share it. Tracks
// per-utterance speech/silence duration + segment count, plus prev-frame speech
// state for edge detection on the lifecycle path (whose backend returns raw
// per-frame is_speech, not debounced transitions). Cleared on destroy/reset.
struct VadUtteranceState {
    int64_t utterance_start_ms = 0;  // when the current speech segment began
    int64_t last_transition_ms = 0;  // last STARTED/ENDED time (silence base)
    int32_t segment_count = 0;       // speech segments observed since reset
    int32_t sample_rate = 0;         // last seen sample rate (for end-flush on reset)
    std::string model_id;            // last seen VAD model id (for end-flush on reset)
    bool prev_is_speech = false;     // last frame verdict (lifecycle edge detect)
    bool has_prev = false;           // whether prev_is_speech is meaningful yet
};

// Per-utterance metrics returned by a transition; published to telemetry.
struct VadMetrics {
    int64_t speech_ms = 0;
    int64_t silence_ms = 0;
    int32_t segment_count = 0;
};

std::mutex& vad_utterance_mutex() {
    static std::mutex m;
    return m;
}

std::unordered_map<const void*, VadUtteranceState>& vad_utterance_states() {
    static std::unordered_map<const void*, VadUtteranceState> m;
    return m;
}

// Stable sentinel key for the process-wide handle-less lifecycle VAD (singleton
// model → one logical session).
const void* lifecycle_vad_key() {
    static const int sentinel = 0;
    return &sentinel;
}

void forget_vad_utterance_state(const void* key) {
    std::lock_guard<std::mutex> lock(vad_utterance_mutex());
    vad_utterance_states().erase(key);
}

// Update durations/segment count for a STARTED/ENDED transition on @p st.
// Caller holds vad_utterance_mutex().
VadMetrics apply_vad_transition(VadUtteranceState& st, bool started, int64_t now_ms) {
    VadMetrics m;
    if (started) {
        if (st.last_transition_ms > 0) {
            m.silence_ms = now_ms - st.last_transition_ms;
        }
        st.utterance_start_ms = now_ms;
        st.last_transition_ms = now_ms;
        st.segment_count += 1;
    } else {
        if (st.utterance_start_ms > 0) {
            m.speech_ms = now_ms - st.utterance_start_ms;
        }
        st.last_transition_ms = now_ms;
    }
    m.segment_count = st.segment_count;
    return m;
}

// Component path: explicit STARTED/ENDED from the energy VAD's debounced state
// machine — just record the transition.
VadMetrics record_vad_transition(const void* key, bool started) {
    std::lock_guard<std::mutex> lock(vad_utterance_mutex());
    return apply_vad_transition(vad_utterance_states()[key], started, rac_get_current_time_ms());
}

// Lifecycle path: raw per-frame is_speech → detect the edge ourselves (treating
// pre-history as silence) and record the transition. fire==false → no edge.
struct VadEdge {
    bool fire = false;
    bool started = false;
    VadMetrics metrics;
};

VadEdge step_lifecycle_vad(bool is_speech_now, int32_t sample_rate, const char* model_id) {
    VadEdge edge;
    std::lock_guard<std::mutex> lock(vad_utterance_mutex());
    VadUtteranceState& st = vad_utterance_states()[lifecycle_vad_key()];
    st.sample_rate = sample_rate;
    if (model_id != nullptr && model_id[0] != '\0') {
        st.model_id = model_id;
    }
    const bool prev = st.has_prev && st.prev_is_speech;
    st.prev_is_speech = is_speech_now;
    st.has_prev = true;
    if (is_speech_now == prev) {
        return edge;  // no transition
    }
    edge.fire = true;
    edge.started = is_speech_now;
    edge.metrics = apply_vad_transition(st, is_speech_now, rac_get_current_time_ms());
    return edge;
}

#if defined(RAC_HAVE_PROTOBUF)

struct ProtoActivityContext {
    rac_vad_proto_stream_event_callback_fn callback{nullptr};
    void* user_data{nullptr};
    std::string request_id;
    std::atomic<uint64_t> next_seq{1};
};

bool proto_bytes_valid(const uint8_t* bytes, size_t size) {
    return rac::proto::bytes_valid(bytes, size);
}

const void* proto_parse_data(const uint8_t* bytes, size_t size) {
    return rac::proto::parse_bytes(bytes, size);
}

rac_result_t copy_proto_message(const google::protobuf::MessageLite& message,
                                rac_proto_buffer_t* out) {
    return rac::proto::copy_message(message, out, "failed to serialize VAD proto result");
}

float compute_rms_energy(const float* samples, size_t count) {
    if (!samples || count == 0) {
        return 0.0f;
    }
    double sum = 0.0;
    for (size_t i = 0; i < count; ++i) {
        sum += static_cast<double>(samples[i]) * static_cast<double>(samples[i]);
    }
    return static_cast<float>(std::sqrt(sum / static_cast<double>(count)));
}

runanywhere::v1::SpeechActivityKind speech_activity_kind(rac_speech_activity_t activity) {
    switch (activity) {
        case RAC_SPEECH_STARTED:
            return runanywhere::v1::SPEECH_ACTIVITY_KIND_SPEECH_STARTED;
        case RAC_SPEECH_ENDED:
            return runanywhere::v1::SPEECH_ACTIVITY_KIND_SPEECH_ENDED;
        case RAC_SPEECH_ONGOING:
            return runanywhere::v1::SPEECH_ACTIVITY_KIND_ONGOING;
        default:
            return runanywhere::v1::SPEECH_ACTIVITY_KIND_UNSPECIFIED;
    }
}

int64_t current_time_us() {
    return rac_get_current_time_ms() * 1000;
}

std::string make_vad_request_id(rac_handle_t handle) {
    const auto handle_bits = reinterpret_cast<uintptr_t>(handle);
    return "vad-" + std::to_string(handle_bits) + "-" + std::to_string(rac_get_current_time_ms());
}

bool validate_vad_stream_event(const runanywhere::v1::VADStreamEvent& event) {
    if (event.timestamp_us() <= 0 || event.request_id().empty()) {
        return false;
    }

    switch (event.kind()) {
        case runanywhere::v1::VAD_STREAM_EVENT_KIND_FRAME:
            return event.has_result();
        case runanywhere::v1::VAD_STREAM_EVENT_KIND_SPEECH_ACTIVITY:
            return event.has_activity();
        case runanywhere::v1::VAD_STREAM_EVENT_KIND_ERROR:
            return event.has_error();
        default:
            return false;
    }
}

void emit_vad_stream_event(const runanywhere::v1::VADStreamEvent& event,
                           rac_vad_proto_stream_event_callback_fn callback, void* user_data) {
    if (!callback || !validate_vad_stream_event(event)) {
        return;
    }

    const size_t size = event.ByteSizeLong();
    std::vector<uint8_t> bytes(size);
    if (size == 0 || event.SerializeToArray(bytes.data(), static_cast<int>(bytes.size()))) {
        callback(bytes.empty() ? nullptr : bytes.data(), bytes.size(), user_data);
    }
}

void publish_vad_pipeline_event(bool is_speech, float confidence, float energy, int32_t duration_ms,
                                rac_result_t error_code = RAC_SUCCESS) {
    runanywhere::v1::VoiceEvent voice_event;
    // VoiceEvent.timestamp_us was renamed to timestamp_ms (the producer clock
    // is millisecond-granular; no *1000 conversion needed anymore).
    voice_event.set_timestamp_ms(rac_get_current_time_ms());
    voice_event.set_category(error_code == RAC_SUCCESS ? runanywhere::v1::EVENT_CATEGORY_VAD
                                                       : runanywhere::v1::EVENT_CATEGORY_ERROR);
    voice_event.set_severity(error_code == RAC_SUCCESS ? runanywhere::v1::ERROR_SEVERITY_INFO
                                                       : runanywhere::v1::ERROR_SEVERITY_ERROR);
    voice_event.set_component(runanywhere::v1::VOICE_PIPELINE_COMPONENT_VAD);
    if (error_code == RAC_SUCCESS) {
        auto* vad = voice_event.mutable_vad();
        // VADEvent.type uses VADStreamEventKind; the speech/silence
        // direction is carried in the companion is_speech field below.
        vad->set_type(runanywhere::v1::VAD_STREAM_EVENT_KIND_SPEECH_ACTIVITY);
        vad->set_probability(confidence);
        vad->set_is_speech(is_speech);
        vad->set_speech_duration_ms(is_speech ? duration_ms : 0);
        vad->set_silence_duration_ms(is_speech ? 0 : duration_ms);
        vad->set_noise_floor_db(energy > 0.0f ? 20.0 * std::log10(energy) : -120.0);
    } else {
        // VoiceEvent.error was deleted; the one error payload in this domain
        // is now the session_error oneof arm (VoiceSessionError).
        auto* error = voice_event.mutable_session_error();
        const int32_t signed_code = static_cast<int32_t>(error_code);
        const int32_t abs_code = signed_code < 0 ? -signed_code : signed_code;
        error->set_code(static_cast<runanywhere::v1::ErrorCode>(abs_code));
        error->set_message(rac_error_message(error_code));
        error->set_failed_component("vad");
        error->set_c_abi_code(signed_code);
        error->set_recoverable(true);
    }

    runanywhere::v1::SDKEvent sdk_event;
    sdk_event.set_timestamp_ms(rac_get_current_time_ms());
    sdk_event.set_id("vad-" + std::to_string(sdk_event.timestamp_ms()));
    sdk_event.set_category(error_code == RAC_SUCCESS ? runanywhere::v1::EVENT_CATEGORY_VAD
                                                     : runanywhere::v1::EVENT_CATEGORY_FAILURE);
    sdk_event.set_component(runanywhere::v1::SDK_COMPONENT_VAD);
    sdk_event.set_severity(error_code == RAC_SUCCESS ? runanywhere::v1::ERROR_SEVERITY_INFO
                                                     : runanywhere::v1::ERROR_SEVERITY_ERROR);
    sdk_event.set_destination(runanywhere::v1::EVENT_DESTINATION_ALL);
    sdk_event.set_source("cpp");
    sdk_event.set_operation_id("vad.process");
    sdk_event.mutable_voice_pipeline()->CopyFrom(voice_event);
    // Route through the events layer. telemetry_records gates per-frame VAD out
    // of the telemetry batch (only failures recorded), so this does not flood.
    (void)rac::events::publish_prebuilt(sdk_event);
}

// Build + publish the per-utterance VAD speech-activity telemetry event for a
// transition. Shared by the component activity callback and the handle-less
// lifecycle process path. duration_ms(7) is read as speech_duration_ms by the
// telemetry extractor; silence_duration_ms / segment_count ride the envelope
// properties carrier (no VoiceLifecycleEvent fields). Telemetry-only destination.
void publish_vad_speech_telemetry(bool started, const VadMetrics& metrics, int32_t sample_rate,
                                  const char* model_id) {
    runanywhere::v1::SDKEvent event;
    auto* voice = event.mutable_voice();
    voice->set_kind(started ? runanywhere::v1::VOICE_EVENT_KIND_SPEECH_STARTED
                            : runanywhere::v1::VOICE_EVENT_KIND_SPEECH_ENDED);
    if (model_id != nullptr && model_id[0] != '\0') {
        voice->set_model_id(model_id);
    }
    if (!started && metrics.speech_ms > 0) {
        voice->set_duration_ms(metrics.speech_ms);
    }
    if (sample_rate > 0) {
        voice->set_sample_rate(sample_rate);
    }
    if (metrics.silence_ms > 0) {
        (*event.mutable_properties())["silence_duration_ms"] = std::to_string(metrics.silence_ms);
    }
    if (metrics.segment_count > 0) {
        (*event.mutable_properties())["segment_count"] = std::to_string(metrics.segment_count);
    }
    event.set_destination(rac::events::legacy_destination_telemetry());
    (void)rac::events::publish(event, runanywhere::v1::SDK_COMPONENT_VAD,
                               runanywhere::v1::EVENT_CATEGORY_VAD);
}

// Handle-less lifecycle process telemetry: per-frame VAD event for the in-app
// event stream + edge-detected speech-activity telemetry rows. The handle-less
// path (rac_vad_process_lifecycle_proto) otherwise publishes nothing, so
// standalone VAD never reached the telemetry dashboard. Mirrors the component
// path's two layers (event stream + per-utterance telemetry).
void emit_lifecycle_vad_telemetry(bool is_speech_now, int32_t sample_rate, float confidence,
                                  float energy, int32_t duration_ms, const char* model_id) {
    publish_vad_pipeline_event(is_speech_now, confidence, energy, duration_ms);
    const VadEdge edge = step_lifecycle_vad(is_speech_now, sample_rate, model_id);
    if (edge.fire) {
        publish_vad_speech_telemetry(edge.started, edge.metrics, sample_rate, model_id);
    }
}

// On session reset, if a speech utterance is still open (the stream stopped
// mid-speech before a trailing silence frame arrived), emit its SPEECH_ENDED so
// every STARTED has a matching ENDED row in telemetry.
void flush_lifecycle_vad_end() {
    bool emit = false;
    VadMetrics metrics;
    int32_t sample_rate = 0;
    std::string model_id;
    {
        std::lock_guard<std::mutex> lock(vad_utterance_mutex());
        VadUtteranceState& st = vad_utterance_states()[lifecycle_vad_key()];
        if (st.has_prev && st.prev_is_speech) {
            sample_rate = st.sample_rate;
            model_id = st.model_id;
            metrics = apply_vad_transition(st, /*started=*/false, rac_get_current_time_ms());
            st.prev_is_speech = false;
            emit = true;
        }
    }
    if (emit) {
        publish_vad_speech_telemetry(/*started=*/false, metrics, sample_rate,
                                     model_id.empty() ? nullptr : model_id.c_str());
    }
}

void proto_activity_trampoline(rac_speech_activity_t activity, void* user_data) {
    auto* context = static_cast<ProtoActivityContext*>(user_data);
    if (!context || !context->callback) {
        return;
    }

    runanywhere::v1::VADStreamEvent event;
    event.set_seq(context->next_seq.fetch_add(1, std::memory_order_relaxed));
    event.set_timestamp_us(current_time_us());
    event.set_request_id(context->request_id);
    event.set_kind(runanywhere::v1::VAD_STREAM_EVENT_KIND_SPEECH_ACTIVITY);
    auto* payload = event.mutable_activity();
    payload->set_event_type(speech_activity_kind(activity));
    payload->set_timestamp_ms(rac_get_current_time_ms());
    emit_vad_stream_event(event, context->callback, context->user_data);
}

#endif  // RAC_HAVE_PROTOBUF

}  // namespace

namespace {

// The activity callback may query the component, which locks component->mtx.
// Queue events while that lock is held and invoke the user callback after it
// is released. Events bind to the registration active when they were queued,
// and one thread drains a component's queue at a time to keep delivery ordered.
// Nodes live on the draining thread's stack so entering dispatch never allocates.
struct ActivityDispatchNode {
    const rac_vad_component* component = nullptr;
    const ActivityDispatchNode* previous = nullptr;
};

thread_local const ActivityDispatchNode* t_activity_dispatch_stack = nullptr;

int activity_dispatch_depth(const rac_vad_component* component) {
    int depth = 0;
    for (const ActivityDispatchNode* node = t_activity_dispatch_stack; node != nullptr;
         node = node->previous) {
        if (node->component == component) {
            ++depth;
        }
    }
    return depth;
}

struct ComponentOperationNode {
    const rac_vad_component* component = nullptr;
    const ComponentOperationNode* previous = nullptr;
};

thread_local const ComponentOperationNode* t_component_operation_stack = nullptr;

bool component_operation_active_on_this_thread(const rac_vad_component* component) {
    for (const ComponentOperationNode* node = t_component_operation_stack; node != nullptr;
         node = node->previous) {
        if (node->component == component) {
            return true;
        }
    }
    return false;
}

void acquire_registration(const std::shared_ptr<ActivityCallbackRegistration>& registration) {
    if (!registration) {
        return;
    }
    std::lock_guard<std::mutex> lock(registration->mutex);
    ++registration->in_flight;
}

void release_registration(const std::shared_ptr<ActivityCallbackRegistration>& registration) {
    if (!registration) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(registration->mutex);
        --registration->in_flight;
    }
    registration->idle_cv.notify_all();
}

void wait_for_registration_idle(
    const std::shared_ptr<ActivityCallbackRegistration>& registration) {
    if (!registration) {
        return;
    }
    std::unique_lock<std::mutex> lock(registration->mutex);
    registration->idle_cv.wait(lock, [&] { return registration->in_flight == 0; });
}

bool registration_is_idle(const std::shared_ptr<ActivityCallbackRegistration>& registration) {
    if (!registration) {
        return true;
    }
    std::lock_guard<std::mutex> lock(registration->mutex);
    return registration->in_flight == 0;
}

void track_retired_registration_locked(
    rac_vad_component* component,
    const std::shared_ptr<ActivityCallbackRegistration>& registration) {
    if (!registration) {
        return;
    }
    for (const auto& tracked : component->retired_activity_registrations) {
        if (tracked == registration) {
            return;
        }
    }
    component->retired_activity_registrations.push_back(registration);
}

void prune_idle_retired_registrations_locked(rac_vad_component* component) {
    auto& retired = component->retired_activity_registrations;
    for (auto it = retired.begin(); it != retired.end();) {
        if (registration_is_idle(*it)) {
            it = retired.erase(it);
        } else {
            ++it;
        }
    }
}

void drop_pending_locked(rac_vad_component* component) {
    while (!component->pending_activity.empty()) {
        ActivityEvent event = std::move(component->pending_activity.front());
        component->pending_activity.pop_front();
        release_registration(event.registration);
    }
    prune_idle_retired_registrations_locked(component);
}

void drop_pending_for_registration_locked(
    rac_vad_component* component,
    const std::shared_ptr<ActivityCallbackRegistration>& registration) {
    if (!registration) {
        return;
    }
    for (auto it = component->pending_activity.begin();
         it != component->pending_activity.end();) {
        if (it->registration == registration) {
            auto dropped = std::move(it->registration);
            it = component->pending_activity.erase(it);
            release_registration(dropped);
        } else {
            ++it;
        }
    }
}

struct ActivityLifetime {
    rac_vad_component* component = nullptr;
    bool accepting = true;
    std::atomic<bool> destroying{false};
    int active_operations = 0;
};

std::mutex& activity_lifetime_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::condition_variable& activity_lifetime_cv() {
    static std::condition_variable cv;
    return cv;
}

std::unordered_map<rac_handle_t, std::shared_ptr<ActivityLifetime>>& activity_lifetimes() {
    static std::unordered_map<rac_handle_t, std::shared_ptr<ActivityLifetime>> lifetimes;
    return lifetimes;
}

bool register_activity_lifetime(rac_handle_t handle, rac_vad_component* component) {
    try {
        auto lifetime = std::make_shared<ActivityLifetime>();
        lifetime->component = component;
        std::lock_guard<std::mutex> lock(activity_lifetime_mutex());
        return activity_lifetimes().emplace(handle, std::move(lifetime)).second;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

std::shared_ptr<ActivityLifetime> close_activity_lifetime(rac_handle_t handle) {
    std::lock_guard<std::mutex> lock(activity_lifetime_mutex());
    auto it = activity_lifetimes().find(handle);
    if (it == activity_lifetimes().end() || !it->second->accepting) {
        return nullptr;
    }
    it->second->accepting = false;
    it->second->destroying.store(true, std::memory_order_release);
    return it->second;
}

void wait_for_activity_operations(const std::shared_ptr<ActivityLifetime>& lifetime) {
    std::unique_lock<std::mutex> lock(activity_lifetime_mutex());
    activity_lifetime_cv().wait(lock, [&] { return lifetime->active_operations == 0; });
}

void remove_activity_lifetime(rac_handle_t handle,
                              const std::shared_ptr<ActivityLifetime>& lifetime) {
    std::lock_guard<std::mutex> lock(activity_lifetime_mutex());
    auto it = activity_lifetimes().find(handle);
    if (it != activity_lifetimes().end() && it->second == lifetime) {
        activity_lifetimes().erase(it);
    }
}

std::atomic<int> g_activity_replace_waiters{0};
std::atomic<int> g_activity_destroy_waiters{0};

struct WaiterCounter {
    explicit WaiterCounter(std::atomic<int>& counter) : counter_(counter) {
        counter_.fetch_add(1, std::memory_order_acq_rel);
    }
    ~WaiterCounter() {
        counter_.fetch_sub(1, std::memory_order_acq_rel);
    }
    std::atomic<int>& counter_;
};

void wait_for_retired_registrations_idle(rac_vad_component* component) {
    while (true) {
        std::shared_ptr<ActivityCallbackRegistration> pending;
        {
            std::lock_guard<std::mutex> lock(component->mtx);
            auto& retired = component->retired_activity_registrations;
            for (auto it = retired.begin(); it != retired.end();) {
                if (registration_is_idle(*it)) {
                    it = retired.erase(it);
                } else {
                    pending = *it;
                    break;
                }
            }
        }
        if (!pending) {
            return;
        }
        WaiterCounter waiting(g_activity_replace_waiters);
        wait_for_registration_idle(pending);
    }
}

void drain_activity(rac_vad_component* component,
                    const std::shared_ptr<ActivityLifetime>& lifetime) {
    if (!component) {
        return;
    }
    std::unique_lock<std::mutex> lock(component->mtx);
    if (component->activity_dispatcher != std::thread::id{}) {
        // Another thread (or an outer call on this thread) is draining; leave
        // queued events for it so delivery stays ordered and non-recursive.
        return;
    }
    if (component->pending_activity.empty()) {
        return;
    }
    if (lifetime && lifetime->destroying.load(std::memory_order_acquire)) {
        drop_pending_locked(component);
        return;
    }
    const ActivityDispatchNode* previous_dispatch = t_activity_dispatch_stack;
    ActivityDispatchNode dispatch_node{component, previous_dispatch};
    t_activity_dispatch_stack = &dispatch_node;
    component->activity_dispatcher = std::this_thread::get_id();
    struct DispatchCleanup {
        rac_vad_component* component;
        std::unique_lock<std::mutex>& lock;
        const ActivityDispatchNode* previous_dispatch;
        ~DispatchCleanup() {
            if (!lock.owns_lock()) {
                try {
                    lock.lock();
                } catch (...) {
                }
            }
            t_activity_dispatch_stack = previous_dispatch;
            if (lock.owns_lock()) {
                component->activity_dispatcher = std::thread::id{};
            }
        }
    } cleanup{component, lock, previous_dispatch};
    while (!component->pending_activity.empty()) {
        if (lifetime && lifetime->destroying.load(std::memory_order_acquire)) {
            drop_pending_locked(component);
            break;
        }
        ActivityEvent event = std::move(component->pending_activity.front());
        component->pending_activity.pop_front();
        component->activity_executing = event.registration;
        lock.unlock();
        try {
            if (event.registration && event.registration->callback) {
                event.registration->callback(event.activity, event.registration->user_data);
            }
        } catch (...) {
            // Activity callbacks use a C ABI; contain exceptions so guard
            // teardown and dispatcher bookkeeping stay intact.
        }
        release_registration(event.registration);
        lock.lock();
        component->activity_executing.reset();
        prune_idle_retired_registrations_locked(component);
    }
}

class ActivityLifetimeGuard {
   public:
    explicit ActivityLifetimeGuard(rac_handle_t handle) {
        if (!handle) {
            return;
        }
        std::lock_guard<std::mutex> lock(activity_lifetime_mutex());
        auto it = activity_lifetimes().find(handle);
        if (it == activity_lifetimes().end() || !it->second->accepting) {
            return;
        }
        lifetime_ = it->second;
        component_ = lifetime_->component;
        ++lifetime_->active_operations;
        operation_node_.component = component_;
        operation_node_.previous = t_component_operation_stack;
        t_component_operation_stack = &operation_node_;
    }
    ~ActivityLifetimeGuard() {
        if (!lifetime_) {
            return;
        }
        t_component_operation_stack = operation_node_.previous;
        std::lock_guard<std::mutex> lock(activity_lifetime_mutex());
        --lifetime_->active_operations;
        activity_lifetime_cv().notify_all();
    }
    ActivityLifetimeGuard(const ActivityLifetimeGuard&) = delete;
    ActivityLifetimeGuard& operator=(const ActivityLifetimeGuard&) = delete;

    explicit operator bool() const { return component_ != nullptr; }
    rac_vad_component* component() const { return component_; }

   protected:
    std::shared_ptr<ActivityLifetime> lifetime_;
    rac_vad_component* component_ = nullptr;
    ComponentOperationNode operation_node_;
};

class ActivityDispatchGuard : public ActivityLifetimeGuard {
   public:
    using ActivityLifetimeGuard::ActivityLifetimeGuard;
    ~ActivityDispatchGuard() {
        if (lifetime_) {
            try {
                drain_activity(component_, lifetime_);
            } catch (...) {
                // Destructors must not propagate callback failures.
            }
        }
    }
};

std::shared_ptr<ActivityCallbackRegistration> make_activity_registration(
    rac_vad_activity_callback_fn callback, void* user_data,
    std::shared_ptr<void> owned_state = nullptr) {
    auto registration = std::make_shared<ActivityCallbackRegistration>();
    registration->callback = callback;
    registration->user_data = user_data;
    registration->owned_state = std::move(owned_state);
    return registration;
}

rac_result_t set_activity_callback_for_component(
    rac_vad_component* component,
    std::shared_ptr<ActivityCallbackRegistration> next) {
    const bool inside_dispatch = activity_dispatch_depth(component) > 0;
    {
        std::lock_guard<std::mutex> lock(component->mtx);
        std::shared_ptr<ActivityCallbackRegistration> previous =
            component->activity_registration;
        try {
            track_retired_registration_locked(component, previous);
        } catch (const std::bad_alloc&) {
            return RAC_ERROR_OUT_OF_MEMORY;
        }
        component->activity_registration = std::move(next);
        if (inside_dispatch) {
            // Waiting for the running callback would deadlock this thread.
            // Drop queued events for every replaced registration so user_data
            // can be released once this callback returns.
            drop_pending_for_registration_locked(component, previous);
            drop_pending_for_registration_locked(component, component->activity_executing);
        }
        prune_idle_retired_registrations_locked(component);
    }
    if (!inside_dispatch) {
        wait_for_retired_registrations_idle(component);
    }
    return RAC_SUCCESS;
}

}  // namespace

namespace rac::vad {

int activity_callback_replace_waiters_for_test() {
    return g_activity_replace_waiters.load(std::memory_order_acquire);
}

int activity_component_destroy_waiters_for_test() {
    return g_activity_destroy_waiters.load(std::memory_order_acquire);
}

}  // namespace rac::vad

/**
 * Internal speech activity callback wrapper.
 * Routes events from energy VAD to the user callback.
 */
static void vad_speech_activity_callback(rac_speech_activity_event_t event, void* user_data) {
    auto* component = reinterpret_cast<rac_vad_component*>(user_data);
    if (!component)
        return;

    // Emit telemetry-only voice-lifecycle event for speech activity, enriched
    // with per-utterance metrics from the accumulator so each transition row
    // reports speech/silence duration, segment count, and sample rate instead
    // of a bare start/end with no data.
#if defined(RAC_HAVE_PROTOBUF)
    {
        const bool started = (event == RAC_SPEECH_ACTIVITY_STARTED);
        const VadMetrics metrics = record_vad_transition(component, started);
        publish_vad_speech_telemetry(started, metrics, component->config.sample_rate,
                                     component->loaded_model_id);
    }
#endif

    // Queue the user callback; component->mtx is held by the caller and the
    // event is dispatched once that lock is released.
    if (component->activity_registration) {
        auto registration = component->activity_registration;
        try {
            ActivityEvent queued{
                event == RAC_SPEECH_ACTIVITY_STARTED ? RAC_SPEECH_STARTED : RAC_SPEECH_ENDED,
                registration};
            component->pending_activity.push_back(std::move(queued));
        } catch (const std::bad_alloc&) {
            return;
        }
        acquire_registration(registration);
    }
}

/**
 * Creates an energy VAD that reports to @p component and is ready to process
 * audio (it starts calibrating). Leaves @p out_vad untouched on failure.
 */
static rac_result_t create_energy_vad(rac_vad_component* component, const rac_vad_config_t& config,
                                      rac_energy_vad_handle_t* out_vad) {
    rac_energy_vad_config_t vad_config = {};
    vad_config.sample_rate = config.sample_rate;
    vad_config.frame_length = config.frame_length;
    vad_config.energy_threshold = config.energy_threshold;

    rac_energy_vad_handle_t vad = nullptr;
    rac_result_t result = rac_energy_vad_create(&vad_config, &vad);
    if (result != RAC_SUCCESS) {
        RAC_LOG_ERROR("VAD.Component", "Failed to create energy VAD service");
        return result;
    }

    result = rac_energy_vad_set_speech_callback(vad, vad_speech_activity_callback, component);
    if (result == RAC_SUCCESS) {
        result = rac_energy_vad_initialize(vad);
    }
    if (result != RAC_SUCCESS) {
        RAC_LOG_ERROR("VAD.Component", "Failed to initialize energy VAD service");
        rac_energy_vad_destroy(vad);
        return result;
    }

    *out_vad = vad;
    return RAC_SUCCESS;
}

static void cleanup_component(rac_vad_component* component) {
    std::lock_guard<std::mutex> lock(component->mtx);

    // Clean up model-loaded VAD service
    if (component->model_service) {
        if (component->model_service->ops && component->model_service->ops->destroy) {
            component->model_service->ops->destroy(component->model_service->impl);
        }
        free(const_cast<char*>(component->model_service->model_id));
        free(component->model_service);
        component->model_service = nullptr;
    }
    component->is_model_loaded = false;
    free(component->loaded_model_id);
    component->loaded_model_id = nullptr;

    // Clean up energy VAD service
    if (component->vad_service) {
        rac_energy_vad_stop(component->vad_service);
        rac_energy_vad_destroy(component->vad_service);
        component->vad_service = nullptr;
    }

    component->is_initialized = false;

    RAC_LOG_INFO("VAD.Component", "VAD component cleaned up");
}

// =============================================================================
// LIFECYCLE API
// =============================================================================

extern "C" rac_result_t rac_vad_component_create(rac_handle_t* out_handle) {
    if (!out_handle) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    rac_vad_component* component = nullptr;
    try {
        component = new rac_vad_component();
    } catch (const std::bad_alloc&) {
        return RAC_ERROR_OUT_OF_MEMORY;
    }

    const rac_handle_t handle = reinterpret_cast<rac_handle_t>(component);
    if (!register_activity_lifetime(handle, component)) {
        delete component;
        return RAC_ERROR_OUT_OF_MEMORY;
    }

    *out_handle = handle;

    RAC_LOG_INFO("VAD.Component", "VAD component created");

    return RAC_SUCCESS;
}

extern "C" rac_result_t rac_vad_component_configure(rac_handle_t handle,
                                                    const rac_vad_config_t* config) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;
    if (!config)
        return RAC_ERROR_INVALID_ARGUMENT;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    // ==========================================================================
    // VALIDATION - Ported from Swift VADConfiguration.swift:62-110
    // ==========================================================================

    // 1. Energy threshold range (Swift lines 64-69)
    if (!is_valid_vad_threshold(config->energy_threshold)) {
        RAC_LOG_ERROR("VAD.Component",
                      "Energy threshold must be between 0 and 1.0. Recommended range: 0.01-0.05");
        return RAC_ERROR_INVALID_PARAMETER;
    }

    // 2. Warning for very low threshold (Swift lines 72-77)
    if (config->energy_threshold < 0.002f) {
        RAC_LOG_WARNING("VAD.Component",
                        "Energy threshold is very low (< 0.002) and may cause false positives");
    }

    // 3. Warning for very high threshold (Swift lines 80-85)
    if (config->energy_threshold > 0.1f) {
        RAC_LOG_WARNING("VAD.Component",
                        "Energy threshold is very high (> 0.1) and may miss speech");
    }

    // 4. Sample rate validation (Swift lines 88-93)
    if (config->sample_rate < 1 || config->sample_rate > 48000) {
        RAC_LOG_ERROR("VAD.Component", "Sample rate must be between 1 and 48000 Hz");
        return RAC_ERROR_INVALID_PARAMETER;
    }

    // 5. Frame length validation (Swift lines 96-101)
    if (config->frame_length <= 0.0f || config->frame_length > 1.0f) {
        RAC_LOG_ERROR("VAD.Component", "Frame length must be between 0 and 1 second");
        return RAC_ERROR_INVALID_PARAMETER;
    }

    // 6. Calibration multiplier validation (Swift lines 104-109)
    // Note: Check if calibration_multiplier exists in config
    // Swift validates calibrationMultiplier >= 1.5 && <= 5.0

    // ==========================================================================

    // A live detector copied its settings at creation, so rebuild it. Build the
    // replacement first: on failure the current detector and config stay in use.
    if (component->is_initialized) {
        rac_energy_vad_handle_t replacement = nullptr;
        const rac_result_t result = create_energy_vad(component, *config, &replacement);
        if (result != RAC_SUCCESS) {
            return result;
        }
        // stop() can emit a final speech-ended event, which reads the sample
        // rate from component->config. Store the new config only after it.
        rac_energy_vad_stop(component->vad_service);
        rac_energy_vad_destroy(component->vad_service);
        component->vad_service = replacement;
    }

    component->config = *config;

    RAC_LOG_INFO("VAD.Component", "VAD component configured");

    return RAC_SUCCESS;
}

extern "C" rac_bool_t rac_vad_component_is_initialized(rac_handle_t handle) {
    if (!handle)
        return RAC_FALSE;

    ActivityLifetimeGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_FALSE;
    auto* component = activity_guard.component();
    return component->is_initialized.load(std::memory_order_acquire) ? RAC_TRUE : RAC_FALSE;
}

extern "C" rac_result_t rac_vad_component_initialize(rac_handle_t handle) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    if (component->is_initialized) {
        // Already initialized
        return RAC_SUCCESS;
    }

    const rac_result_t result =
        create_energy_vad(component, component->config, &component->vad_service);
    if (result != RAC_SUCCESS) {
        return result;
    }

    component->is_initialized = true;

    RAC_LOG_INFO("VAD.Component", "VAD component initialized");

    return RAC_SUCCESS;
}

extern "C" rac_result_t rac_vad_component_cleanup(rac_handle_t handle) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    cleanup_component(activity_guard.component());
    return RAC_SUCCESS;
}

extern "C" void rac_vad_component_destroy(rac_handle_t handle) {
    if (!handle)
        return;

    auto* component = reinterpret_cast<rac_vad_component*>(handle);
    if (activity_dispatch_depth(component) > 0 ||
        component_operation_active_on_this_thread(component)) {
        RAC_LOG_WARNING("VAD.Component",
                        "rac_vad_component_destroy called from a component callback; ignoring");
        return;
    }

    const std::shared_ptr<ActivityLifetime> lifetime = close_activity_lifetime(handle);
    if (!lifetime) {
        return;
    }
    {
        WaiterCounter waiting(g_activity_destroy_waiters);
        wait_for_activity_operations(lifetime);
    }

    std::shared_ptr<ActivityCallbackRegistration> previous;
    {
        std::lock_guard<std::mutex> lock(component->mtx);
        previous = std::move(component->activity_registration);
        component->activity_registration.reset();
        drop_pending_locked(component);
        component->retired_activity_registrations.clear();
    }
    wait_for_registration_idle(previous);

    forget_vad_utterance_state(component);

    // Cleanup first
    cleanup_component(component);

    // Clear the SECOND proto-stream callback registry
    // (g_slots in rac_vad_stream.cpp, set via rac_vad_set_stream_proto_callback)
    // in addition to the activity callback cleared above. Without this, the
    // wire-seq + stale user_data UAF triggers when the handle heap address is
    // reused by a fresh component (rac_vad_component_create).
    rac_vad_stream_component_teardown(handle);
    // Spin-wait for any in-flight
    // dispatch_vad_stream_event() invocation on another thread before freeing
    // the component. Mirrors rac_vlm_component_destroy / rac_llm_component_destroy.
    rac_vad_proto_quiesce();

    // Drop the registry's strong reference to
    // this handle's threshold mutex so the map does not grow unbounded
    // across the lifetime of the process. Concurrent threads still holding
    // shared_ptr copies keep the mutex alive until they release it.
    rac::vad::erase_threshold_mutex(handle);

    remove_activity_lifetime(handle, lifetime);

    RAC_LOG_INFO("VAD.Component", "VAD component destroyed");

    delete component;
}

// =============================================================================
// CALLBACK API
// =============================================================================

extern "C" rac_result_t
rac_vad_component_set_activity_callback(rac_handle_t handle, rac_vad_activity_callback_fn callback,
                                        void* user_data) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    std::shared_ptr<ActivityCallbackRegistration> next;
    if (callback) {
        try {
            next = make_activity_registration(callback, user_data);
        } catch (const std::bad_alloc&) {
            return RAC_ERROR_OUT_OF_MEMORY;
        }
    }
    return set_activity_callback_for_component(activity_guard.component(), std::move(next));
}

extern "C" rac_result_t rac_vad_component_set_audio_callback(rac_handle_t handle,
                                                             rac_vad_audio_callback_fn callback,
                                                             void* user_data) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    component->audio_callback = callback;
    component->audio_user_data = user_data;

    return RAC_SUCCESS;
}

// =============================================================================
// CONTROL API
// =============================================================================

extern "C" rac_result_t rac_vad_component_start(rac_handle_t handle) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    rac_result_t result = RAC_ERROR_NOT_INITIALIZED;
    if (component->is_model_loaded) {
        result = RAC_SUCCESS;
        if (component->model_service && component->model_service->ops &&
            component->model_service->ops->start) {
            result = component->model_service->ops->start(component->model_service->impl);
        }
    } else if (component->is_initialized && component->vad_service) {
        result = rac_energy_vad_start(component->vad_service);
    }

    if (result == RAC_SUCCESS) {
        const bool was_running = component->is_running;
        component->is_running = true;
        if (!was_running) {
#if defined(RAC_HAVE_PROTOBUF)
            runanywhere::v1::VoiceLifecycleEvent voice;
            voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_VAD_STARTED);
            rac::events::publish(runanywhere::v1::SDK_COMPONENT_VAD,
                                 runanywhere::v1::EVENT_CATEGORY_VAD, std::move(voice));
#endif
        }
    }

    return result;
}

extern "C" rac_result_t rac_vad_component_stop(rac_handle_t handle) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    rac_result_t result = RAC_SUCCESS;
    if (component->is_model_loaded) {
        if (component->model_service && component->model_service->ops &&
            component->model_service->ops->stop) {
            result = component->model_service->ops->stop(component->model_service->impl);
        }
    } else if (component->vad_service) {
        result = rac_energy_vad_stop(component->vad_service);
    }

    if (result == RAC_SUCCESS) {
        const bool was_running = component->is_running;
        component->is_running = false;
        if (was_running) {
#if defined(RAC_HAVE_PROTOBUF)
            runanywhere::v1::VoiceLifecycleEvent voice;
            voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_VAD_STOPPED);
            rac::events::publish(runanywhere::v1::SDK_COMPONENT_VAD,
                                 runanywhere::v1::EVENT_CATEGORY_VAD, std::move(voice));
#endif
        }
    }

    return result;
}

extern "C" rac_result_t rac_vad_component_reset(rac_handle_t handle) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    // New session → restart the per-utterance accumulator (segment count etc.).
    forget_vad_utterance_state(component);

    if (component->is_model_loaded) {
        if (component->model_service && component->model_service->ops &&
            component->model_service->ops->reset) {
            return component->model_service->ops->reset(component->model_service->impl);
        }
        return RAC_SUCCESS;
    }
    return component->vad_service ? rac_energy_vad_reset(component->vad_service)
                                  : RAC_ERROR_NOT_INITIALIZED;
}

// =============================================================================
// MODEL LOADING API
// =============================================================================

extern "C" rac_result_t rac_vad_component_load_model(rac_handle_t handle, const char* model_path,
                                                     const char* model_id, const char* model_name) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;
    if (!model_path)
        return RAC_ERROR_INVALID_ARGUMENT;

    (void)model_name;  // Reserved for future use

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    // Clear any prior proto-stream callback
    // registration BEFORE re-creating the internal model service. The
    // load_model path elides destroy → destroy-time clear never fires
    // for handle reuse, so the wire-seq counter in g_slots() would retain its
    // prior value and corrupt the proto stream on the very first detect call
    // after a model switch.
    rac_vad_unset_stream_proto_callback(handle);
    // Drain any in-flight dispatcher bound to the
    // previous model before swapping in the new one so user_data captured by
    // the previous registration can be safely freed.
    rac_vad_proto_quiesce();

    // Unload any previously loaded model
    if (component->model_service) {
        if (component->model_service->ops && component->model_service->ops->destroy) {
            component->model_service->ops->destroy(component->model_service->impl);
        }
        free(const_cast<char*>(component->model_service->model_id));
        free(component->model_service);
        component->model_service = nullptr;
    }
    component->is_model_loaded = false;
    free(component->loaded_model_id);
    component->loaded_model_id = nullptr;

    // Create the model-backed VAD service via the service layer (registry
    // lookup → backend create → "vad.backend.created" telemetry). The component
    // owns lifecycle/selection; the service file owns creation. Mirrors how
    // stt_module.cpp delegates to rac_stt_create.
    rac_vad_service_t* service = nullptr;
    rac_result_t result = rac::vad::create_model_vad_service(model_path, &service);
    if (result != RAC_SUCCESS) {
        return result;
    }

    component->model_service = service;
    component->is_model_loaded = true;
    component->model_threshold = kDefaultModelVadThreshold;
    component->loaded_model_id = model_id ? strdup(model_id) : nullptr;

    // Start the model-based VAD. If start fails, roll back so `is_model_loaded`
    // does not lie about a non-running service.
    if (component->model_service->ops && component->model_service->ops->start) {
        result = component->model_service->ops->start(component->model_service->impl);
        if (result != RAC_SUCCESS) {
            RAC_LOG_ERROR("VAD.Component", "Model VAD start failed: %d — rolling back load",
                          result);
            if (component->model_service->ops->destroy) {
                component->model_service->ops->destroy(component->model_service->impl);
            }
            free(const_cast<char*>(component->model_service->model_id));
            free(component->model_service);
            component->model_service = nullptr;
            component->is_model_loaded = false;
            free(component->loaded_model_id);
            component->loaded_model_id = nullptr;
            return result;
        }
    }

    RAC_LOG_INFO("VAD.Component", "VAD model loaded: %s", model_id ? model_id : "unknown");

    return RAC_SUCCESS;
}

extern "C" rac_bool_t rac_vad_component_is_loaded(rac_handle_t handle) {
    if (!handle)
        return RAC_FALSE;

    ActivityLifetimeGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_FALSE;
    auto* component = activity_guard.component();
    return component->is_model_loaded.load(std::memory_order_acquire) ? RAC_TRUE : RAC_FALSE;
}

extern "C" rac_result_t rac_vad_component_unload(rac_handle_t handle) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    if (!component->model_service) {
        return RAC_SUCCESS;  // Nothing to unload
    }

    if (component->model_service->ops && component->model_service->ops->stop) {
        component->model_service->ops->stop(component->model_service->impl);
    }
    if (component->model_service->ops && component->model_service->ops->destroy) {
        component->model_service->ops->destroy(component->model_service->impl);
    }
    free(const_cast<char*>(component->model_service->model_id));
    free(component->model_service);
    component->model_service = nullptr;
    component->is_model_loaded = false;
    free(component->loaded_model_id);
    component->loaded_model_id = nullptr;

    RAC_LOG_INFO("VAD.Component", "VAD model unloaded, reverted to energy VAD");

    return RAC_SUCCESS;
}

// =============================================================================
// PROCESSING API
// =============================================================================

extern "C" rac_result_t rac_vad_component_process(rac_handle_t handle, const float* samples,
                                                  size_t num_samples, rac_bool_t* out_is_speech) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;
    if (!samples || num_samples == 0)
        return RAC_ERROR_INVALID_ARGUMENT;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    rac_bool_t has_voice = RAC_FALSE;
    rac_result_t result;

    // Dispatch through model service if loaded (e.g., Silero via ONNX)
    if (component->is_model_loaded && component->model_service && component->model_service->ops &&
        component->model_service->ops->process) {
        result = component->model_service->ops->process(component->model_service->impl, samples,
                                                        num_samples, &has_voice);
    } else if (component->is_initialized && component->vad_service) {
        // Fall back to energy-based VAD
        result =
            rac_energy_vad_process_audio(component->vad_service, samples, num_samples, &has_voice);
    } else {
        return RAC_ERROR_NOT_INITIALIZED;
    }

    if (result != RAC_SUCCESS) {
        return result;
    }

    if (out_is_speech) {
        *out_is_speech = has_voice;
    }

    // Route audio to audio callback if set
    if (component->audio_callback && samples) {
        component->audio_callback(samples, num_samples * sizeof(float), component->audio_user_data);
    }

    return RAC_SUCCESS;
}

// =============================================================================
// STATE QUERY API
// =============================================================================

extern "C" rac_bool_t rac_vad_component_is_speech_active(rac_handle_t handle) {
    if (!handle)
        return RAC_FALSE;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_FALSE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    if (component->is_model_loaded) {
        if (component->model_service && component->model_service->ops &&
            component->model_service->ops->is_speech_active) {
            return component->model_service->ops->is_speech_active(component->model_service->impl);
        }
        return RAC_FALSE;
    }

    rac_bool_t is_active = RAC_FALSE;
    if (component->vad_service) {
        rac_energy_vad_is_speech_active(component->vad_service, &is_active);
    }
    return is_active;
}

extern "C" float rac_vad_component_get_energy_threshold(rac_handle_t handle) {
    if (!handle)
        return 0.0f;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return 0.0f;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    if (component->is_model_loaded) {
        return component->model_threshold;
    }

    if (!component->vad_service) {
        return component->config.energy_threshold;
    }

    float threshold = 0.0f;
    rac_energy_vad_get_threshold(component->vad_service, &threshold);
    return threshold;
}

extern "C" rac_result_t rac_vad_component_set_energy_threshold(rac_handle_t handle,
                                                               float threshold) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;

    // Validate before taking the dispatch guard: a raw audio callback already
    // holds component->mtx, and the guard's drain would deadlock on it.
    if (!is_valid_vad_threshold(threshold)) {
        RAC_LOG_ERROR("VAD.Component", "Threshold must be between 0.0 and 1.0");
        return RAC_ERROR_INVALID_PARAMETER;
    }

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();

    std::lock_guard<std::mutex> lock(component->mtx);

    if (!component->is_model_loaded) {
        if (threshold < 0.002f) {
            RAC_LOG_WARNING("VAD.Component",
                            "Threshold is very low (< 0.002) and may cause false positives");
        }
        if (threshold > 0.1f) {
            RAC_LOG_WARNING("VAD.Component", "Threshold is very high (> 0.1) and may miss speech");
        }
    }

    if (component->is_model_loaded) {
        if (component->model_service && component->model_service->ops &&
            component->model_service->ops->set_threshold) {
            const rac_result_t result = component->model_service->ops->set_threshold(
                component->model_service->impl, threshold);
            if (result == RAC_SUCCESS) {
                component->model_threshold = threshold;
            }
            return result;
        }
        return RAC_ERROR_NOT_SUPPORTED;
    }

    if (component->vad_service) {
        const rac_result_t result = rac_energy_vad_set_threshold(component->vad_service, threshold);
        if (result != RAC_SUCCESS) {
            return result;
        }
    }
    component->config.energy_threshold = threshold;
    return RAC_SUCCESS;
}

extern "C" rac_lifecycle_state_t rac_vad_component_get_state(rac_handle_t handle) {
    if (!handle)
        return RAC_LIFECYCLE_STATE_IDLE;

    ActivityLifetimeGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_LIFECYCLE_STATE_IDLE;
    auto* component = activity_guard.component();

    if (component->is_model_loaded.load(std::memory_order_acquire)) {
        return RAC_LIFECYCLE_STATE_LOADED;
    }

    if (component->is_initialized.load(std::memory_order_acquire)) {
        return RAC_LIFECYCLE_STATE_LOADED;
    }

    return RAC_LIFECYCLE_STATE_IDLE;
}

extern "C" rac_result_t rac_vad_component_get_metrics(rac_handle_t handle,
                                                      rac_lifecycle_metrics_t* out_metrics) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;
    if (!out_metrics)
        return RAC_ERROR_INVALID_ARGUMENT;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();

    // VAD doesn't use the standard lifecycle manager, so return basic metrics
    memset(out_metrics, 0, sizeof(rac_lifecycle_metrics_t));

    std::lock_guard<std::mutex> lock(component->mtx);
    if (component->is_initialized) {
        out_metrics->total_loads = 1;
        out_metrics->successful_loads = 1;
    }

    return RAC_SUCCESS;
}

extern "C" rac_result_t rac_vad_component_get_statistics(rac_handle_t handle,
                                                         float* ambient_level_out,
                                                         float* recent_avg_out,
                                                         float* recent_max_out) {
    if (!handle)
        return RAC_ERROR_INVALID_HANDLE;

    // Initialise outputs to safe defaults regardless of code path.
    if (ambient_level_out)
        *ambient_level_out = 0.0f;
    if (recent_avg_out)
        *recent_avg_out = 0.0f;
    if (recent_max_out)
        *recent_max_out = 0.0f;

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard)
        return RAC_ERROR_INVALID_HANDLE;
    auto* component = activity_guard.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    // When a model-based VAD is active we cannot surface energy stats; return
    // zeroes (RAC_SUCCESS) so callers don't need to special-case the path.
    if (component->is_model_loaded || !component->vad_service) {
        return RAC_SUCCESS;
    }

    // Delegate to the energy VAD statistics query.
    rac_energy_vad_stats_t stats = {};
    rac_result_t result = rac_energy_vad_get_statistics(component->vad_service, &stats);
    if (result != RAC_SUCCESS) {
        return result;
    }

    if (ambient_level_out)
        *ambient_level_out = stats.ambient;
    if (recent_avg_out)
        *recent_avg_out = stats.recent_avg;
    if (recent_max_out)
        *recent_max_out = stats.recent_max;

    return RAC_SUCCESS;
}

// =============================================================================
// GENERATED-PROTO C ABI
// =============================================================================

extern "C" rac_result_t rac_vad_component_configure_proto(rac_handle_t handle,
                                                          const uint8_t* config_proto_bytes,
                                                          size_t config_proto_size) {
#if !defined(RAC_HAVE_PROTOBUF)
    (void)handle;
    (void)config_proto_bytes;
    (void)config_proto_size;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    if (!handle) {
        return RAC_ERROR_INVALID_HANDLE;
    }
    if (!proto_bytes_valid(config_proto_bytes, config_proto_size)) {
        return RAC_ERROR_DECODING_ERROR;
    }

    runanywhere::v1::VADConfiguration proto;
    if (!proto.ParseFromArray(proto_parse_data(config_proto_bytes, config_proto_size),
                              static_cast<int>(config_proto_size))) {
        return RAC_ERROR_DECODING_ERROR;
    }

    rac_vad_config_t config = RAC_VAD_CONFIG_DEFAULT;
    config.sample_rate =
        proto.sample_rate() > 0 ? proto.sample_rate() : RAC_VAD_DEFAULT_SAMPLE_RATE;
    config.frame_length = proto.frame_length_ms() > 0
                              ? static_cast<float>(proto.frame_length_ms()) / 1000.0f
                              : RAC_VAD_DEFAULT_FRAME_LENGTH;
    config.energy_threshold =
        proto.has_activation_threshold() ? proto.activation_threshold() : RAC_VAD_DEFAULT_ENERGY_THRESHOLD;
    config.enable_auto_calibration = proto.enable_auto_calibration() ? RAC_TRUE : RAC_FALSE;
    return rac_vad_component_configure(handle, &config);
#endif
}

#if defined(RAC_HAVE_PROTOBUF)
namespace {
rac_result_t decode_vad_samples(const runanywhere::v1::VADAudioSource& audio,
                                std::vector<float>* out, rac_proto_buffer_t* out_error);
}
#endif

extern "C" rac_result_t rac_vad_component_process_proto(rac_handle_t handle,
                                                        const uint8_t* request_proto_bytes,
                                                        size_t request_proto_size,
                                                        rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
#if !defined(RAC_HAVE_PROTOBUF)
    (void)handle;
    (void)request_proto_bytes;
    (void)request_proto_size;
    return rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                      "protobuf support is not available");
#else
    if (!handle) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_ARGUMENT,
                                          "VAD process proto requires a handle");
    }
    if (!proto_bytes_valid(request_proto_bytes, request_proto_size)) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "VADProcessRequest bytes are invalid");
    }
    runanywhere::v1::VADProcessRequest request;
    if (!request.ParseFromArray(proto_parse_data(request_proto_bytes, request_proto_size),
                                static_cast<int>(request_proto_size))) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "failed to parse VADProcessRequest");
    }
    const runanywhere::v1::VADOptions& options = request.options();

    std::vector<float> decoded;
    rac_result_t decode_rc = decode_vad_samples(request.audio(), &decoded, out_result);
    if (decode_rc != RAC_SUCCESS) {
        return decode_rc;
    }
    if (decoded.empty()) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_ARGUMENT,
                                          "VADProcessRequest decoded no samples");
    }
    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_HANDLE,
                                          "VAD handle is invalid");
    }
    const float* samples = decoded.data();
    const size_t num_samples = decoded.size();

    int32_t sample_rate = RAC_VAD_DEFAULT_SAMPLE_RATE;
    float threshold = RAC_VAD_DEFAULT_ENERGY_THRESHOLD;
    {
        auto* component = activity_guard.component();
        std::lock_guard<std::mutex> lock(component->mtx);
        sample_rate = component->config.sample_rate > 0 ? component->config.sample_rate
                                                        : RAC_VAD_DEFAULT_SAMPLE_RATE;
        threshold = component->is_model_loaded ? component->model_threshold
                                               : component->config.energy_threshold;
    }

    const bool has_override = options.has_activation_threshold();

    // Serialize the get→set(override)→process→
    // restore window on the same per-handle mutex used by the streaming
    // proto path (rac_vad_stream.cpp). Without it, two threads on the same
    // VAD handle (one one-shot, one streaming, or two of either) can
    // interleave their set/restore calls and corrupt the persistent
    // energy_threshold. Only acquire the mutex when an override is in
    // effect; the common no-override path stays lock-free.
    rac_bool_t is_speech = RAC_FALSE;
    rac_result_t rc = RAC_SUCCESS;
    if (has_override) {
        auto handle_mutex = rac::vad::get_or_create_threshold_mutex(handle);
        std::lock_guard<std::mutex> threshold_lock(*handle_mutex);
        const float original_threshold = rac_vad_component_get_energy_threshold(handle);
        rc = rac_vad_component_set_energy_threshold(handle, options.activation_threshold());
        if (rc == RAC_SUCCESS) {
            threshold = options.activation_threshold();
            rc = rac_vad_component_process(handle, samples, num_samples, &is_speech);
            const rac_result_t restore_rc =
                rac_vad_component_set_energy_threshold(handle, original_threshold);
            if (rc == RAC_SUCCESS) {
                rc = restore_rc;
            }
        }
    } else {
        rc = rac_vad_component_process(handle, samples, num_samples, &is_speech);
    }
    if (rc != RAC_SUCCESS) {
        publish_vad_pipeline_event(false, 0.0f, 0.0f, 0, rc);
        (void)rac_sdk_event_publish_failure(rc, "VAD processing failed", "vad", "process",
                                            RAC_TRUE);
        return rac_proto_buffer_set_error(out_result, rc, "VAD processing failed");
    }

    const float energy = compute_rms_energy(samples, num_samples);
    const float confidence = threshold > 0.0f ? std::min(1.0f, energy / threshold)
                                              : (is_speech == RAC_TRUE ? 1.0f : 0.0f);
    const int32_t duration_ms = static_cast<int32_t>(
        (static_cast<double>(num_samples) /
         static_cast<double>(sample_rate > 0 ? sample_rate : RAC_VAD_DEFAULT_SAMPLE_RATE)) *
        1000.0);

    runanywhere::v1::VADResult result;
    result.set_is_speech(is_speech == RAC_TRUE);
    result.set_probability(confidence);
    result.set_energy(energy);
    result.set_duration_ms(duration_ms);
    publish_vad_pipeline_event(is_speech == RAC_TRUE, confidence, energy, duration_ms);
    return copy_proto_message(result, out_result);
#endif
}

extern "C" rac_result_t rac_vad_component_get_statistics_proto(rac_handle_t handle,
                                                               rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
#if !defined(RAC_HAVE_PROTOBUF)
    (void)handle;
    return rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                      "protobuf support is not available");
#else
    if (!handle) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_HANDLE,
                                          "VAD handle is required");
    }
    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_HANDLE,
                                          "VAD handle is invalid");
    }

    float ambient = 0.0f;
    float recent_avg = 0.0f;
    float recent_max = 0.0f;
    rac_result_t rc = rac_vad_component_get_statistics(handle, &ambient, &recent_avg, &recent_max);
    if (rc != RAC_SUCCESS) {
        return rac_proto_buffer_set_error(out_result, rc, "VAD statistics query failed");
    }

    runanywhere::v1::VADStatistics stats;
    stats.set_current_energy(recent_avg);
    stats.set_current_threshold(rac_vad_component_get_energy_threshold(handle));
    stats.set_ambient_level(ambient);
    stats.set_recent_avg(recent_avg);
    stats.set_recent_max(recent_max);
    return copy_proto_message(stats, out_result);
#endif
}

extern "C" rac_result_t rac_vad_component_set_activity_proto_callback(
    rac_handle_t handle, rac_vad_proto_stream_event_callback_fn callback, void* user_data) {
#if !defined(RAC_HAVE_PROTOBUF)
    (void)handle;
    (void)callback;
    (void)user_data;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    if (!handle) {
        return RAC_ERROR_INVALID_HANDLE;
    }

    ActivityDispatchGuard activity_guard(handle);
    if (!activity_guard) {
        return RAC_ERROR_INVALID_HANDLE;
    }
    auto* component = activity_guard.component();
    if (!callback) {
        return set_activity_callback_for_component(component, nullptr);
    }

    try {
        auto context = std::make_shared<ProtoActivityContext>();
        context->callback = callback;
        context->user_data = user_data;
        context->request_id = make_vad_request_id(handle);
        auto registration =
            make_activity_registration(proto_activity_trampoline, context.get(), context);
        return set_activity_callback_for_component(component, std::move(registration));
    } catch (const std::bad_alloc&) {
        return RAC_ERROR_OUT_OF_MEMORY;
    }
#endif
}

// =============================================================================
// LIFECYCLE-OWNED GENERATED-PROTO C ABI (formerly VAD slice of
// rac_nonllm_lifecycle_proto_abi.cpp)
//
// Handle-less verbs that resolve the loaded model via the global registry
// (rac::lifecycle::acquire_lifecycle_vad). Verb map: process=generate,
// configure=load.
// =============================================================================

namespace {

#if defined(RAC_HAVE_PROTOBUF)

// Shared anon-ns helpers carried from rac_nonllm_lifecycle_proto_abi.cpp.
// Internal linkage; distinct from the component-section helpers above
// (proto_bytes_valid / proto_parse_data / copy_proto_message). compute_rms_energy
// is NOT re-declared here — the component section above already defines it in
// this same TU's anonymous namespace and it is reused below.

// The lifecycle path's energy-VAD fallback.
//
// The component path is documented as VAD's dual-backend special case: a
// plugin-provided model VAD when one is loaded, and the component-owned energy
// detector when none is. The lifecycle path had only the first half, so
// rac_vad_process_lifecycle_proto failed outright on a device with no VAD model
// while rac_vad_component_process happily detected speech on the same audio.
// Every SDK that migrated its VAD onto the handle-free ABI hit that as
// "Component or service has not been initialized".
//
// One detector per process, created on first use and reconfigured in place, so
// a caller alternating threshold values does not churn allocations. Guarded by
// its own mutex because the lifecycle entry points take no handle and therefore
// carry no other serialization.
std::mutex& fallback_vad_mutex() {
    static std::mutex m;
    return m;
}

std::mutex& lifecycle_threshold_mutex() {
    static std::mutex m;
    return m;
}

// Peek at (nullptr, nullptr) or build/reconfigure. One detector per process.
rac_energy_vad_handle_t fallback_vad_slot(const float* want_threshold,
                                          const int32_t* want_rate) {
    static rac_energy_vad_handle_t handle = nullptr;
    static float configured_threshold = -1.0f;
    static int32_t configured_rate = -1;
    if (want_threshold == nullptr || want_rate == nullptr) {
        return handle;
    }
    const float threshold = *want_threshold;
    const int32_t sample_rate = *want_rate;
    if (handle != nullptr && configured_threshold == threshold && configured_rate == sample_rate) {
        // Already built at these settings. Re-arm rather than rebuild: a
        // rebuild would discard the debounce history the caller is mid-way
        // through, and a detector that was stopped stays stopped otherwise.
        (void)rac_energy_vad_start(handle);
        return handle;
    }
    if (handle != nullptr) {
        rac_energy_vad_destroy(handle);
        handle = nullptr;
    }
    rac_energy_vad_config_t config = RAC_ENERGY_VAD_CONFIG_DEFAULT;
    config.energy_threshold = threshold;
    config.sample_rate = sample_rate;
    if (rac_energy_vad_create(&config, &handle) != RAC_SUCCESS) {
        handle = nullptr;
        return nullptr;
    }
    if (rac_energy_vad_initialize(handle) != RAC_SUCCESS ||
        rac_energy_vad_start(handle) != RAC_SUCCESS) {
        rac_energy_vad_destroy(handle);
        handle = nullptr;
        return nullptr;
    }
    configured_threshold = threshold;
    configured_rate = sample_rate;
    return handle;
}

rac_energy_vad_handle_t fallback_vad(float threshold, int32_t sample_rate) {
    return fallback_vad_slot(&threshold, &sample_rate);
}

// The detector already built by a previous configure/start, or null when none
// exists yet. stop/reset must not mint one just to tear it down, and must not
// mint one at the DEFAULT threshold when configure armed it at another: that
// would rebuild it and throw away the state they were asked to clear.
rac_energy_vad_handle_t fallback_vad_existing() {
    return fallback_vad_slot(nullptr, nullptr);
}

void fallback_vad_stop() {
    std::lock_guard<std::mutex> lock(fallback_vad_mutex());
    rac_energy_vad_handle_t handle = fallback_vad_existing();
    if (handle == nullptr)
        return;
    (void)rac_energy_vad_stop(handle);
    (void)rac_energy_vad_reset(handle);
}

void fallback_vad_reset() {
    std::lock_guard<std::mutex> lock(fallback_vad_mutex());
    rac_energy_vad_handle_t handle = fallback_vad_existing();
    if (handle != nullptr) {
        (void)rac_energy_vad_reset(handle);
    }
}

bool valid_bytes(const uint8_t* bytes, size_t size) {
    return rac::proto::bytes_valid(bytes, size);
}

const void* parse_data(const uint8_t* bytes, size_t size) {
    return rac::proto::parse_bytes(bytes, size);
}

rac_result_t copy_proto(const google::protobuf::MessageLite& message, rac_proto_buffer_t* out) {
    return rac::proto::copy_message(message, out, "failed to serialize proto result");
}

rac_result_t parse_error(rac_proto_buffer_t* out, const char* message) {
    return rac::proto::parse_error(out, message);
}

rac_result_t parse_vad_request(const uint8_t* request_proto_bytes, size_t request_proto_size,
                               runanywhere::v1::VADProcessRequest* out_request,
                               rac_proto_buffer_t* out_error) {
    if (!valid_bytes(request_proto_bytes, request_proto_size)) {
        return parse_error(out_error, "VADProcessRequest bytes are invalid");
    }
    if (!out_request->ParseFromArray(parse_data(request_proto_bytes, request_proto_size),
                                     static_cast<int>(request_proto_size))) {
        return parse_error(out_error, "failed to parse VADProcessRequest");
    }
    if (!out_request->has_audio() || out_request->audio().audio_data().empty()) {
        return rac_proto_buffer_set_error(out_error, RAC_ERROR_INVALID_ARGUMENT,
                                          "VADProcessRequest.audio.audio_data is required");
    }
    if (out_request->audio().channels() > 1) {
        return rac_proto_buffer_set_error(
            out_error, RAC_ERROR_NOT_SUPPORTED,
            "VADProcessRequest multi-channel audio is not supported by the portable lifecycle ABI");
    }
    return RAC_SUCCESS;
}

rac_result_t decode_vad_samples(const runanywhere::v1::VADAudioSource& audio,
                                std::vector<float>* out, rac_proto_buffer_t* out_error) {
    const std::string& bytes = audio.audio_data();
    out->clear();
    switch (audio.encoding()) {
        case runanywhere::v1::AUDIO_ENCODING_PCM_S16_LE: {
            if (bytes.size() % sizeof(int16_t) != 0) {
                return rac_proto_buffer_set_error(out_error, RAC_ERROR_INVALID_ARGUMENT,
                                                  "VAD PCM_S16_LE audio byte length is invalid");
            }
            const size_t count = bytes.size() / sizeof(int16_t);
            out->resize(count);
            const auto* raw = reinterpret_cast<const uint8_t*>(bytes.data());
            for (size_t i = 0; i < count; ++i) {
                const int16_t sample =
                    static_cast<int16_t>(static_cast<uint16_t>(raw[i * 2]) |
                                         (static_cast<uint16_t>(raw[i * 2 + 1]) << 8));
                (*out)[i] = static_cast<float>(sample) / 32768.0f;
            }
            return RAC_SUCCESS;
        }
        case runanywhere::v1::AUDIO_ENCODING_UNSPECIFIED:
        case runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE: {
            if (bytes.size() % sizeof(float) != 0) {
                return rac_proto_buffer_set_error(out_error, RAC_ERROR_INVALID_ARGUMENT,
                                                  "VAD PCM_F32_LE audio byte length is invalid");
            }
            const size_t count = bytes.size() / sizeof(float);
            out->resize(count);
            if (count > 0) {
                std::memcpy(out->data(), bytes.data(), bytes.size());
            }
            return RAC_SUCCESS;
        }
        default:
            return rac_proto_buffer_set_error(out_error, RAC_ERROR_NOT_SUPPORTED,
                                              "VAD audio encoding is not supported");
    }
}

rac_result_t emit_vad_service_state(const rac::lifecycle::LifecycleVadRef& ref, rac_result_t op_rc,
                                    float threshold, int32_t sample_rate, int32_t frame_length_ms,
                                    rac_proto_buffer_t* out_result) {
    runanywhere::v1::VADServiceState state;
    state.set_is_ready(op_rc == RAC_SUCCESS);
    const bool active = (ref.ops != nullptr && ref.ops->is_speech_active != nullptr &&
                         ref.ops->is_speech_active(ref.impl) == RAC_TRUE);
    state.set_is_speech_active(active);
    state.set_activation_threshold(threshold);
    state.set_sample_rate(sample_rate);
    state.set_frame_length_ms(frame_length_ms);
    if (ref.model_id) {
        state.set_current_model(ref.model_id);
    }
    if (op_rc != RAC_SUCCESS) {
        rac::foundation::populate_sdk_error(state.mutable_error(), op_rc);
    }
    return copy_proto(state, out_result);
}

#endif  // RAC_HAVE_PROTOBUF

[[maybe_unused]] rac_result_t feature_unavailable_lifecycle(rac_proto_buffer_t* out) {
    return rac_proto_buffer_set_error(out, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                      "protobuf support is not available");
}

}  // namespace

extern "C" {

rac_result_t rac_vad_process_lifecycle_proto(const uint8_t* request_proto_bytes,
                                             size_t request_proto_size,
                                             rac_proto_buffer_t* out_result) {
    if (!out_result)
        return RAC_ERROR_NULL_POINTER;
#if !defined(RAC_HAVE_PROTOBUF)
    (void)request_proto_bytes;
    (void)request_proto_size;
    return feature_unavailable_lifecycle(out_result);
#else
    runanywhere::v1::VADProcessRequest request;
    rac_result_t rc =
        parse_vad_request(request_proto_bytes, request_proto_size, &request, out_result);
    if (rc != RAC_SUCCESS)
        return rc;

    std::vector<float> samples;
    rc = decode_vad_samples(request.audio(), &samples, out_result);
    if (rc != RAC_SUCCESS)
        return rc;
    if (samples.empty()) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_ARGUMENT,
                                          "VADProcessRequest decoded no samples");
    }

    float threshold = RAC_VAD_DEFAULT_ENERGY_THRESHOLD;
    if (request.has_options() && request.options().has_activation_threshold()) {
        threshold = request.options().activation_threshold();
        if (!is_valid_vad_threshold(threshold)) {
            return rac_proto_buffer_set_error(
                out_result, RAC_ERROR_INVALID_PARAMETER,
                "VADOptions.activation_threshold must be between 0.0 and 1.0");
        }
    }
    const int32_t sample_rate = request.audio().sample_rate() > 0 ? request.audio().sample_rate()
                                                                  : RAC_VAD_DEFAULT_SAMPLE_RATE;

    rac::lifecycle::LifecycleVadRef ref;
    const bool have_model = rac::lifecycle::acquire_lifecycle_vad(&ref) == RAC_SUCCESS;
    rac_bool_t is_speech = RAC_FALSE;

    if (have_model) {
        std::unique_lock<std::mutex> threshold_lock;
        if (request.has_options() && request.options().has_activation_threshold()) {
            threshold_lock = std::unique_lock<std::mutex>(lifecycle_threshold_mutex());
            if (!ref.ops->set_threshold) {
                rac::lifecycle::release_lifecycle_vad(&ref);
                return rac_proto_buffer_set_error(
                    out_result, RAC_ERROR_NOT_SUPPORTED,
                    "VAD backend cannot apply activation_threshold");
            }
            rc = ref.ops->set_threshold(ref.impl, threshold);
            if (rc != RAC_SUCCESS) {
                publish_vad_pipeline_event(false, 0.0f, 0.0f, 0, rc);
                rac::lifecycle::release_lifecycle_vad(&ref);
                return rac_proto_buffer_set_error(out_result, rc, rac_error_message(rc));
            }
        }
        if (!ref.ops->process) {
            rac::lifecycle::release_lifecycle_vad(&ref);
            return rac_proto_buffer_set_error(out_result, RAC_ERROR_NOT_SUPPORTED,
                                              "VAD backend does not implement process");
        }
        rc = ref.ops->process(ref.impl, samples.data(), samples.size(), &is_speech);
        if (rc != RAC_SUCCESS) {
            // Record the failure to telemetry — the handle-less path otherwise
            // dropped failures silently (publish_vad_pipeline_event marks the
            // event EVENT_CATEGORY_FAILURE with the error code/message).
            publish_vad_pipeline_event(false, 0.0f, 0.0f, 0, rc);
            rac::lifecycle::release_lifecycle_vad(&ref);
            return rac_proto_buffer_set_error(out_result, rc, rac_error_message(rc));
        }
    } else {
        // No VAD model loaded: fall back to the built-in energy detector, which
        // is what the component path does. See fallback_vad above.
        std::lock_guard<std::mutex> lock(fallback_vad_mutex());
        rac_energy_vad_handle_t energy = fallback_vad(threshold, sample_rate);
        if (energy == nullptr) {
            return rac_proto_buffer_set_error(out_result, RAC_ERROR_NOT_INITIALIZED,
                                              "no VAD model is loaded and the built-in "
                                              "energy detector could not be created");
        }
        rc = rac_energy_vad_process_audio(energy, samples.data(), samples.size(), &is_speech);
        if (rc != RAC_SUCCESS) {
            publish_vad_pipeline_event(false, 0.0f, 0.0f, 0, rc);
            return rac_proto_buffer_set_error(out_result, rc, rac_error_message(rc));
        }
    }

    const float energy = compute_rms_energy(samples.data(), samples.size());
    runanywhere::v1::VADResult result;
    result.set_is_speech(is_speech == RAC_TRUE);
    result.set_energy(energy);
    result.set_probability(threshold > 0.0f ? std::min(1.0f, energy / threshold)
                                            : (is_speech == RAC_TRUE ? 1.0f : 0.0f));
    int32_t duration_ms = static_cast<int32_t>(
        (static_cast<double>(samples.size()) / static_cast<double>(sample_rate)) * 1000.0);
    if (!samples.empty() && duration_ms == 0) {
        duration_ms = 1;
    }
    result.set_duration_ms(duration_ms);
    result.set_timestamp_ms(rac_get_current_time_ms());

    // Emit telemetry for the standalone (handle-less) path: a per-frame VAD
    // event for the in-app event stream + edge-detected speech-activity rows
    // (started/ended with speech/silence duration + segment count). Without
    // this, standalone VAD via processLifecycle never reached telemetry.
    emit_lifecycle_vad_telemetry(is_speech == RAC_TRUE, sample_rate, result.probability(), energy,
                                 duration_ms, have_model ? ref.model_id : nullptr);

    rc = copy_proto(result, out_result);
    if (have_model) {
        rac::lifecycle::release_lifecycle_vad(&ref);
    }
    return rc;
#endif
}

// ---------------------------------------------------------------------------
// VAD lifecycle configure / start / stop / reset ABIs (FLT-12)
// ---------------------------------------------------------------------------

rac_result_t rac_vad_configure_lifecycle_proto(const uint8_t* request_proto_bytes,
                                               size_t request_proto_size,
                                               rac_proto_buffer_t* out_result) {
    if (!out_result)
        return RAC_ERROR_NULL_POINTER;
#if !defined(RAC_HAVE_PROTOBUF)
    (void)request_proto_bytes;
    (void)request_proto_size;
    return feature_unavailable_lifecycle(out_result);
#else
    if (!valid_bytes(request_proto_bytes, request_proto_size)) {
        return parse_error(out_result, "VADConfiguration bytes are invalid");
    }
    runanywhere::v1::VADConfiguration proto;
    if (!proto.ParseFromArray(parse_data(request_proto_bytes, request_proto_size),
                              static_cast<int>(request_proto_size))) {
        return parse_error(out_result, "failed to parse VADConfiguration");
    }

    const int32_t sample_rate =
        proto.sample_rate() > 0 ? proto.sample_rate() : RAC_VAD_DEFAULT_SAMPLE_RATE;
    const int32_t frame_length_ms =
        proto.frame_length_ms() > 0 ? proto.frame_length_ms()
                                    : static_cast<int32_t>(RAC_VAD_DEFAULT_FRAME_LENGTH * 1000.0f);
    const float threshold =
        proto.has_activation_threshold() ? proto.activation_threshold() : RAC_VAD_DEFAULT_ENERGY_THRESHOLD;
    if (!is_valid_vad_threshold(threshold)) {
        return rac_proto_buffer_set_error(
            out_result, RAC_ERROR_INVALID_PARAMETER,
            "VADConfiguration.activation_threshold must be between 0.0 and 1.0");
    }

    rac::lifecycle::LifecycleVadRef ref;
    const bool have_model = rac::lifecycle::acquire_lifecycle_vad(&ref) == RAC_SUCCESS;
    rac_result_t op_rc = RAC_SUCCESS;
    if (have_model) {
        if (ref.ops && ref.ops->set_threshold) {
            op_rc = ref.ops->set_threshold(ref.impl, threshold);
        }
    } else {
        // Configuring with no model loaded arms the built-in energy detector at
        // the requested threshold, matching the component path.
        std::lock_guard<std::mutex> lock(fallback_vad_mutex());
        if (fallback_vad(threshold, sample_rate) == nullptr) {
            op_rc = RAC_ERROR_NOT_INITIALIZED;
        }
    }

    rac_result_t rc =
        emit_vad_service_state(ref, op_rc, threshold, sample_rate, frame_length_ms, out_result);
    if (have_model) {
        rac::lifecycle::release_lifecycle_vad(&ref);
    }
    return rc == RAC_SUCCESS ? op_rc : rc;
#endif
}

rac_result_t rac_vad_start_lifecycle_proto(rac_proto_buffer_t* out_result) {
    if (!out_result)
        return RAC_ERROR_NULL_POINTER;
#if !defined(RAC_HAVE_PROTOBUF)
    return feature_unavailable_lifecycle(out_result);
#else
    rac::lifecycle::LifecycleVadRef ref;
    const bool have_model = rac::lifecycle::acquire_lifecycle_vad(&ref) == RAC_SUCCESS;

    rac_result_t op_rc = RAC_SUCCESS;
    if (have_model) {
        if (ref.ops && ref.ops->start) {
            op_rc = ref.ops->start(ref.impl);
        }
    } else {
        // No model: drive the built-in energy detector, the same one
        // rac_vad_process_lifecycle_proto falls back to.
        std::lock_guard<std::mutex> lock(fallback_vad_mutex());
        if (fallback_vad(RAC_VAD_DEFAULT_ENERGY_THRESHOLD, RAC_VAD_DEFAULT_SAMPLE_RATE) ==
            nullptr) {
            op_rc = RAC_ERROR_NOT_INITIALIZED;
        }
    }
    if (op_rc == RAC_SUCCESS) {
        // The lifecycle-proto start path (Android/JNI bridge) drives ref.ops->start
        // directly and never goes through rac_vad_component_start, so without this
        // the VAD session emits no VAD_STARTED telemetry row.
        runanywhere::v1::VoiceLifecycleEvent voice;
        voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_VAD_STARTED);
        rac::events::publish(runanywhere::v1::SDK_COMPONENT_VAD,
                             runanywhere::v1::EVENT_CATEGORY_VAD, std::move(voice));
    }

    const rac_result_t rc = emit_vad_service_state(
        ref, op_rc, RAC_VAD_DEFAULT_ENERGY_THRESHOLD, RAC_VAD_DEFAULT_SAMPLE_RATE,
        static_cast<int32_t>(RAC_VAD_DEFAULT_FRAME_LENGTH * 1000.0f), out_result);
    if (have_model) {
        rac::lifecycle::release_lifecycle_vad(&ref);
    }
    return rc == RAC_SUCCESS ? op_rc : rc;
#endif
}

rac_result_t rac_vad_stop_lifecycle_proto(rac_proto_buffer_t* out_result) {
    if (!out_result)
        return RAC_ERROR_NULL_POINTER;
#if !defined(RAC_HAVE_PROTOBUF)
    return feature_unavailable_lifecycle(out_result);
#else
    rac::lifecycle::LifecycleVadRef ref;
    const bool have_model = rac::lifecycle::acquire_lifecycle_vad(&ref) == RAC_SUCCESS;

    rac_result_t op_rc = RAC_SUCCESS;
    if (have_model) {
        if (ref.ops && ref.ops->stop) {
            op_rc = ref.ops->stop(ref.impl);
        }
    } else {
        // No model: drive the built-in energy detector, the same one
        // rac_vad_process_lifecycle_proto falls back to.
        fallback_vad_stop();
    }
    if (op_rc == RAC_SUCCESS) {
        // Mirror rac_vad_start_lifecycle_proto: the lifecycle path bypasses
        // rac_vad_component_stop, so emit the paired VAD_STOPPED telemetry here.
        runanywhere::v1::VoiceLifecycleEvent voice;
        voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_VAD_STOPPED);
        rac::events::publish(runanywhere::v1::SDK_COMPONENT_VAD,
                             runanywhere::v1::EVENT_CATEGORY_VAD, std::move(voice));
    }

    const rac_result_t rc = emit_vad_service_state(
        ref, op_rc, RAC_VAD_DEFAULT_ENERGY_THRESHOLD, RAC_VAD_DEFAULT_SAMPLE_RATE,
        static_cast<int32_t>(RAC_VAD_DEFAULT_FRAME_LENGTH * 1000.0f), out_result);
    if (have_model) {
        rac::lifecycle::release_lifecycle_vad(&ref);
    }
    return rc == RAC_SUCCESS ? op_rc : rc;
#endif
}

rac_result_t rac_vad_reset_lifecycle_proto(rac_proto_buffer_t* out_result) {
    if (!out_result)
        return RAC_ERROR_NULL_POINTER;
#if !defined(RAC_HAVE_PROTOBUF)
    return feature_unavailable_lifecycle(out_result);
#else
    // Close any utterance still open at stop (no trailing silence frame), then
    // restart the lifecycle accumulator so durations don't bleed across sessions.
    flush_lifecycle_vad_end();
    forget_vad_utterance_state(lifecycle_vad_key());

    rac::lifecycle::LifecycleVadRef ref;
    const bool have_model = rac::lifecycle::acquire_lifecycle_vad(&ref) == RAC_SUCCESS;

    rac_result_t op_rc = RAC_SUCCESS;
    if (have_model) {
        if (ref.ops && ref.ops->reset) {
            op_rc = ref.ops->reset(ref.impl);
        }
    } else {
        // No model: drive the built-in energy detector, the same one
        // rac_vad_process_lifecycle_proto falls back to.
        fallback_vad_reset();
    }

    const rac_result_t rc = emit_vad_service_state(
        ref, op_rc, RAC_VAD_DEFAULT_ENERGY_THRESHOLD, RAC_VAD_DEFAULT_SAMPLE_RATE,
        static_cast<int32_t>(RAC_VAD_DEFAULT_FRAME_LENGTH * 1000.0f), out_result);
    if (have_model) {
        rac::lifecycle::release_lifecycle_vad(&ref);
    }
    return rc == RAC_SUCCESS ? op_rc : rc;
#endif
}

}  // extern "C"

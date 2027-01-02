/**
 * @file stt_module.cpp
 * @brief Unified STT feature module.
 *
 * W4 component unification: merges the former stt_component.cpp (handle-based
 * component path + the *_component_*_proto verbs) with STT's slice of
 * rac_nonllm_lifecycle_proto_abi.cpp (the handle-less
 * rac_stt_transcribe_lifecycle_proto / _stream verbs) into one TU.
 *
 * The component section is a direct translation of Swift's STTCapability.swift;
 * do NOT add features not present in the Swift code.
 */

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "features/common/rac_component_lifecycle_internal.h"
#include "features/rac_nonllm_lifecycle_bridge.h"
#include "features/stt/rac_stt_stream_internal.h"
#include "features/stt/stt_transcript_text.h"
#include "rac/core/capabilities/rac_lifecycle.h"
#include "rac/core/rac_audio_utils.h"
#include "rac/core/rac_core.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_platform_adapter.h"
#include "rac/core/rac_structured_error.h"
#include "rac/core/rac_types.h"
#include "rac/features/stt/rac_stt_component.h"
#include "rac/features/stt/rac_stt_proto_adapters.h"
#include "rac/features/stt/rac_stt_service.h"
#include "rac/features/stt/rac_stt_stream.h"
#include "rac/foundation/rac_proto_adapters.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "sdk_events.pb.h"
#include "stt_options.pb.h"

#include "foundation/rac_proto_marshal_internal.h"
#include "infrastructure/events/sdk_event_publish.h"
#endif

// =============================================================================
// INTERNAL STRUCTURES
// =============================================================================

/**
 * Internal STT component state.
 * Mirrors Swift's STTCapability actor state.
 */
struct rac_stt_component {
    /** Lifecycle manager handle */
    rac_handle_t lifecycle;

    /** Current configuration */
    rac_stt_config_t config;

    /** Default transcription options based on config */
    rac_stt_options_t default_options;

    /** Mutex for thread safety */
    std::mutex mtx;

    /** Resolved inference framework (determined by service registry at load time) */
    rac_inference_framework_t actual_framework;

    rac_stt_component() : lifecycle(nullptr), actual_framework(RAC_FRAMEWORK_UNKNOWN) {
        // Initialize with defaults - matches rac_stt_types.h rac_stt_config_t
        config = RAC_STT_CONFIG_DEFAULT;

        default_options = RAC_STT_OPTIONS_DEFAULT;
    }
};

// =============================================================================
// HELPER FUNCTIONS
// =============================================================================

/**
 * Generate a unique ID for transcription tracking.
 */
static std::string generate_unique_id() {
    static thread_local std::mt19937 gen(std::random_device{}());
    std::uniform_int_distribution<uint32_t> dis;
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "trans_%08x%08x", dis(gen), dis(gen));
    return {buffer};
}

/**
 * Count words in text.
 */
static int32_t count_words(const char* text) {
    if (!text)
        return 0;
    int32_t count = 0;
    bool in_word = false;
    while (*text != '\0') {
        if (*text == ' ' || *text == '\t' || *text == '\n') {
            in_word = false;
        } else if (!in_word) {
            in_word = true;
            count++;
        }
        text++;
    }
    return count;
}

namespace {

// Every public component entry point takes a lease from this registry before
// dereferencing its opaque handle. Destroy closes admission, waits for leases
// that were already admitted, then removes the entry before freeing the raw
// component. This makes a destroy racing any public component operation safe,
// not only the proto-stream paths coordinated by rac_stt_stream.cpp.
struct ComponentLifetimeEntry {
    rac_stt_component* component = nullptr;
    size_t active_operations = 0;
    bool accepting_operations = true;
};

std::mutex& component_lifetime_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::condition_variable& component_lifetime_cv() {
    static std::condition_variable cv;
    return cv;
}

std::unordered_map<rac_handle_t, std::shared_ptr<ComponentLifetimeEntry>>&
component_lifetime_registry() {
    static std::unordered_map<rac_handle_t, std::shared_ptr<ComponentLifetimeEntry>> registry;
    return registry;
}

rac::stt::ComponentAdmissionClosedTestHook& component_admission_closed_test_hook() {
    static rac::stt::ComponentAdmissionClosedTestHook hook = nullptr;
    return hook;
}

void*& component_admission_closed_test_user_data() {
    static void* user_data = nullptr;
    return user_data;
}

rac::stt::ComponentLifecycleGateTestHook& component_lifecycle_gate_test_hook() {
    static rac::stt::ComponentLifecycleGateTestHook hook = nullptr;
    return hook;
}

void*& component_lifecycle_gate_test_user_data() {
    static void* user_data = nullptr;
    return user_data;
}

struct ComponentOperationFrame {
    rac_handle_t handle = nullptr;
    ComponentOperationFrame* previous = nullptr;
};

thread_local ComponentOperationFrame* g_component_operation_frame = nullptr;

struct ComponentTeardownFrame {
    rac_handle_t handle = nullptr;
    ComponentTeardownFrame* previous = nullptr;
};

thread_local ComponentTeardownFrame* g_component_teardown_frame = nullptr;

bool current_thread_has_component_operation(rac_handle_t handle) {
    for (ComponentOperationFrame* frame = g_component_operation_frame; frame != nullptr;
         frame = frame->previous) {
        if (frame->handle == handle) {
            return true;
        }
    }
    return false;
}

bool current_thread_owns_component_teardown(rac_handle_t handle) {
    for (ComponentTeardownFrame* frame = g_component_teardown_frame; frame != nullptr;
         frame = frame->previous) {
        if (frame->handle == handle) {
            return true;
        }
    }
    return false;
}

class ComponentTeardownScope {
   public:
    explicit ComponentTeardownScope(rac_handle_t handle) {
        frame_.handle = handle;
        frame_.previous = g_component_teardown_frame;
        g_component_teardown_frame = &frame_;
    }

    ~ComponentTeardownScope() { g_component_teardown_frame = frame_.previous; }

    ComponentTeardownScope(const ComponentTeardownScope&) = delete;
    ComponentTeardownScope& operator=(const ComponentTeardownScope&) = delete;

   private:
    ComponentTeardownFrame frame_;
};

bool register_component_lifetime(rac_handle_t handle, rac_stt_component* component) {
    try {
        auto entry = std::make_shared<ComponentLifetimeEntry>();
        entry->component = component;
        std::lock_guard<std::mutex> lock(component_lifetime_mutex());
        component_lifetime_registry()[handle] = std::move(entry);
        return true;
    } catch (...) {
        return false;
    }
}

class ComponentOperationLease {
   public:
    explicit ComponentOperationLease(rac_handle_t handle) : handle_(handle) {
        if (!handle) {
            return;
        }
        std::lock_guard<std::mutex> lock(component_lifetime_mutex());
        const auto it = component_lifetime_registry().find(handle);
        if (it == component_lifetime_registry().end() ||
            (!it->second->accepting_operations && !current_thread_has_component_operation(handle) &&
             !current_thread_owns_component_teardown(handle))) {
            return;
        }
        entry_ = it->second;
        ++entry_->active_operations;
        frame_.handle = handle_;
        frame_.previous = g_component_operation_frame;
        g_component_operation_frame = &frame_;
    }

    ~ComponentOperationLease() {
        if (!entry_) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(component_lifetime_mutex());
            if (entry_->active_operations > 0) {
                --entry_->active_operations;
            }
            g_component_operation_frame = frame_.previous;
        }
        component_lifetime_cv().notify_all();
    }

    explicit operator bool() const { return entry_ != nullptr; }
    rac_stt_component* component() const { return entry_ ? entry_->component : nullptr; }

    ComponentOperationLease(const ComponentOperationLease&) = delete;
    ComponentOperationLease& operator=(const ComponentOperationLease&) = delete;

   private:
    rac_handle_t handle_ = nullptr;
    std::shared_ptr<ComponentLifetimeEntry> entry_;
    ComponentOperationFrame frame_;
};

std::shared_ptr<ComponentLifetimeEntry> close_component_admission(rac_handle_t handle) {
    std::unique_lock<std::mutex> lock(component_lifetime_mutex());
    const auto it = component_lifetime_registry().find(handle);
    if (it == component_lifetime_registry().end() || !it->second->accepting_operations) {
        return nullptr;
    }
    const std::shared_ptr<ComponentLifetimeEntry> entry = it->second;
    entry->accepting_operations = false;
    const auto admission_hook = component_admission_closed_test_hook();
    void* const admission_hook_user_data = component_admission_closed_test_user_data();
    lock.unlock();
    if (admission_hook) {
        admission_hook(handle, admission_hook_user_data);
    }
    return entry;
}

void reopen_component_admission(rac_handle_t handle,
                                const std::shared_ptr<ComponentLifetimeEntry>& entry) {
    std::lock_guard<std::mutex> lock(component_lifetime_mutex());
    const auto it = component_lifetime_registry().find(handle);
    if (it != component_lifetime_registry().end() && it->second == entry) {
        entry->accepting_operations = true;
    }
}

void wait_for_component_operations(const std::shared_ptr<ComponentLifetimeEntry>& entry) {
    std::unique_lock<std::mutex> lock(component_lifetime_mutex());
    component_lifetime_cv().wait(lock, [&] { return entry->active_operations == 0; });
}

rac_stt_component* remove_component_lifetime(rac_handle_t handle,
                                             const std::shared_ptr<ComponentLifetimeEntry>& entry) {
    std::lock_guard<std::mutex> lock(component_lifetime_mutex());
    const auto it = component_lifetime_registry().find(handle);
    if (it == component_lifetime_registry().end() || it->second != entry ||
        entry->active_operations != 0) {
        return nullptr;
    }
    rac_stt_component* component = entry->component;
    component_lifetime_registry().erase(it);
    return component;
}

class StreamTeardownGuard {
   public:
    explicit StreamTeardownGuard(rac_handle_t handle) : handle_(handle) {
        rac::stt::ComponentLifecycleGateTestHook hook = nullptr;
        void* hook_user_data = nullptr;
        {
            std::lock_guard<std::mutex> lock(component_lifetime_mutex());
            hook = component_lifecycle_gate_test_hook();
            hook_user_data = component_lifecycle_gate_test_user_data();
        }
        if (hook) {
            hook(handle, hook_user_data);
        }
        result_ = rac::stt::begin_stream_component_teardown(handle);
    }

    ~StreamTeardownGuard() {
        if (result_ == RAC_SUCCESS) {
            rac::stt::end_stream_component_teardown(handle_);
        }
    }

    rac_result_t result() const { return result_; }

    StreamTeardownGuard(const StreamTeardownGuard&) = delete;
    StreamTeardownGuard& operator=(const StreamTeardownGuard&) = delete;

   private:
    rac_handle_t handle_;
    rac_result_t result_ = RAC_ERROR_INTERNAL;
};

#if defined(RAC_HAVE_PROTOBUF)

bool proto_bytes_valid(const uint8_t* bytes, size_t size) {
    return rac::proto::bytes_valid(bytes, size);
}

const void* proto_parse_data(const uint8_t* bytes, size_t size) {
    return rac::proto::parse_bytes(bytes, size);
}

rac_result_t copy_proto_message(const google::protobuf::MessageLite& message,
                                rac_proto_buffer_t* out) {
    return rac::proto::copy_message(message, out, "failed to serialize STT proto result");
}

// Language is one BCP-47 string on the wire: unset/empty = auto-detect.
// `storage` must outlive `options` — the C struct points into it.
rac_stt_options_t options_from_proto(const runanywhere::v1::STTOptions& proto,
                                     const rac_stt_options_t& defaults, std::string& storage) {
    rac_stt_options_t options = defaults;
    if (proto.has_language() && !proto.language().empty() && proto.language() != "auto") {
        storage = proto.language();
        options.language = storage.c_str();
        options.detect_language = RAC_FALSE;
    } else {
        options.language = nullptr;
        options.detect_language = RAC_TRUE;
    }
    options.enable_punctuation = proto.enable_punctuation() ? RAC_TRUE : RAC_FALSE;
    options.enable_diarization = proto.diarize() ? RAC_TRUE : RAC_FALSE;
    options.max_speakers = proto.has_speakers_expected() ? proto.speakers_expected() : 0;
    options.enable_timestamps = proto.enable_word_timestamps() ? RAC_TRUE : RAC_FALSE;
    return options;
}

int64_t estimate_audio_length_ms(size_t audio_size, int32_t sample_rate) {
    const int32_t rate = sample_rate > 0 ? sample_rate : RAC_STT_DEFAULT_SAMPLE_RATE;
    return static_cast<int64_t>(
        (static_cast<double>(audio_size) / static_cast<double>(RAC_STT_BYTES_PER_SAMPLE) /
         static_cast<double>(rate)) *
        1000.0);
}

void fill_stt_output(const rac_stt_result_t& result, const rac_stt_options_t& options,
                     size_t audio_size, const char* model_id, runanywhere::v1::STTOutput* out) {
    if (result.text) {
        // An engine's own no-speech marker is not a transcription; publishing it
        // as one made every SDK render "[ Silence ]" / "(wind)" in the same
        // typography as real speech. Empty is what lets each app show the
        // honest empty state it already has.
        out->set_text(rac::stt::transcript_for_display(result.text));
    }
    if (result.detected_language && result.detected_language[0] != '\0') {
        out->set_language(result.detected_language);
    } else if (options.language && options.language[0] != '\0') {
        out->set_language(options.language);
    }
    out->set_confidence(result.confidence);
    for (size_t i = 0; i < result.num_words; ++i) {
        auto* word = out->add_words();
        if (result.words[i].text) {
            word->set_word(result.words[i].text);
        }
        word->set_start_ms(result.words[i].start_ms);
        word->set_end_ms(result.words[i].end_ms);
        word->set_confidence(result.words[i].confidence);
    }

    auto* metadata = out->mutable_metadata();
    if (model_id) {
        metadata->set_model_id(model_id);
    }
    metadata->set_processing_time_ms(result.processing_time_ms);
    // Audio length lives on STTOutput.duration_ms now (TranscriptionMetadata's
    // copy was deleted as a duplicate).
    out->set_duration_ms(estimate_audio_length_ms(audio_size, options.sample_rate));
}

int64_t current_time_us() {
    return rac_get_current_time_ms() * 1000;
}

bool validate_stt_stream_event(const runanywhere::v1::STTStreamEvent& event) {
    if (event.timestamp_us() <= 0 || event.request_id().empty()) {
        return false;
    }

    switch (event.kind()) {
        case runanywhere::v1::STT_STREAM_EVENT_KIND_STARTED:
        case runanywhere::v1::STT_STREAM_EVENT_KIND_ENDPOINT:
            return true;
        case runanywhere::v1::STT_STREAM_EVENT_KIND_PARTIAL:
            return event.has_partial() && !event.partial().is_final();
        case runanywhere::v1::STT_STREAM_EVENT_KIND_FINAL:
            return (event.has_partial() && event.partial().is_final()) || event.has_final_output();
        case runanywhere::v1::STT_STREAM_EVENT_KIND_ERROR:
            return event.has_error();
        default:
            return false;
    }
}

// All raw recordings reach engines as mono PCM16. Convert float samples and
// downmix interleaved channels at this boundary, before dispatch or duration
// estimation. Encoded containers are decoded by the existing engine path.
rac_result_t normalize_stt_audio(runanywhere::v1::STTAudioSource* audio) {
    if (audio->encoding() == runanywhere::v1::AUDIO_ENCODING_CONTAINER) {
        return RAC_SUCCESS;
    }
    if (audio->channels() < 0) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    const bool is_float = audio->encoding() == runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE;
    const auto format = audio->audio_format();
    if (!is_float && format != runanywhere::v1::AUDIO_FORMAT_UNSPECIFIED &&
        format != runanywhere::v1::AUDIO_FORMAT_PCM &&
        format != runanywhere::v1::AUDIO_FORMAT_PCM_S16LE) {
        return RAC_SUCCESS;
    }
    const size_t channels = audio->channels() > 0 ? static_cast<size_t>(audio->channels()) : 1;
    const size_t sample_width = is_float ? sizeof(float) : sizeof(int16_t);
    const std::string& bytes = audio->audio_data();
    const size_t samples = bytes.size() / sample_width;
    if (bytes.size() % sample_width != 0 || samples % channels != 0) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (!is_float && channels == 1) {
        return RAC_SUCCESS;
    }

    const size_t frames = samples / channels;
    try {
        std::vector<int16_t> pcm16(frames);
        if (is_float) {
            std::vector<float> mono(frames);
            if (channels == 1) {
                std::memcpy(mono.data(), bytes.data(), bytes.size());
            } else {
                for (size_t frame = 0; frame < frames; ++frame) {
                    double sum = 0.0;
                    for (size_t channel = 0; channel < channels; ++channel) {
                        float sample;
                        const size_t offset = (frame * channels + channel) * sizeof(sample);
                        std::memcpy(&sample, bytes.data() + offset, sizeof(sample));
                        sum += sample;
                    }
                    mono[frame] = static_cast<float>(sum / static_cast<double>(channels));
                }
            }
            const rac_result_t rc =
                rac_audio_float32_to_pcm16(mono.data(), mono.size(), pcm16.data());
            if (rc != RAC_SUCCESS) {
                return rc;
            }
        } else {
            for (size_t frame = 0; frame < frames; ++frame) {
                int64_t sum = 0;
                for (size_t channel = 0; channel < channels; ++channel) {
                    int16_t sample;
                    const size_t offset = (frame * channels + channel) * sizeof(sample);
                    std::memcpy(&sample, bytes.data() + offset, sizeof(sample));
                    sum += sample;
                }
                pcm16[frame] = static_cast<int16_t>(sum / static_cast<int64_t>(channels));
            }
        }
        audio->set_audio_data(pcm16.data(), pcm16.size() * sizeof(int16_t));
    } catch (const std::bad_alloc&) {
        return RAC_ERROR_OUT_OF_MEMORY;
    }
    audio->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_S16_LE);
    audio->set_channels(1);
    return RAC_SUCCESS;
}

void emit_stt_stream_event(const runanywhere::v1::STTStreamEvent& event,
                           rac_stt_proto_stream_event_callback_fn callback, void* user_data) {
    if (!callback || !validate_stt_stream_event(event)) {
        return;
    }

    const size_t size = event.ByteSizeLong();
    std::vector<uint8_t> bytes(size);
    if (size == 0 || event.SerializeToArray(bytes.data(), static_cast<int>(bytes.size()))) {
        callback(bytes.empty() ? nullptr : bytes.data(), bytes.size(), user_data);
    }
}

void publish_stt_voice_event(
    runanywhere::v1::VoiceEventKind kind, const char* text, float confidence,
    rac_result_t error_code = RAC_SUCCESS,
    runanywhere::v1::EventDestination destination = runanywhere::v1::EVENT_DESTINATION_ALL) {
    runanywhere::v1::SDKEvent event;
    event.set_timestamp_ms(rac_get_current_time_ms());
    event.set_id(generate_unique_id());
    event.set_category(runanywhere::v1::EVENT_CATEGORY_STT);
    event.set_component(runanywhere::v1::SDK_COMPONENT_STT);
    event.set_destination(destination);
    event.set_source("cpp");
    event.set_operation_id("stt.transcribe");
    event.set_severity(error_code == RAC_SUCCESS ? runanywhere::v1::ERROR_SEVERITY_INFO
                                                 : runanywhere::v1::ERROR_SEVERITY_ERROR);
    auto* voice = event.mutable_voice();
    voice->set_kind(kind);
    if (text) {
        voice->set_text(text);
    }
    voice->set_confidence(confidence);
    if (error_code != RAC_SUCCESS) {
        voice->set_error(rac_error_message(error_code));
    }

    // Route through the events layer so STT telemetry reaches the telemetry +
    // log sinks per the destination bitmask, not just the public proto stream.
    (void)rac::events::publish_prebuilt(event);
}

// Emit a fully-populated STT VoiceLifecycleEvent from the lifecycle-proto path.
// The lifecycle ABI (rac_stt_transcribe_lifecycle_proto) calls the service vtable
// directly and would otherwise publish nothing, so SDK consumers — which all use
// the lifecycle path — got no STT telemetry. Mirrors the rich event the
// handle-based rac_stt_component_transcribe emits. Pass 0 / nullptr for fields
// that don't apply to the given kind (started vs completed vs failed).
void publish_stt_lifecycle_event(runanywhere::v1::VoiceEventKind kind, const char* transcription_id,
                                 const char* model_id, const char* text, float confidence,
                                 int64_t processing_ms, int64_t audio_length_ms,
                                 int32_t audio_size_bytes, int32_t word_count,
                                 const char* language, int32_t sample_rate,
                                 const char* error, const char* framework_name = nullptr,
                                 bool is_streaming = false) {
    runanywhere::v1::VoiceLifecycleEvent voice;
    voice.set_kind(kind);
    if (model_id != nullptr && model_id[0] != '\0') {
        voice.set_model_id(model_id);
    }
    if (text != nullptr && text[0] != '\0') {
        voice.set_text(text);
    }
    if (confidence > 0.0f) {
        voice.set_confidence(confidence);
    }
    if (processing_ms > 0) {
        voice.set_duration_ms(processing_ms);
    }
    if (audio_length_ms > 0) {
        voice.set_input_audio_duration_ms(audio_length_ms);
    }
    if (audio_size_bytes > 0) {
        voice.set_input_audio_bytes(audio_size_bytes);
    }
    if (word_count > 0) {
        voice.set_word_count(word_count);
    }
    if (language != nullptr && language[0] != '\0') {
        voice.set_language(language);
    }
    if (sample_rate > 0) {
        voice.set_sample_rate(sample_rate);
    }
    if (error != nullptr && error[0] != '\0') {
        voice.set_error(error);
    }
    // Framework + streaming flag — the proto path otherwise leaves these unset,
    // so STT rows showed no framework and is_streaming defaulted. Convert the
    // lifecycle ref's framework name to the proto enum the same way the
    // component path does (track reads v.framework() via framework_proto_to_string).
    if (framework_name != nullptr && framework_name[0] != '\0') {
        rac_inference_framework_t fw = RAC_FRAMEWORK_UNKNOWN;
        (void)rac_inference_framework_from_string(framework_name, &fw);
        voice.set_framework(static_cast<runanywhere::v1::InferenceFramework>(
            rac::events::framework_to_proto_int(fw)));
    }
    voice.set_is_streaming(is_streaming);
    // Plain (non-hybrid) STT attribution: the model that served it, with no
    // fallback and a single attempt. The hybrid router overrides these via its
    // own emit; here they fill the STT row's routed_backend/was_fallback/
    // attempt_count columns instead of leaving them null. Only on a successful
    // transcription (a start/failure carries no routing outcome).
    std::map<std::string, std::string> props;
    if (kind == runanywhere::v1::VOICE_EVENT_KIND_STT_COMPLETED && model_id != nullptr &&
        model_id[0] != '\0') {
        props["routed_backend"] = model_id;
        props["was_fallback"] = "0";
        props["attempt_count"] = "1";
    }
    rac::events::publish_with_session(runanywhere::v1::SDK_COMPONENT_STT,
                                      runanywhere::v1::EVENT_CATEGORY_STT, std::move(voice),
                                      transcription_id, runanywhere::v1::EVENT_DESTINATION_UNSPECIFIED,
                                      props.empty() ? nullptr : &props);
}

#endif  // RAC_HAVE_PROTOBUF

}  // namespace

namespace rac::stt {

void set_component_admission_closed_test_hook(ComponentAdmissionClosedTestHook hook,
                                              void* user_data) {
    std::lock_guard<std::mutex> lock(component_lifetime_mutex());
    component_admission_closed_test_hook() = hook;
    component_admission_closed_test_user_data() = user_data;
}

void set_component_lifecycle_gate_test_hook(ComponentLifecycleGateTestHook hook, void* user_data) {
    std::lock_guard<std::mutex> lock(component_lifetime_mutex());
    component_lifecycle_gate_test_hook() = hook;
    component_lifecycle_gate_test_user_data() = user_data;
}

}  // namespace rac::stt

// =============================================================================
// LIFECYCLE CALLBACKS
// =============================================================================

static rac_result_t stt_create_service(const char* model_id, void* user_data,
                                       rac_handle_t* out_service) {
    (void)user_data;

    RAC_LOG_INFO("STT.Component", "Creating STT service");

    // Create STT service
    rac_result_t result = rac_stt_create(model_id, out_service);
    if (result != RAC_SUCCESS) {
        RAC_LOG_ERROR("STT.Component", "Failed to create STT service");
        return result;
    }

    // Initialize with model path
    result = rac_stt_initialize(*out_service, model_id);
    if (result != RAC_SUCCESS) {
        RAC_LOG_ERROR("STT.Component", "Failed to initialize STT service");
        rac_stt_destroy(*out_service);
        *out_service = nullptr;
        return result;
    }

    RAC_LOG_INFO("STT.Component", "STT service created successfully");
    return RAC_SUCCESS;
}

static void stt_destroy_service(rac_handle_t service, void* user_data) {
    (void)user_data;

    if (service) {
        RAC_LOG_INFO("STT.Component", "Destroying STT service");
        rac_stt_cleanup(service);
        rac_stt_destroy(service);
    }
}

// =============================================================================
// LIFECYCLE API
// =============================================================================

extern "C" rac_result_t rac_stt_component_create(rac_handle_t* out_handle) {
    const rac_result_t result = rac::features::create_lifecycle_component<rac_stt_component>(
        out_handle, RAC_RESOURCE_TYPE_STT_MODEL, "STT.Lifecycle", stt_create_service,
        stt_destroy_service, "STT.Component", "STT component created");
    if (result == RAC_SUCCESS) {
        auto* component = reinterpret_cast<rac_stt_component*>(*out_handle);
        if (!register_component_lifetime(*out_handle, component)) {
            if (component->lifecycle) {
                rac_lifecycle_destroy(component->lifecycle);
            }
            delete component;
            *out_handle = nullptr;
            return RAC_ERROR_OUT_OF_MEMORY;
        }
        rac::stt::register_stream_component(*out_handle);
    }
    return result;
}

extern "C" rac_result_t rac_stt_component_configure(rac_handle_t handle,
                                                    const rac_stt_config_t* config) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;
    if (!config)
        return RAC_ERROR_INVALID_ARGUMENT;

    auto* component = component_lease.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    component->config = *config;

    // Resolve actual framework: if caller explicitly set one (not -1=auto), use it;
    // otherwise keep the default (UNKNOWN – resolved by service registry at load time)
    if (config->preferred_framework >= 0 &&
        config->preferred_framework != static_cast<int32_t>(RAC_FRAMEWORK_UNKNOWN)) {
        component->actual_framework =
            static_cast<rac_inference_framework_t>(config->preferred_framework);
    }

    // Update default options based on config
    if (config->language) {
        component->default_options.language = config->language;
    }
    component->default_options.sample_rate = config->sample_rate;
    component->default_options.enable_punctuation = config->enable_punctuation;
    component->default_options.enable_timestamps = config->enable_timestamps;

    RAC_LOG_INFO("STT.Component", "STT component configured");

    return RAC_SUCCESS;
}

extern "C" rac_bool_t rac_stt_component_is_loaded(rac_handle_t handle) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_FALSE;

    auto* component = component_lease.component();
    return rac_lifecycle_is_loaded(component->lifecycle);
}

extern "C" const char* rac_stt_component_get_model_id(rac_handle_t handle) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return nullptr;

    auto* component = component_lease.component();
    return rac_lifecycle_get_model_id(component->lifecycle);
}

extern "C" void rac_stt_component_destroy(rac_handle_t handle) {
    if (!handle)
        return;

    if (current_thread_has_component_operation(handle)) {
        RAC_LOG_WARNING("STT.Component",
                        "STT component destroy was refused from a re-entrant component call");
        return;
    }

    // Close component admission before taking the stream lifecycle gate. If
    // the order is reversed, a lifecycle operation admitted in the gap can
    // wait for the destroy-owned stream gate while destroy waits for that
    // operation's lifetime lease.
    const auto lifetime_entry = close_component_admission(handle);
    if (!lifetime_entry) {
        return;
    }
    wait_for_component_operations(lifetime_entry);

    // Stream teardown destroys provider stream handles through the public
    // component wrappers. Permit only those same-thread internal calls after
    // ordinary public admission has closed.
    ComponentTeardownScope component_teardown(handle);
    const rac_result_t stream_result = rac::stt::begin_stream_component_teardown(handle);
    if (stream_result != RAC_SUCCESS) {
        reopen_component_admission(handle, lifetime_entry);
        RAC_LOG_WARNING("STT.Component",
                        "STT component was not destroyed from a re-entrant stream callback");
        return;
    }

    auto* component = remove_component_lifetime(handle, lifetime_entry);
    if (!component) {
        rac::stt::end_stream_component_teardown(handle);
        reopen_component_admission(handle, lifetime_entry);
        return;
    }

    if (component->lifecycle) {
        rac_lifecycle_destroy(component->lifecycle);
        component->lifecycle = nullptr;
    }

    // Clear any lingering proto-stream callback
    // registration keyed by this component handle BEFORE freeing the memory.
    // If the allocator later hands the same address back to a fresh component
    // (rac_stt_component_create), the new component would otherwise inherit
    // the previous slot's stale seq counter / callback pointer — corrupting
    // the STT stream wire seq and pointing user_data at freed SDK memory.
    rac_stt_unset_stream_proto_callback(handle);
    // Spin-wait for any in-flight
    // dispatch_stt_stream_event() invocation on another thread before freeing
    // the component. Mirrors rac_vlm_component_destroy / rac_llm_component_destroy.
    rac_stt_proto_quiesce();
    rac::stt::unregister_stream_component(handle);

    RAC_LOG_INFO("STT.Component", "STT component destroyed");

    delete component;
}

// =============================================================================
// MODEL LIFECYCLE
// =============================================================================

extern "C" rac_result_t rac_stt_component_load_model(rac_handle_t handle, const char* model_path,
                                                     const char* model_id, const char* model_name) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;

    auto* component = component_lease.component();
    StreamTeardownGuard stream_teardown(handle);
    if (stream_teardown.result() != RAC_SUCCESS) {
        return stream_teardown.result();
    }
    std::lock_guard<std::mutex> lock(component->mtx);

    // Clear any prior proto-stream callback
    // registration BEFORE re-creating the internal service for a new model.
    // Without this, the wire-seq counter in g_slots() retains its prior value
    // and corrupts the proto stream on the very first transcribe after a model
    // switch (the load_model path elides destroy → original destroy-time fix
    // never fires for handle reuse).
    rac_stt_unset_stream_proto_callback(handle);
    // Drain any in-flight dispatcher bound to the
    // previous model before swapping in the new service so user_data captured
    // by the previous registration can be safely freed.
    rac_stt_proto_quiesce();

    // Emit model load started event
#if defined(RAC_HAVE_PROTOBUF)
    {
        runanywhere::v1::ModelEvent m;
        m.set_kind(runanywhere::v1::MODEL_EVENT_KIND_LOAD_STARTED);
        if (model_id)
            m.set_model_id(model_id);
        if (model_name)
            m.set_model_name(model_name);
        m.set_framework(static_cast<runanywhere::v1::InferenceFramework>(
            rac::events::framework_to_proto_int(component->actual_framework)));
        rac::events::publish(runanywhere::v1::SDK_COMPONENT_STT,
                             runanywhere::v1::EVENT_CATEGORY_MODEL, std::move(m));
    }
#endif

    auto load_start = std::chrono::steady_clock::now();

    rac_handle_t service = nullptr;
    rac_result_t result =
        rac_lifecycle_load(component->lifecycle, model_path, model_id, model_name, &service);

    double load_duration_ms =
        static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - load_start)
                                .count());

#if defined(RAC_HAVE_PROTOBUF)
    {
        runanywhere::v1::ModelEvent m;
        if (model_id)
            m.set_model_id(model_id);
        if (model_name)
            m.set_model_name(model_name);
        m.set_framework(static_cast<runanywhere::v1::InferenceFramework>(
            rac::events::framework_to_proto_int(component->actual_framework)));
        m.set_duration_ms(static_cast<int64_t>(load_duration_ms));
        if (result != RAC_SUCCESS) {
            m.set_kind(runanywhere::v1::MODEL_EVENT_KIND_LOAD_FAILED);
            m.set_error("Model load failed");
        } else {
            m.set_kind(runanywhere::v1::MODEL_EVENT_KIND_LOAD_COMPLETED);
        }
        rac::events::publish(runanywhere::v1::SDK_COMPONENT_STT,
                             runanywhere::v1::EVENT_CATEGORY_MODEL, std::move(m));
    }
#endif

    return result;
}

extern "C" rac_result_t rac_stt_component_unload(rac_handle_t handle) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;

    auto* component = component_lease.component();
    StreamTeardownGuard stream_teardown(handle);
    if (stream_teardown.result() != RAC_SUCCESS) {
        return stream_teardown.result();
    }
    std::lock_guard<std::mutex> lock(component->mtx);

    return rac_lifecycle_unload(component->lifecycle);
}

extern "C" rac_result_t rac_stt_component_cleanup(rac_handle_t handle) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;

    auto* component = component_lease.component();
    StreamTeardownGuard stream_teardown(handle);
    if (stream_teardown.result() != RAC_SUCCESS) {
        return stream_teardown.result();
    }
    std::lock_guard<std::mutex> lock(component->mtx);

    return rac_lifecycle_reset(component->lifecycle);
}

// =============================================================================
// TRANSCRIPTION API
// =============================================================================

extern "C" rac_result_t rac_stt_component_transcribe(rac_handle_t handle, const void* audio_data,
                                                     size_t audio_size,
                                                     const rac_stt_options_t* options,
                                                     rac_stt_result_t* out_result) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;
    if (!audio_data || audio_size == 0)
        return RAC_ERROR_INVALID_ARGUMENT;
    if (!out_result)
        return RAC_ERROR_INVALID_ARGUMENT;

    auto* component = component_lease.component();

    // Acquire lock only for state reads, release before long-running transcription
    std::string transcription_id = generate_unique_id();
    rac_handle_t service = nullptr;
    rac_stt_options_t local_options;
    rac_inference_framework_t framework;
    int32_t sample_rate = 0;
    const char* model_id = nullptr;
    const char* model_name = nullptr;

    {
        std::lock_guard<std::mutex> lock(component->mtx);

        model_id = rac_lifecycle_get_model_id(component->lifecycle);
        model_name = rac_lifecycle_get_model_name(component->lifecycle);
        framework = component->actual_framework;
        sample_rate = component->config.sample_rate;

        // Copy effective options to local so we can release the lock
        local_options = options ? *options : component->default_options;

        rac_result_t result = rac_lifecycle_require_service(component->lifecycle, &service);
        if (result != RAC_SUCCESS) {
            RAC_LOG_ERROR("STT.Component", "No model loaded - cannot transcribe");

            // Emit transcription failed event
#if defined(RAC_HAVE_PROTOBUF)
            {
                runanywhere::v1::VoiceLifecycleEvent voice;
                voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_STT_FAILED);
                if (model_id)
                    voice.set_model_id(model_id);
                if (model_name)
                    voice.set_model_name(model_name);
                voice.set_error("No model loaded");
                rac::events::publish_with_session(runanywhere::v1::SDK_COMPONENT_STT,
                                                  runanywhere::v1::EVENT_CATEGORY_STT,
                                                  std::move(voice), transcription_id.c_str());
            }
#endif

            return result;
        }
    }
    // Lock released — safe to do long-running transcription

#if defined(RAC_HAVE_PROTOBUF)
    // Estimate audio length at the component's configured rate. The 16 kHz this
    // used to hard-code is only a default: the very next event field below is
    // set from `sample_rate`, so a component at any other rate reported a
    // duration that disagreed with the rate in the same message.
    //
    // Guarded because every consumer is: the lifecycle events below are the only
    // readers, and estimate_audio_length_ms itself lives inside this same guard.
    const int64_t audio_length_ms = estimate_audio_length_ms(audio_size, sample_rate);
#endif

    RAC_LOG_INFO("STT.Component", "Transcribing audio");

    // Emit transcription started event
#if defined(RAC_HAVE_PROTOBUF)
    {
        runanywhere::v1::VoiceLifecycleEvent voice;
        voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_TRANSCRIPTION_STARTED);
        if (model_id)
            voice.set_model_id(model_id);
        if (model_name)
            voice.set_model_name(model_name);
        voice.set_input_audio_duration_ms(static_cast<int64_t>(audio_length_ms));
        voice.set_input_audio_bytes(static_cast<int32_t>(audio_size));
        if (local_options.language)
            voice.set_language(local_options.language);
        voice.set_is_streaming(false);
        voice.set_sample_rate(sample_rate);
        voice.set_framework(static_cast<runanywhere::v1::InferenceFramework>(
            rac::events::framework_to_proto_int(framework)));
        rac::events::publish_with_session(runanywhere::v1::SDK_COMPONENT_STT,
                                          runanywhere::v1::EVENT_CATEGORY_STT, std::move(voice),
                                          transcription_id.c_str());
    }
#endif

    auto start_time = std::chrono::steady_clock::now();

    rac_result_t result =
        rac_stt_transcribe(service, audio_data, audio_size, &local_options, out_result);

    if (result != RAC_SUCCESS) {
        RAC_LOG_ERROR("STT.Component", "Transcription failed");
        rac_lifecycle_track_error(component->lifecycle, result, "transcribe");

        // Emit transcription failed event
#if defined(RAC_HAVE_PROTOBUF)
        {
            runanywhere::v1::VoiceLifecycleEvent voice;
            voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_STT_FAILED);
            if (model_id)
                voice.set_model_id(model_id);
            if (model_name)
                voice.set_model_name(model_name);
            voice.set_error("Transcription failed");
            rac::events::publish_with_session(runanywhere::v1::SDK_COMPONENT_STT,
                                              runanywhere::v1::EVENT_CATEGORY_STT, std::move(voice),
                                              transcription_id.c_str());
        }
#endif

        return result;
    }

    auto end_time = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time);
    double duration_ms = static_cast<double>(duration.count());

    // Update metrics if not already set
    if (out_result->processing_time_ms == 0) {
        out_result->processing_time_ms = duration.count();
    }

    // Word count and the event's text come off the same normalised transcript
    // the STTOutput publishes (fill_stt_output), so a silent recording reports
    // zero words instead of counting the engine's "[ Silence ]" marker.
    const std::string spoken = rac::stt::transcript_for_display(out_result->text);
    const int32_t word_count = count_words(spoken.c_str());

    RAC_LOG_INFO("STT.Component", "Transcription completed");

    // Emit transcription completed event
#if defined(RAC_HAVE_PROTOBUF)
    {
        runanywhere::v1::VoiceLifecycleEvent voice;
        voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_STT_COMPLETED);
        if (model_id)
            voice.set_model_id(model_id);
        if (model_name)
            voice.set_model_name(model_name);
        voice.set_text(spoken);
        voice.set_confidence(out_result->confidence);
        voice.set_duration_ms(static_cast<int64_t>(duration_ms));
        voice.set_input_audio_duration_ms(static_cast<int64_t>(audio_length_ms));
        voice.set_input_audio_bytes(static_cast<int32_t>(audio_size));
        voice.set_word_count(word_count);
        if (local_options.language)
            voice.set_language(local_options.language);
        voice.set_sample_rate(sample_rate);
        voice.set_framework(static_cast<runanywhere::v1::InferenceFramework>(
            rac::events::framework_to_proto_int(framework)));
        rac::events::publish_with_session(runanywhere::v1::SDK_COMPONENT_STT,
                                          runanywhere::v1::EVENT_CATEGORY_STT, std::move(voice),
                                          transcription_id.c_str());
    }
#endif

    return RAC_SUCCESS;
}

extern "C" rac_bool_t rac_stt_component_supports_streaming(rac_handle_t handle) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_FALSE;

    auto* component = component_lease.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    rac_handle_t service = rac_lifecycle_get_service(component->lifecycle);
    if (!service) {
        return RAC_FALSE;
    }

    rac_stt_info_t info;
    rac_result_t result = rac_stt_get_info(service, &info);
    if (result != RAC_SUCCESS) {
        return RAC_FALSE;
    }

    return info.supports_streaming;
}

extern "C" rac_result_t
rac_stt_component_transcribe_stream(rac_handle_t handle, const void* audio_data, size_t audio_size,
                                    const rac_stt_options_t* options,
                                    rac_stt_stream_callback_t callback, void* user_data) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;
    if (!audio_data || audio_size == 0)
        return RAC_ERROR_INVALID_ARGUMENT;

    auto* component = component_lease.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    rac_handle_t service = nullptr;
    rac_result_t result = rac_lifecycle_require_service(component->lifecycle, &service);
    if (result != RAC_SUCCESS) {
        RAC_LOG_ERROR("STT.Component", "No model loaded - cannot transcribe stream");
        return result;
    }

    // Check if streaming is supported
    rac_stt_info_t info;
    result = rac_stt_get_info(service, &info);
    if (result != RAC_SUCCESS || (info.supports_streaming == 0)) {
        RAC_LOG_ERROR("STT.Component", "Streaming not supported");
        return RAC_ERROR_NOT_SUPPORTED;
    }

    RAC_LOG_INFO("STT.Component", "Starting streaming transcription");

    const rac_stt_options_t* effective_options = options ? options : &component->default_options;

    // Get model info for telemetry - use lifecycle methods for consistency with non-streaming path
    const char* model_id = rac_lifecycle_get_model_id(component->lifecycle);
    const char* model_name = rac_lifecycle_get_model_name(component->lifecycle);

    // Debug: Log if model_id is null
    if (!model_id) {
        RAC_LOG_WARNING(
            "STT.Component",
            "rac_lifecycle_get_model_id returned null - model_id may not be set in telemetry");
    } else {
        RAC_LOG_DEBUG("STT.Component", "STT streaming transcription using model_id: %s", model_id);
    }

#if defined(RAC_HAVE_PROTOBUF)
    // Calculate audio length in ms. Via the shared helper so a zero sample rate
    // falls back to the default instead of dividing by zero. Guarded for the
    // same reason as the batch path above.
    const int64_t audio_length_ms =
        estimate_audio_length_ms(audio_size, component->config.sample_rate);
#endif

    // Generate transcription ID for tracking
    std::string transcription_id = generate_unique_id();

    // Emit STT_TRANSCRIPTION_STARTED event with is_streaming = RAC_TRUE
#if defined(RAC_HAVE_PROTOBUF)
    {
        runanywhere::v1::VoiceLifecycleEvent voice;
        voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_TRANSCRIPTION_STARTED);
        if (model_id)
            voice.set_model_id(model_id);
        if (model_name)
            voice.set_model_name(model_name);
        voice.set_input_audio_duration_ms(static_cast<int64_t>(audio_length_ms));
        voice.set_input_audio_bytes(static_cast<int32_t>(audio_size));
        if (effective_options->language)
            voice.set_language(effective_options->language);
        voice.set_is_streaming(true);  // Streaming mode!
        voice.set_sample_rate(component->config.sample_rate);
        voice.set_framework(static_cast<runanywhere::v1::InferenceFramework>(
            rac::events::framework_to_proto_int(component->actual_framework)));
        // PUBLIC only: this fires once per streamed CHUNK (the live path calls
        // transcribe_stream per chunk), so routing it to telemetry produced
        // rows + an HTTP flush per chunk. The session summary is recorded once
        // at rac_stt_stream_stop_proto instead.
        rac::events::publish_with_session(
            runanywhere::v1::SDK_COMPONENT_STT, runanywhere::v1::EVENT_CATEGORY_STT,
            std::move(voice), transcription_id.c_str(), runanywhere::v1::EVENT_DESTINATION_PUBLIC);
    }
#endif

    auto start_time = std::chrono::steady_clock::now();

    result = rac_stt_transcribe_stream(service, audio_data, audio_size, effective_options, callback,
                                       user_data);

    auto end_time = std::chrono::steady_clock::now();
    double duration_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time).count();

    if (result != RAC_SUCCESS) {
        RAC_LOG_ERROR("STT.Component", "Streaming transcription failed");
        rac_lifecycle_track_error(component->lifecycle, result, "transcribeStream");

        // Emit STT_TRANSCRIPTION_FAILED event
#if defined(RAC_HAVE_PROTOBUF)
        {
            runanywhere::v1::VoiceLifecycleEvent voice;
            voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_STT_FAILED);
            if (model_id)
                voice.set_model_id(model_id);
            if (model_name)
                voice.set_model_name(model_name);
            voice.set_is_streaming(true);
            voice.set_duration_ms(static_cast<int64_t>(duration_ms));
            voice.set_error(rac_error_message(result));
            rac::events::publish_with_session(runanywhere::v1::SDK_COMPONENT_STT,
                                              runanywhere::v1::EVENT_CATEGORY_STT, std::move(voice),
                                              transcription_id.c_str());
        }
#endif
    } else {
        // Emit STT_TRANSCRIPTION_COMPLETED event with is_streaming = RAC_TRUE
        // Note: For streaming, we don't have final consolidated text, so word_count is not
#if defined(RAC_HAVE_PROTOBUF)
        runanywhere::v1::VoiceLifecycleEvent voice;
        voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_STT_COMPLETED);
        if (model_id)
            voice.set_model_id(model_id);
        if (model_name)
            voice.set_model_name(model_name);
        voice.set_input_audio_duration_ms(static_cast<int64_t>(audio_length_ms));
        voice.set_input_audio_bytes(static_cast<int32_t>(audio_size));
        if (effective_options->language)
            voice.set_language(effective_options->language);
        voice.set_is_streaming(true);  // Streaming mode!
        voice.set_duration_ms(static_cast<int64_t>(duration_ms));
        // word_count not available for streaming - text is delivered via callbacks
        voice.set_sample_rate(component->config.sample_rate);
        voice.set_framework(static_cast<runanywhere::v1::InferenceFramework>(
            rac::events::framework_to_proto_int(component->actual_framework)));
        // PUBLIC only: per-chunk completion (see the STARTED emit above). The
        // STT_COMPLETED kind is a telemetry completion trigger, so on the
        // telemetry path it forced one HTTP flush PER CHUNK.
        rac::events::publish_with_session(
            runanywhere::v1::SDK_COMPONENT_STT, runanywhere::v1::EVENT_CATEGORY_STT,
            std::move(voice), transcription_id.c_str(), runanywhere::v1::EVENT_DESTINATION_PUBLIC);
#endif
    }

    return result;
}

// =============================================================================
// STATE QUERY API
// =============================================================================

extern "C" rac_lifecycle_state_t rac_stt_component_get_state(rac_handle_t handle) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_LIFECYCLE_STATE_IDLE;

    auto* component = component_lease.component();
    return rac_lifecycle_get_state(component->lifecycle);
}

extern "C" rac_result_t rac_stt_component_get_metrics(rac_handle_t handle,
                                                      rac_lifecycle_metrics_t* out_metrics) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;
    if (!out_metrics)
        return RAC_ERROR_INVALID_ARGUMENT;

    auto* component = component_lease.component();
    return rac_lifecycle_get_metrics(component->lifecycle, out_metrics);
}

// =============================================================================
// LANGUAGE INTROSPECTION
// =============================================================================

extern "C" rac_result_t rac_stt_component_get_supported_languages(rac_handle_t handle,
                                                                  char** out_json) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;
    if (!out_json)
        return RAC_ERROR_INVALID_ARGUMENT;

    *out_json = nullptr;

    auto* component = component_lease.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    rac_handle_t service = nullptr;
    rac_result_t result = rac_lifecycle_require_service(component->lifecycle, &service);
    if (result != RAC_SUCCESS) {
        RAC_LOG_ERROR("STT.Component", "No model loaded - cannot enumerate languages");
        return result;
    }

    return rac_stt_get_languages(service, out_json);
}

extern "C" rac_result_t rac_stt_component_detect_language(rac_handle_t handle,
                                                          const void* audio_data, size_t audio_size,
                                                          char** out_language) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;
    if (!audio_data || audio_size == 0 || !out_language)
        return RAC_ERROR_INVALID_ARGUMENT;

    *out_language = nullptr;

    auto* component = component_lease.component();

    rac_handle_t service = nullptr;
    rac_stt_options_t local_options;
    {
        std::lock_guard<std::mutex> lock(component->mtx);

        rac_result_t result = rac_lifecycle_require_service(component->lifecycle, &service);
        if (result != RAC_SUCCESS) {
            RAC_LOG_ERROR("STT.Component", "No model loaded - cannot detect language");
            return result;
        }

        local_options = component->default_options;
    }

    // Force detection path: ignore any sticky language setting in default options.
    local_options.language = nullptr;
    local_options.detect_language = RAC_TRUE;

    return rac_stt_detect_language(service, audio_data, audio_size, &local_options, out_language);
}

// =============================================================================
// GENERATED-PROTO C ABI
// =============================================================================

extern "C" rac_result_t rac_stt_component_transcribe_proto(rac_handle_t handle,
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
    ComponentOperationLease component_lease(handle);
    if (!component_lease) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_HANDLE,
                                          "STT component handle is invalid");
    }
    if (!proto_bytes_valid(request_proto_bytes, request_proto_size)) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "STTTranscriptionRequest bytes are invalid");
    }

    runanywhere::v1::STTTranscriptionRequest request;
    if (!request.ParseFromArray(proto_parse_data(request_proto_bytes, request_proto_size),
                                static_cast<int>(request_proto_size))) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_DECODING_ERROR,
                                          "failed to parse STTTranscriptionRequest");
    }
    if (request.audio().audio_data().empty()) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_ARGUMENT,
                                          "STTTranscriptionRequest requires inline audio bytes");
    }
    const rac_result_t convert_rc = normalize_stt_audio(request.mutable_audio());
    if (convert_rc != RAC_SUCCESS) {
        return rac_proto_buffer_set_error(out_result, convert_rc,
                                          "STT raw PCM audio could not be normalized");
    }
    const std::string& audio_bytes = request.audio().audio_data();
    const void* audio_data = audio_bytes.data();
    const size_t audio_size = audio_bytes.size();
    const runanywhere::v1::STTOptions& proto_options = request.options();

    const char* model_id = rac_stt_component_get_model_id(handle);
    if (!model_id) {
        const rac_result_t rc = RAC_ERROR_NOT_INITIALIZED;
        publish_stt_voice_event(runanywhere::v1::VOICE_EVENT_KIND_STT_FAILED, nullptr, 0.0f, rc);
        (void)rac_sdk_event_publish_failure(rc, "STT model is not loaded", "stt", "transcribe",
                                            RAC_TRUE);
        return rac_proto_buffer_set_error(out_result, rc, "STT model is not loaded");
    }

    std::string language_storage;
    rac_stt_options_t options =
        options_from_proto(proto_options, RAC_STT_OPTIONS_DEFAULT, language_storage);
    rac_stt_result_t result = {};
    publish_stt_voice_event(runanywhere::v1::VOICE_EVENT_KIND_STT_PROCESSING, nullptr, 0.0f);
    rac_result_t rc =
        rac_stt_component_transcribe(handle, audio_data, audio_size, &options, &result);
    if (rc != RAC_SUCCESS) {
        publish_stt_voice_event(runanywhere::v1::VOICE_EVENT_KIND_STT_FAILED, nullptr, 0.0f, rc);
        (void)rac_sdk_event_publish_failure(rc, "STT transcription failed", "stt", "transcribe",
                                            RAC_TRUE);
        return rac_proto_buffer_set_error(out_result, rc, "STT transcription failed");
    }

    runanywhere::v1::STTOutput output;
    fill_stt_output(result, options, audio_size, model_id, &output);
    // PUBLIC only: rac_stt_component_transcribe (called above) already emitted
    // the full-metrics STT_COMPLETED telemetry row; this wrapper-level event
    // would double-count every batch transcription.
    publish_stt_voice_event(runanywhere::v1::VOICE_EVENT_KIND_STT_COMPLETED, result.text,
                            result.confidence, RAC_SUCCESS,
                            runanywhere::v1::EVENT_DESTINATION_PUBLIC);
    rac_stt_result_free(&result);
    return copy_proto_message(output, out_result);
#endif
}

extern "C" rac_result_t rac_stt_component_transcribe_stream_proto(
    rac_handle_t handle, const uint8_t* request_proto_bytes, size_t request_proto_size,
    rac_stt_proto_stream_event_callback_fn callback, void* user_data) {
#if !defined(RAC_HAVE_PROTOBUF)
    (void)handle;
    (void)request_proto_bytes;
    (void)request_proto_size;
    (void)callback;
    (void)user_data;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    ComponentOperationLease component_lease(handle);
    if (!component_lease) {
        return RAC_ERROR_INVALID_HANDLE;
    }
    if (!callback) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (!proto_bytes_valid(request_proto_bytes, request_proto_size)) {
        return RAC_ERROR_DECODING_ERROR;
    }

    runanywhere::v1::STTTranscriptionRequest request;
    if (!request.ParseFromArray(proto_parse_data(request_proto_bytes, request_proto_size),
                                static_cast<int>(request_proto_size))) {
        return RAC_ERROR_DECODING_ERROR;
    }
    if (request.audio().audio_data().empty()) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    const rac_result_t convert_rc = normalize_stt_audio(request.mutable_audio());
    if (convert_rc != RAC_SUCCESS) {
        return convert_rc;
    }
    const std::string& audio_bytes = request.audio().audio_data();
    const void* audio_data = audio_bytes.data();
    const size_t audio_size = audio_bytes.size();
    const runanywhere::v1::STTOptions& proto_options = request.options();

    const std::string request_id =
        request.request_id().empty() ? generate_unique_id() : request.request_id();
    if (!rac_stt_component_get_model_id(handle)) {
        const rac_result_t rc = RAC_ERROR_NOT_INITIALIZED;
        publish_stt_voice_event(runanywhere::v1::VOICE_EVENT_KIND_STT_FAILED, nullptr, 0.0f, rc);
        (void)rac_sdk_event_publish_failure(rc, "STT model is not loaded", "stt",
                                            "transcribeStream", RAC_TRUE);
        runanywhere::v1::STTStreamEvent error;
        error.set_seq(1);
        error.set_timestamp_us(current_time_us());
        error.set_request_id(request_id);
        error.set_kind(runanywhere::v1::STT_STREAM_EVENT_KIND_ERROR);
        rac::foundation::populate_sdk_error(error.mutable_error(), rc);
        error.mutable_error()->set_message("STT model is not loaded");
        emit_stt_stream_event(error, callback, user_data);
        return rc;
    }

    std::string language_storage;
    rac_stt_options_t options =
        options_from_proto(proto_options, RAC_STT_OPTIONS_DEFAULT, language_storage);

    struct StreamContext {
        rac_stt_proto_stream_event_callback_fn callback;
        void* user_data;
        std::string request_id;
        uint64_t next_seq;
        rac_stt_options_t options;
        size_t audio_size;
    } context{.callback = callback,
              .user_data = user_data,
              .request_id = request_id,
              .next_seq = 1,
              .options = options,
              .audio_size = audio_size};

    runanywhere::v1::STTStreamEvent started;
    started.set_seq(context.next_seq++);
    started.set_timestamp_us(current_time_us());
    started.set_request_id(context.request_id);
    started.set_kind(runanywhere::v1::STT_STREAM_EVENT_KIND_STARTED);
    emit_stt_stream_event(started, callback, user_data);

    auto bridge = [](const char* partial_text, rac_bool_t is_final, void* opaque) {
        auto* ctx = static_cast<StreamContext*>(opaque);
        // Same rule as the batch path: an engine no-speech marker is published
        // as empty text, never as words the speaker said.
        const std::string spoken = rac::stt::transcript_for_display(partial_text);
        runanywhere::v1::STTStreamEvent event;
        event.set_seq(ctx->next_seq++);
        event.set_timestamp_us(current_time_us());
        event.set_request_id(ctx->request_id);
        event.set_kind(is_final == RAC_TRUE ? runanywhere::v1::STT_STREAM_EVENT_KIND_FINAL
                                            : runanywhere::v1::STT_STREAM_EVENT_KIND_PARTIAL);
        auto* partial = event.mutable_partial();
        if (partial_text) {
            partial->set_text(spoken);
        }
        partial->set_is_final(is_final == RAC_TRUE);
        if (ctx->options.language && ctx->options.language[0] != '\0') {
            partial->set_language(ctx->options.language);
        }
        if (is_final == RAC_TRUE) {
            auto* final_output = event.mutable_final_output();
            if (partial_text) {
                final_output->set_text(spoken);
            }
            if (ctx->options.language && ctx->options.language[0] != '\0') {
                final_output->set_language(ctx->options.language);
            }
            final_output->set_duration_ms(
                estimate_audio_length_ms(ctx->audio_size, ctx->options.sample_rate));
        }
        emit_stt_stream_event(event, ctx->callback, ctx->user_data);
    };

    publish_stt_voice_event(runanywhere::v1::VOICE_EVENT_KIND_STT_PROCESSING, nullptr, 0.0f);
    rac_result_t rc = rac_stt_component_transcribe_stream(handle, audio_data, audio_size, &options,
                                                          bridge, &context);
    if (rc != RAC_SUCCESS) {
        publish_stt_voice_event(runanywhere::v1::VOICE_EVENT_KIND_STT_FAILED, nullptr, 0.0f, rc);
        (void)rac_sdk_event_publish_failure(rc, "STT streaming transcription failed", "stt",
                                            "transcribeStream", RAC_TRUE);
        runanywhere::v1::STTStreamEvent error;
        error.set_seq(context.next_seq++);
        error.set_timestamp_us(current_time_us());
        error.set_request_id(context.request_id);
        error.set_kind(runanywhere::v1::STT_STREAM_EVENT_KIND_ERROR);
        rac::foundation::populate_sdk_error(error.mutable_error(), rc);
        error.mutable_error()->set_message("STT streaming transcription failed");
        emit_stt_stream_event(error, callback, user_data);
    }
    return rc;
#endif
}

// =============================================================================
// Persistent per-session streaming handles.
//
// Route straight through the service vtable. When a backend leaves the
// stream_* slots NULL, these helpers report RAC_ERROR_NOT_SUPPORTED and
// rac_stt_stream.cpp falls back to the per-chunk transcribe_stream path.
// =============================================================================

namespace {

// Wraps a backend-owned stream handle together with the lifecycle service
// instance that produced it. We pin (acquire) the lifecycle service on
// stream_create so subsequent feed/destroy calls always route through the
// same service even if a concurrent rac_lifecycle_unload would otherwise
// destroy the backend. The pinned ref is released by stream_destroy.
//
// This honors the contract in include/rac/features/stt/rac_stt_stream.h
// that "the lifecycle manager — unloading the model cancels active
// sessions" by ensuring the service cannot be destroyed mid-session.
struct PersistentStreamHandle {
    rac_handle_t lifecycle = nullptr;
    rac_stt_service_t* service = nullptr;
    rac_handle_t backend_handle = nullptr;
};

}  // namespace

namespace rac::stt {

// Declared in rac_stt_stream_internal.h — see there for why a stream session
// cannot read this off its own STTOptions.
int32_t configured_stream_sample_rate(rac_handle_t handle) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease) {
        return RAC_STT_DEFAULT_SAMPLE_RATE;
    }
    auto* component = component_lease.component();
    std::lock_guard<std::mutex> lock(component->mtx);
    return component->config.sample_rate > 0 ? component->config.sample_rate
                                             : RAC_STT_DEFAULT_SAMPLE_RATE;
}

}  // namespace rac::stt

extern "C" rac_result_t rac_stt_component_stream_create(rac_handle_t handle,
                                                        const rac_stt_options_t* options,
                                                        rac_handle_t* out_stream_handle) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease) {
        return RAC_ERROR_INVALID_HANDLE;
    }
    if (!out_stream_handle) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    *out_stream_handle = nullptr;

    auto* component = component_lease.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    // Acquire (not require) so the lifecycle service refcount is held for
    // the lifetime of the stream. This is the key fix so that
    // a concurrent unload now waits
    // for stream_destroy before tearing down the backend service.
    rac_handle_t service_handle = nullptr;
    rac_result_t rc = rac_lifecycle_acquire_service(component->lifecycle, &service_handle);
    if (rc != RAC_SUCCESS) {
        return rc;
    }

    auto* service = static_cast<rac_stt_service_t*>(service_handle);
    if (!service || !service->ops || !service->ops->stream_create) {
        rac_lifecycle_release_service(component->lifecycle);
        return RAC_ERROR_NOT_SUPPORTED;
    }

    const rac_stt_options_t* effective = options ? options : &component->default_options;
    rac_handle_t backend_stream = nullptr;
    rc = service->ops->stream_create(service->impl, effective, &backend_stream);
    if (rc != RAC_SUCCESS || backend_stream == nullptr) {
        rac_lifecycle_release_service(component->lifecycle);
        return rc;
    }

    auto* wrapper = new (std::nothrow) PersistentStreamHandle{};
    if (wrapper == nullptr) {
        (void)service->ops->stream_destroy(service->impl, backend_stream);
        rac_lifecycle_release_service(component->lifecycle);
        return RAC_ERROR_OUT_OF_MEMORY;
    }
    wrapper->lifecycle = component->lifecycle;
    wrapper->service = service;
    wrapper->backend_handle = backend_stream;
    *out_stream_handle = wrapper;
    return RAC_SUCCESS;
}

extern "C" rac_result_t
rac_stt_component_stream_feed_audio_chunk(rac_handle_t handle, rac_handle_t stream_handle,
                                          const int16_t* samples, size_t count,
                                          rac_stt_stream_callback_t callback, void* user_data) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;
    if (!stream_handle)
        return RAC_ERROR_INVALID_HANDLE;
    if (count > 0 && !samples)
        return RAC_ERROR_INVALID_ARGUMENT;

    auto* component = component_lease.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    auto* wrapper = static_cast<PersistentStreamHandle*>(stream_handle);
    auto* service = wrapper->service;
    if (!service || !service->ops || !service->ops->stream_feed_audio_chunk) {
        return RAC_ERROR_NOT_SUPPORTED;
    }
    return service->ops->stream_feed_audio_chunk(service->impl, wrapper->backend_handle, samples,
                                                 count, callback, user_data);
}

extern "C" rac_result_t rac_stt_component_stream_destroy(rac_handle_t handle,
                                                         rac_handle_t stream_handle) {
    ComponentOperationLease component_lease(handle);
    if (!component_lease)
        return RAC_ERROR_INVALID_HANDLE;
    if (!stream_handle)
        return RAC_SUCCESS;

    auto* component = component_lease.component();
    std::lock_guard<std::mutex> lock(component->mtx);

    auto* wrapper = static_cast<PersistentStreamHandle*>(stream_handle);
    auto* service = wrapper->service;
    rac_result_t rc = RAC_SUCCESS;
    if (service && service->ops && service->ops->stream_destroy && wrapper->backend_handle) {
        rc = service->ops->stream_destroy(service->impl, wrapper->backend_handle);
    } else if (!service || !service->ops || !service->ops->stream_destroy) {
        rc = RAC_ERROR_NOT_SUPPORTED;
    }
    // Always release the pinned lifecycle ref so unload can proceed even
    // when the backend reports an error during destroy.
    if (wrapper->lifecycle) {
        rac_lifecycle_release_service(wrapper->lifecycle);
    }
    delete wrapper;
    return rc;
}

// =============================================================================
// LIFECYCLE-OWNED GENERATED-PROTO C ABI (formerly STT slice of
// rac_nonllm_lifecycle_proto_abi.cpp)
//
// Handle-less verbs that resolve the loaded model via the global registry
// (rac::lifecycle::acquire_lifecycle_stt) rather than a component handle.
// =============================================================================

namespace {

#if defined(RAC_HAVE_PROTOBUF)

// Shared anon-ns helpers carried verbatim from rac_nonllm_lifecycle_proto_abi.cpp.
// Internal linkage keeps these distinct from the component-section helpers above
// (proto_bytes_valid / proto_parse_data / copy_proto_message) — no ODR clash.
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

rac_audio_format_enum_t c_audio_format(runanywhere::v1::AudioFormat format) {
    switch (format) {
        case runanywhere::v1::AUDIO_FORMAT_WAV:
            return RAC_AUDIO_FORMAT_WAV;
        case runanywhere::v1::AUDIO_FORMAT_MP3:
            return RAC_AUDIO_FORMAT_MP3;
        case runanywhere::v1::AUDIO_FORMAT_OPUS:
            return RAC_AUDIO_FORMAT_OPUS;
        case runanywhere::v1::AUDIO_FORMAT_AAC:
            return RAC_AUDIO_FORMAT_AAC;
        case runanywhere::v1::AUDIO_FORMAT_FLAC:
            return RAC_AUDIO_FORMAT_FLAC;
        case runanywhere::v1::AUDIO_FORMAT_PCM:
        case runanywhere::v1::AUDIO_FORMAT_PCM_S16LE:
        default:
            return RAC_AUDIO_FORMAT_PCM;
    }
}

rac_result_t parse_stt_request(const uint8_t* request_proto_bytes, size_t request_proto_size,
                               runanywhere::v1::STTTranscriptionRequest* out_request,
                               rac_proto_buffer_t* out_error) {
    if (!valid_bytes(request_proto_bytes, request_proto_size)) {
        return parse_error(out_error, "STTTranscriptionRequest bytes are invalid");
    }
    if (!out_request->ParseFromArray(parse_data(request_proto_bytes, request_proto_size),
                                     static_cast<int>(request_proto_size))) {
        return parse_error(out_error, "failed to parse STTTranscriptionRequest");
    }
    if (out_request->has_audio() && !out_request->audio().file_uri().empty()) {
        return rac_proto_buffer_set_error(
            out_error, RAC_ERROR_NOT_SUPPORTED,
            "STTTranscriptionRequest audio file_uri requires a platform adapter");
    }
    if (!out_request->has_audio() || out_request->audio().audio_data().empty()) {
        return rac_proto_buffer_set_error(out_error, RAC_ERROR_INVALID_ARGUMENT,
                                          "STTTranscriptionRequest.audio.audio_data is required");
    }
    const rac_result_t convert_rc = normalize_stt_audio(out_request->mutable_audio());
    if (convert_rc != RAC_SUCCESS) {
        return rac_proto_buffer_set_error(out_error, convert_rc,
                                          "STT raw PCM audio could not be normalized");
    }
    return RAC_SUCCESS;
}

#endif  // RAC_HAVE_PROTOBUF

[[maybe_unused]] rac_result_t feature_unavailable(rac_proto_buffer_t* out) {
    return rac_proto_buffer_set_error(out, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                      "protobuf support is not available");
}

}  // namespace

extern "C" {

rac_result_t rac_stt_transcribe_lifecycle_proto(const uint8_t* request_proto_bytes,
                                                size_t request_proto_size,
                                                rac_proto_buffer_t* out_result) {
    if (!out_result)
        return RAC_ERROR_NULL_POINTER;
#if !defined(RAC_HAVE_PROTOBUF)
    (void)request_proto_bytes;
    (void)request_proto_size;
    return feature_unavailable(out_result);
#else
    runanywhere::v1::STTTranscriptionRequest request;
    rac_result_t rc =
        parse_stt_request(request_proto_bytes, request_proto_size, &request, out_result);
    if (rc != RAC_SUCCESS)
        return rc;

    rac::lifecycle::LifecycleSttRef ref;
    rc = rac::lifecycle::acquire_lifecycle_stt(&ref);
    if (rc != RAC_SUCCESS) {
        return rac_proto_buffer_set_error(out_result, rc, "STT lifecycle model is not loaded");
    }

    rac_stt_options_t options = RAC_STT_OPTIONS_DEFAULT;
    if (request.has_options()) {
        rc = rac::foundation::rac_stt_options_from_proto(request.options(), &options);
        if (rc != RAC_SUCCESS) {
            rac::lifecycle::release_lifecycle_stt(&ref);
            return rac_proto_buffer_set_error(out_result, rc, "failed to convert STTOptions");
        }
    }
    if (request.has_options() && request.options().has_language() &&
        !request.options().language().empty()) {
        options.language = request.options().language().c_str();
        options.detect_language = RAC_FALSE;
    }
    if (request.audio().sample_rate() > 0) {
        options.sample_rate = request.audio().sample_rate();
    }
    if (request.audio().audio_format() != runanywhere::v1::AUDIO_FORMAT_UNSPECIFIED) {
        options.audio_format = c_audio_format(request.audio().audio_format());
    }

    const std::string& audio = request.audio().audio_data();
    rac_stt_service_t service{ref.ops, ref.impl, ref.model_id};
    rac_stt_result_t raw = {};

    const std::string transcription_id = generate_unique_id();
    publish_stt_lifecycle_event(runanywhere::v1::VOICE_EVENT_KIND_TRANSCRIPTION_STARTED,
                                transcription_id.c_str(), ref.model_id, nullptr, 0.0f, 0, 0, 0, 0,
                                options.language, options.sample_rate, nullptr,
                                ref.framework_name, /*is_streaming=*/false);

    const auto transcribe_start = std::chrono::steady_clock::now();
    rc = rac_stt_transcribe(&service, audio.data(), audio.size(), &options, &raw);
    const int64_t processing_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - transcribe_start)
                                      .count();
    if (rc != RAC_SUCCESS) {
        publish_stt_lifecycle_event(
            runanywhere::v1::VOICE_EVENT_KIND_STT_FAILED, transcription_id.c_str(), ref.model_id,
            nullptr, 0.0f, processing_ms, 0, 0, 0, options.language, options.sample_rate,
            rac_error_message(rc), ref.framework_name, /*is_streaming=*/false);
        rac::lifecycle::release_lifecycle_stt(&ref);
        return rac_proto_buffer_set_error(out_result, rc, rac_error_message(rc));
    }

    runanywhere::v1::STTOutput output;
    if (!rac::foundation::rac_stt_result_to_proto(&raw, &output)) {
        rac_stt_result_free(&raw);
        rac::lifecycle::release_lifecycle_stt(&ref);
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_ENCODING_ERROR,
                                          "failed to encode STTOutput");
    }
    // rac_stt_result_to_proto is a mechanical field copy, so an engine's own
    // no-speech marker ("[ Silence ]", "[BLANK_AUDIO]", "(wind)") arrives here
    // verbatim. Batch was the one transcription path that published it as a
    // transcript: every streaming path already routes through
    // transcript_for_display, which is why Live mode showed its honest empty
    // state while Batch rendered "[ Silence ]" in the same typography as real
    // speech — and counted it as three spoken words.
    const std::string spoken = rac::stt::transcript_for_display(raw.text);
    output.set_text(spoken);
    if (spoken.empty()) {
        // A transcript with no words cannot carry word timings; leaving the
        // marker's word spans behind would contradict the empty text.
        output.clear_words();
    }
    output.set_timestamp_ms(rac_get_current_time_ms());
    const int64_t duration_ms = request.audio().duration_ms() > 0
                                    ? request.audio().duration_ms()
                                    : estimate_audio_length_ms(audio.size(), options.sample_rate);
    output.set_duration_ms(duration_ms);
    auto* metadata = output.mutable_metadata();
    metadata->set_model_id(ref.model_id ? ref.model_id : "");

    // Word count and event text both come off the normalised transcript, so
    // telemetry stops reporting words for a silent recording too.
    const int32_t word_count = count_words(spoken.c_str());
    publish_stt_lifecycle_event(runanywhere::v1::VOICE_EVENT_KIND_STT_COMPLETED,
                                transcription_id.c_str(), ref.model_id, spoken.c_str(),
                                raw.confidence,
                                processing_ms, duration_ms, static_cast<int32_t>(audio.size()),
                                word_count, options.language, options.sample_rate,
                                nullptr, ref.framework_name, /*is_streaming=*/false);

    rc = copy_proto(output, out_result);
    rac_stt_result_free(&raw);
    rac::lifecycle::release_lifecycle_stt(&ref);
    return rc;
#endif
}

rac_result_t rac_stt_state_lifecycle_proto(rac_proto_buffer_t* out_result) {
    if (!out_result)
        return RAC_ERROR_NULL_POINTER;
#if !defined(RAC_HAVE_PROTOBUF)
    return feature_unavailable(out_result);
#else
    runanywhere::v1::STTServiceState state;

    rac::lifecycle::LifecycleSttRef ref;
    if (rac::lifecycle::acquire_lifecycle_stt(&ref) != RAC_SUCCESS) {
        state.set_is_ready(false);
        return copy_proto(state, out_result);
    }

    state.set_is_ready(true);
    if (ref.model_id) {
        state.set_current_model(ref.model_id);
    }
    state.set_supports_streaming(ref.ops && ref.ops->transcribe_stream != nullptr);

    if (ref.ops && ref.ops->get_languages) {
        char* json = nullptr;
        if (ref.ops->get_languages(ref.impl, &json) == RAC_SUCCESS && json) {
            // Engines emit a flat JSON string array (["en","es",...]); pull
            // out the quoted values without a JSON dependency.
            const char* p = json;
            while ((p = std::strchr(p, '"')) != nullptr) {
                const char* end = std::strchr(p + 1, '"');
                if (!end)
                    break;
                if (end > p + 1) {
                    state.add_supported_language_codes(std::string(p + 1, end));
                }
                p = end + 1;
            }
            std::free(json);
        }
    }

    rac::lifecycle::release_lifecycle_stt(&ref);
    return copy_proto(state, out_result);
#endif
}

rac_result_t rac_stt_transcribe_stream_lifecycle_proto(
    const uint8_t* request_proto_bytes, size_t request_proto_size,
    rac_stt_lifecycle_stream_event_callback_fn callback, void* user_data) {
    if (!callback) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
#if !defined(RAC_HAVE_PROTOBUF)
    (void)request_proto_bytes;
    (void)request_proto_size;
    (void)user_data;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    if (!valid_bytes(request_proto_bytes, request_proto_size)) {
        return RAC_ERROR_DECODING_ERROR;
    }

    runanywhere::v1::STTTranscriptionRequest request;
    if (!request.ParseFromArray(parse_data(request_proto_bytes, request_proto_size),
                                static_cast<int>(request_proto_size))) {
        return RAC_ERROR_DECODING_ERROR;
    }
    if (request.has_audio() && !request.audio().file_uri().empty()) {
        return RAC_ERROR_NOT_SUPPORTED;
    }
    if (!request.has_audio() || request.audio().audio_data().empty()) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    rac_result_t rc = normalize_stt_audio(request.mutable_audio());
    if (rc != RAC_SUCCESS) {
        return rc;
    }

    rac::lifecycle::LifecycleSttRef ref;
    rc = rac::lifecycle::acquire_lifecycle_stt(&ref);
    if (rc != RAC_SUCCESS) {
        return rc;
    }
    if (!ref.ops || !ref.ops->transcribe_stream) {
        rac::lifecycle::release_lifecycle_stt(&ref);
        return RAC_ERROR_NOT_SUPPORTED;
    }

    rac_stt_options_t options = RAC_STT_OPTIONS_DEFAULT;
    if (request.has_options()) {
        const rac_result_t convert_rc =
            rac::foundation::rac_stt_options_from_proto(request.options(), &options);
        if (convert_rc != RAC_SUCCESS) {
            rac::lifecycle::release_lifecycle_stt(&ref);
            return convert_rc;
        }
    }
    if (request.has_options() && request.options().has_language() &&
        !request.options().language().empty()) {
        options.language = request.options().language().c_str();
        options.detect_language = RAC_FALSE;
    }
    if (request.audio().sample_rate() > 0) {
        options.sample_rate = request.audio().sample_rate();
    }
    if (request.audio().audio_format() != runanywhere::v1::AUDIO_FORMAT_UNSPECIFIED) {
        options.audio_format = c_audio_format(request.audio().audio_format());
    }

    // Bridge context: forwards backend partial/final callbacks into
    // serialized STTStreamEvent envelopes via the caller's proto callback.
    struct StreamCtx {
        rac_stt_lifecycle_stream_event_callback_fn fn;
        void* user_data;
        std::string request_id;
        uint64_t next_seq;
        std::string language;
        size_t audio_size;
        int32_t sample_rate;
    };

    const std::string request_id =
        request.request_id().empty()
            ? std::string("stt-lifecycle-") + std::to_string(rac_get_current_time_ms())
            : request.request_id();

    const int32_t effective_sample_rate =
        options.sample_rate > 0 ? options.sample_rate : RAC_STT_DEFAULT_SAMPLE_RATE;

    std::string request_language;
    if (request.has_options() && request.options().has_language()) {
        request_language = request.options().language();
    }

    StreamCtx ctx{.fn = callback,
                  .user_data = user_data,
                  .request_id = request_id,
                  .next_seq = 1,
                  .language = request_language,
                  .audio_size = request.audio().audio_data().size(),
                  .sample_rate = effective_sample_rate};

    auto emit_event = [](const runanywhere::v1::STTStreamEvent& event,
                         rac_stt_lifecycle_stream_event_callback_fn fn, void* user_ctx) {
        const size_t size = event.ByteSizeLong();
        std::vector<uint8_t> bytes(size);
        if (size > 0 && !event.SerializeToArray(bytes.data(), static_cast<int>(size))) {
            return;
        }
        fn(bytes.empty() ? nullptr : bytes.data(), bytes.size(), user_ctx);
    };

    // Emit STARTED envelope before the backend call so SDK consumers can wire
    // their state machine (kind = STARTED, seq = 1).
    {
        runanywhere::v1::STTStreamEvent started;
        started.set_seq(ctx.next_seq++);
        started.set_timestamp_us(rac_get_current_time_ms() * 1000);
        started.set_request_id(ctx.request_id);
        started.set_kind(runanywhere::v1::STT_STREAM_EVENT_KIND_STARTED);
        emit_event(started, ctx.fn, ctx.user_data);
    }

    auto bridge = [](const char* partial_text, rac_bool_t is_final, void* opaque) {
        auto* c = static_cast<StreamCtx*>(opaque);
        // Same rule as the batch path: an engine no-speech marker is published
        // as empty text, never as words the speaker said.
        const std::string spoken = rac::stt::transcript_for_display(partial_text);
        runanywhere::v1::STTStreamEvent event;
        event.set_seq(c->next_seq++);
        event.set_timestamp_us(rac_get_current_time_ms() * 1000);
        event.set_request_id(c->request_id);
        event.set_kind(is_final == RAC_TRUE ? runanywhere::v1::STT_STREAM_EVENT_KIND_FINAL
                                            : runanywhere::v1::STT_STREAM_EVENT_KIND_PARTIAL);
        auto* partial = event.mutable_partial();
        if (partial_text) {
            partial->set_text(spoken);
        }
        partial->set_is_final(is_final == RAC_TRUE);
        if (!c->language.empty()) {
            partial->set_language(c->language);
        }
        if (is_final == RAC_TRUE) {
            auto* final_output = event.mutable_final_output();
            if (partial_text) {
                final_output->set_text(spoken);
            }
            if (!c->language.empty()) {
                final_output->set_language(c->language);
            }
            const int64_t audio_length_ms = estimate_audio_length_ms(c->audio_size, c->sample_rate);
            final_output->set_duration_ms(audio_length_ms);
        }
        const size_t size = event.ByteSizeLong();
        std::vector<uint8_t> bytes(size);
        if (size > 0 && !event.SerializeToArray(bytes.data(), static_cast<int>(size))) {
            return;
        }
        c->fn(bytes.empty() ? nullptr : bytes.data(), bytes.size(), c->user_data);
    };

    const std::string& audio = request.audio().audio_data();
    // Route through the service dispatch boundary so this stream is serialized
    // with Talk-mode and batch STT use of the same process-wide engine.
    rac_stt_service_t service{ref.ops, ref.impl, ref.model_id};
    rc = rac_stt_transcribe_stream(&service, audio.data(), audio.size(), &options, bridge, &ctx);
    if (rc != RAC_SUCCESS) {
        runanywhere::v1::STTStreamEvent error_event;
        error_event.set_seq(ctx.next_seq++);
        error_event.set_timestamp_us(rac_get_current_time_ms() * 1000);
        error_event.set_request_id(ctx.request_id);
        error_event.set_kind(runanywhere::v1::STT_STREAM_EVENT_KIND_ERROR);
        rac::foundation::populate_sdk_error(error_event.mutable_error(), rc);
        emit_event(error_event, ctx.fn, ctx.user_data);
    }
    rac::lifecycle::release_lifecycle_stt(&ref);
    return rc;
#endif
}

}  // extern "C"

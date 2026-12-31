/**
 * @file test_speech_proto_abi.cpp
 * @brief Generated-proto C ABI coverage for STT/TTS/VAD/VoiceAgent.
 */

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "features/vad/vad_activity_internal.h"
#include "features/voice_agent/voice_agent_internal.h"
#include "rac/core/rac_error.h"
#include "rac/features/llm/rac_llm_component.h"
#include "rac/features/llm/rac_llm_service.h"
#include "rac/features/stt/rac_stt_component.h"
#include "rac/features/stt/rac_stt_proto_adapters.h"
#include "rac/features/stt/rac_stt_service.h"
#include "rac/features/tts/rac_tts_component.h"
#include "rac/features/tts/rac_tts_service.h"
#include "rac/features/vad/rac_vad_component.h"
#include "rac/features/vad/rac_vad_service.h"
#include "rac/features/voice_agent/rac_voice_agent.h"
#include "rac/features/voice_agent/rac_voice_event_abi.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/telemetry/rac_telemetry_manager.h"
#include "rac/plugin/rac_engine_vtable.h"
#include "rac/plugin/rac_plugin_entry.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "sdk_events.pb.h"
#include "stt_options.pb.h"
#include "tts_options.pb.h"
#include "vad_options.pb.h"
#include "voice_agent_service.pb.h"
#include "voice_events.pb.h"

#include <google/protobuf/descriptor.h>
#endif

namespace {

int test_count = 0;
int fail_count = 0;

#define CHECK(cond, label)                                                                       \
    do {                                                                                         \
        ++test_count;                                                                            \
        if ((cond)) {                                                                            \
            std::fprintf(stdout, "  ok:   %s\n", label);                                         \
        } else {                                                                                 \
            ++fail_count;                                                                        \
            std::fprintf(stderr, "  FAIL: %s (%s:%d) - %s\n", label, __FILE__, __LINE__, #cond); \
        }                                                                                        \
    } while (0)

#if defined(RAC_HAVE_PROTOBUF)

char* dup_cstr(const char* text) {
    if (!text)
        return nullptr;
    const size_t len = std::strlen(text);
    auto* out = static_cast<char*>(std::malloc(len + 1));
    if (!out)
        return nullptr;
    std::memcpy(out, text, len + 1);
    return out;
}

template <typename T>
bool serialize(const T& message, std::vector<uint8_t>* out) {
    out->resize(message.ByteSizeLong());
    return out->empty() || message.SerializeToArray(out->data(), static_cast<int>(out->size()));
}

template <typename T>
bool parse_buffer(const rac_proto_buffer_t& buffer, T* out) {
    return buffer.status == RAC_SUCCESS &&
           out->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
}

// Load mock STT/LLM/TTS into a standalone voice agent through the proto compose
// path. Replaces the retired legacy `rac_voice_agent_load_{stt,llm,tts}` setup
// helpers: selecting a modality sets its `*_model_path` so `config_from_proto`
// loads it, and `initialize_proto` runs the full VAD+STT+LLM+TTS init sequence.
void init_mock_voice_agent(rac_voice_agent_handle_t agent, bool stt, bool llm, bool tts) {
    // stt_model_name / llm_model_name / tts_voice_name were deleted from
    // VoiceAgentComposeConfig: id (resolved via the model registry) and path
    // (the escape hatch for a self-staged artifact) are the sole selectors now.
    runanywhere::v1::VoiceAgentComposeConfig cfg;
    if (stt) {
        cfg.set_stt_model_path("mock-stt");
        cfg.set_stt_model_id("mock-stt");
    }
    if (llm) {
        cfg.set_llm_model_path("mock-llm");
        cfg.set_llm_model_id("mock-llm");
    }
    if (tts) {
        cfg.set_tts_voice_path("mock-tts");
        cfg.set_tts_voice_id("mock-voice");
    }
    std::vector<uint8_t> bytes;
    serialize(cfg, &bytes);
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_voice_agent_initialize_proto(agent, bytes.data(), bytes.size(), &out);
    rac_proto_buffer_free(&out);
}

int test_tts_stream_event_shape() {
    const google::protobuf::FileDescriptor* file =
        runanywhere::v1::TTSSynthesisRequest::descriptor()->file();

    const google::protobuf::EnumDescriptor* kind = file->FindEnumTypeByName("TTSStreamEventKind");
    CHECK(kind != nullptr, "TTS stream event kind enum exists");
    if (kind) {
        CHECK(kind->FindValueByName("TTS_STREAM_EVENT_KIND_AUDIO_CHUNK") != nullptr,
              "TTS stream supports audio chunk events");
        // PROGRESS was reserved (never emitted by any backend); dropped from
        // the enum in the API-simplification pass.
    }

    const google::protobuf::Descriptor* event = runanywhere::v1::TTSStreamEvent::descriptor();
    CHECK(event->FindFieldByName("output") != nullptr,
          "TTS stream event carries audio output chunks");
    // `progress` was reserved (dead field, never populated) and is gone.

    return 0;
}

struct MockStt {
    bool initialized{false};
};

struct MockTts {
    bool initialized{false};
};

struct MockVad {
    float threshold{0.5f};
    bool active{false};
    bool speech{false};
};

struct MockLlm {
    bool initialized{false};
};

std::string g_mock_llm_response = "assistant mock";
std::string g_last_tts_input;
std::atomic<int> g_stt_active_calls{0};
std::atomic<int> g_stt_max_active_calls{0};
std::atomic<int> g_stt_delay_ms{0};
MockVad* g_last_mock_vad{nullptr};
std::mutex g_llm_cancel_mutex;
std::condition_variable g_llm_cancel_cv;
bool g_llm_block_until_cancel{false};
bool g_llm_generate_entered{false};
bool g_llm_cancel_requested{false};
std::atomic<int> g_llm_cancel_calls{0};

rac_result_t mock_stt_create(const char*, const char*, void** out_impl) {
    *out_impl = new MockStt();
    return RAC_SUCCESS;
}

rac_result_t mock_stt_initialize(void* impl, const char*) {
    static_cast<MockStt*>(impl)->initialized = true;
    return RAC_SUCCESS;
}

rac_result_t mock_stt_transcribe(void* impl, const void* audio_data, size_t audio_size,
                                 const rac_stt_options_t*, rac_stt_result_t* out_result) {
    if (!impl || !audio_data || audio_size == 0 || !out_result)
        return RAC_ERROR_INVALID_ARGUMENT;
    const int active = g_stt_active_calls.fetch_add(1) + 1;
    int observed = g_stt_max_active_calls.load();
    while (active > observed && !g_stt_max_active_calls.compare_exchange_weak(observed, active)) {}
    const int delay_ms = g_stt_delay_ms.load();
    if (delay_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
    out_result->text = dup_cstr("hello mock");
    out_result->detected_language = dup_cstr("en");
    out_result->confidence = 0.87f;
    out_result->processing_time_ms = 12;
    g_stt_active_calls.fetch_sub(1);
    return out_result->text ? RAC_SUCCESS : RAC_ERROR_OUT_OF_MEMORY;
}

rac_result_t mock_stt_stream(void*, const void*, size_t, const rac_stt_options_t*,
                             rac_stt_stream_callback_t callback, void* user_data) {
    callback("hello", RAC_FALSE, user_data);
    callback("hello mock", RAC_TRUE, user_data);
    return RAC_SUCCESS;
}

rac_result_t mock_stt_info(void*, rac_stt_info_t* out_info) {
    out_info->is_ready = RAC_TRUE;
    out_info->current_model = "mock-stt";
    out_info->supports_streaming = RAC_TRUE;
    return RAC_SUCCESS;
}

void mock_stt_destroy(void* impl) {
    delete static_cast<MockStt*>(impl);
}

rac_result_t mock_tts_create(const char*, const char*, void** out_impl) {
    *out_impl = new MockTts();
    return RAC_SUCCESS;
}

rac_result_t mock_tts_initialize(void* impl) {
    static_cast<MockTts*>(impl)->initialized = true;
    return RAC_SUCCESS;
}

rac_result_t mock_tts_synthesize(void* impl, const char* text, const rac_tts_options_t*,
                                 rac_tts_result_t* out_result) {
    if (!impl || !text || !out_result)
        return RAC_ERROR_INVALID_ARGUMENT;
    g_last_tts_input = text;
    constexpr float samples[] = {0.0f, 0.25f, -0.25f, 0.0f};
    out_result->audio_size = sizeof(samples);
    out_result->audio_data = std::malloc(out_result->audio_size);
    if (!out_result->audio_data)
        return RAC_ERROR_OUT_OF_MEMORY;
    std::memcpy(out_result->audio_data, samples, sizeof(samples));
    out_result->audio_format = RAC_AUDIO_FORMAT_PCM;
    out_result->sample_rate = 1000;
    out_result->duration_ms = 1234;
    out_result->processing_time_ms = 7;
    return RAC_SUCCESS;
}

rac_result_t mock_tts_stream(void*, const char*, const rac_tts_options_t*,
                             rac_tts_stream_callback_t callback, void* user_data) {
    constexpr float samples[] = {0.0f, 0.1f};
    callback(samples, sizeof(samples), user_data);
    return RAC_SUCCESS;
}

rac_result_t mock_tts_info(void*, rac_tts_info_t* out_info) {
    static const char* voices[] = {"mock-voice"};
    out_info->is_ready = RAC_TRUE;
    out_info->is_synthesizing = RAC_FALSE;
    out_info->available_voices = voices;
    out_info->num_voices = 1;
    return RAC_SUCCESS;
}

void mock_tts_destroy(void* impl) {
    delete static_cast<MockTts*>(impl);
}

rac_result_t mock_vad_create(const char*, const char*, void** out_impl) {
    g_last_mock_vad = new MockVad();
    *out_impl = g_last_mock_vad;
    return RAC_SUCCESS;
}

rac_result_t mock_vad_initialize(void*, const char*) {
    return RAC_SUCCESS;
}

rac_result_t mock_vad_start(void* impl) {
    static_cast<MockVad*>(impl)->active = true;
    return RAC_SUCCESS;
}

rac_result_t mock_vad_stop(void* impl) {
    static_cast<MockVad*>(impl)->active = false;
    return RAC_SUCCESS;
}

rac_result_t mock_vad_reset(void* impl) {
    static_cast<MockVad*>(impl)->speech = false;
    return RAC_SUCCESS;
}

rac_result_t mock_vad_set_threshold(void* impl, float threshold) {
    static_cast<MockVad*>(impl)->threshold = threshold;
    return RAC_SUCCESS;
}

rac_bool_t mock_vad_is_speech_active(void* impl) {
    return static_cast<MockVad*>(impl)->speech ? RAC_TRUE : RAC_FALSE;
}

rac_result_t mock_vad_process(void* impl, const float* samples, size_t num_samples,
                              rac_bool_t* out_is_speech) {
    auto* vad = static_cast<MockVad*>(impl);
    float sum = 0.0f;
    for (size_t i = 0; i < num_samples; ++i)
        sum += std::fabs(samples[i]);
    vad->speech = num_samples > 0 && (sum / static_cast<float>(num_samples)) > vad->threshold;
    *out_is_speech = vad->speech ? RAC_TRUE : RAC_FALSE;
    return RAC_SUCCESS;
}

void mock_vad_destroy(void* impl) {
    delete static_cast<MockVad*>(impl);
    if (g_last_mock_vad == impl) {
        g_last_mock_vad = nullptr;
    }
}

rac_result_t mock_llm_create(const char*, const char*, void** out_impl) {
    *out_impl = new MockLlm();
    return RAC_SUCCESS;
}

rac_result_t mock_llm_initialize(void* impl, const char*) {
    static_cast<MockLlm*>(impl)->initialized = true;
    return RAC_SUCCESS;
}

rac_result_t mock_llm_generate(void*, const char* prompt, const rac_llm_options_t*,
                               rac_llm_result_t* out_result) {
    if (!prompt || !out_result)
        return RAC_ERROR_INVALID_ARGUMENT;
    {
        std::unique_lock<std::mutex> lock(g_llm_cancel_mutex);
        if (g_llm_block_until_cancel) {
            g_llm_generate_entered = true;
            g_llm_cancel_cv.notify_all();
            g_llm_cancel_cv.wait(lock, [] { return g_llm_cancel_requested; });
            return RAC_ERROR_CANCELLED;
        }
    }
    out_result->text = dup_cstr(g_mock_llm_response.c_str());
    out_result->prompt_tokens = 2;
    out_result->completion_tokens = 2;
    out_result->total_tokens = 4;
    out_result->total_time_ms = 9;
    return out_result->text ? RAC_SUCCESS : RAC_ERROR_OUT_OF_MEMORY;
}

rac_result_t mock_llm_cancel(void*) {
    {
        std::lock_guard<std::mutex> lock(g_llm_cancel_mutex);
        g_llm_cancel_requested = true;
    }
    g_llm_cancel_calls.fetch_add(1);
    g_llm_cancel_cv.notify_all();
    return RAC_SUCCESS;
}

void mock_llm_destroy(void* impl) {
    delete static_cast<MockLlm*>(impl);
}

rac_stt_service_ops_t g_stt_ops{};
rac_tts_service_ops_t g_tts_ops{};
rac_vad_service_ops_t g_vad_ops{};
rac_llm_service_ops_t g_llm_ops{};
rac_engine_vtable_t g_speech_vtable{};
rac_engine_vtable_t g_llm_vtable{};
const rac_runtime_id_t k_cpu_runtime[] = {RAC_RUNTIME_CPU};

void install_mock_plugin() {
    g_stt_ops.create = mock_stt_create;
    g_stt_ops.initialize = mock_stt_initialize;
    g_stt_ops.transcribe = mock_stt_transcribe;
    g_stt_ops.transcribe_stream = mock_stt_stream;
    g_stt_ops.get_info = mock_stt_info;
    g_stt_ops.destroy = mock_stt_destroy;

    g_tts_ops.create = mock_tts_create;
    g_tts_ops.initialize = mock_tts_initialize;
    g_tts_ops.synthesize = mock_tts_synthesize;
    g_tts_ops.synthesize_stream = mock_tts_stream;
    g_tts_ops.get_info = mock_tts_info;
    g_tts_ops.destroy = mock_tts_destroy;

    g_vad_ops.create = mock_vad_create;
    g_vad_ops.initialize = mock_vad_initialize;
    g_vad_ops.start = mock_vad_start;
    g_vad_ops.stop = mock_vad_stop;
    g_vad_ops.reset = mock_vad_reset;
    g_vad_ops.set_threshold = mock_vad_set_threshold;
    g_vad_ops.is_speech_active = mock_vad_is_speech_active;
    g_vad_ops.process = mock_vad_process;
    g_vad_ops.destroy = mock_vad_destroy;

    g_llm_ops.create = mock_llm_create;
    g_llm_ops.initialize = mock_llm_initialize;
    g_llm_ops.generate = mock_llm_generate;
    g_llm_ops.cancel = mock_llm_cancel;
    g_llm_ops.destroy = mock_llm_destroy;

    g_speech_vtable = {};
    g_speech_vtable.metadata.abi_version = RAC_PLUGIN_API_VERSION;
    g_speech_vtable.metadata.name = "sherpa";
    g_speech_vtable.metadata.display_name = "CPP10A Mock Speech";
    g_speech_vtable.metadata.engine_version = "0.0.0";
    g_speech_vtable.metadata.priority = 10000;
    g_speech_vtable.metadata.runtimes = k_cpu_runtime;
    g_speech_vtable.metadata.runtimes_count = 1;
    g_speech_vtable.stt_ops = &g_stt_ops;
    g_speech_vtable.tts_ops = &g_tts_ops;
    g_speech_vtable.vad_ops = &g_vad_ops;

    g_llm_vtable = {};
    g_llm_vtable.metadata.abi_version = RAC_PLUGIN_API_VERSION;
    g_llm_vtable.metadata.name = "llamacpp";
    g_llm_vtable.metadata.display_name = "CPP10A Mock LLM";
    g_llm_vtable.metadata.engine_version = "0.0.0";
    g_llm_vtable.metadata.priority = 10000;
    g_llm_vtable.metadata.runtimes = k_cpu_runtime;
    g_llm_vtable.metadata.runtimes_count = 1;
    g_llm_vtable.llm_ops = &g_llm_ops;

    (void)rac_plugin_unregister("llamacpp");
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("sherpa");
    CHECK(rac_plugin_register(&g_speech_vtable) == RAC_SUCCESS, "mock speech plugin registers");
    CHECK(rac_plugin_register(&g_llm_vtable) == RAC_SUCCESS, "mock LLM plugin registers");
}

int test_stt_service_serializes_shared_engine() {
    MockStt impl;
    rac_stt_service_t service{&g_stt_ops, &impl, "shared-whisper"};
    const int16_t audio[] = {0, 1, 2, 3};
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> successful_calls{0};
    g_stt_active_calls = 0;
    g_stt_max_active_calls = 0;
    g_stt_delay_ms = 40;

    auto transcribe = [&]() {
        ready.fetch_add(1);
        while (!go.load()) {
            std::this_thread::yield();
        }
        rac_stt_result_t result{};
        if (rac_stt_transcribe(&service, audio, sizeof(audio), nullptr, &result) == RAC_SUCCESS) {
            successful_calls.fetch_add(1);
        }
        rac_stt_result_free(&result);
    };
    std::thread first(transcribe);
    std::thread second(transcribe);
    while (ready.load() != 2) {
        std::this_thread::yield();
    }
    go = true;
    first.join();
    second.join();
    g_stt_delay_ms = 0;

    CHECK(successful_calls.load() == 2, "concurrent STT service calls succeed");
    CHECK(g_stt_max_active_calls.load() == 1,
          "STT service serializes Talk and Transcription access to one engine");
    return 0;
}

bool poll_sdk_until_failure() {
    for (int i = 0; i < 24; ++i) {
        rac_proto_buffer_t event;
        rac_proto_buffer_init(&event);
        if (rac_sdk_event_poll(&event) != RAC_SUCCESS)
            return false;
        runanywhere::v1::SDKEvent decoded;
        const bool ok = decoded.ParseFromArray(event.data, static_cast<int>(event.size));
        rac_proto_buffer_free(&event);
        // FailureEvent was deleted: a failure is any event whose envelope
        // `error` is set, not a separate oneof arm.
        if (ok && decoded.has_error())
            return true;
    }
    return false;
}

int test_parse_failure_and_missing_component() {
    rac_sdk_event_clear_queue();
    rac_handle_t stt = nullptr;
    CHECK(rac_stt_component_create(&stt) == RAC_SUCCESS, "STT component creates");
    const int16_t audio[] = {0, 1, 2, 3};
    const uint8_t bad[] = {0xff, 0xff, 0xff};

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_stt_component_transcribe_proto(stt, bad, sizeof(bad), &out);
    CHECK(rc == RAC_ERROR_DECODING_ERROR, "STT proto parse failure returns decoding error");
    CHECK(out.status == RAC_ERROR_DECODING_ERROR, "parse failure marks output error");
    rac_proto_buffer_free(&out);

    runanywhere::v1::STTTranscriptionRequest request;
    request.mutable_audio()->set_audio_data(audio, sizeof(audio));
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "STTTranscriptionRequest serializes");
    rac_proto_buffer_init(&out);
    rc = rac_stt_component_transcribe_proto(stt, bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_ERROR_NOT_INITIALIZED, "missing STT lifecycle component fails");
    CHECK(out.status == RAC_ERROR_NOT_INITIALIZED, "missing STT marks output error");
    CHECK(poll_sdk_until_failure(), "missing STT publishes failure SDKEvent");
    rac_proto_buffer_free(&out);
    rac_stt_component_destroy(stt);
    return 0;
}

int test_mocked_stt() {
    rac_handle_t stt = nullptr;
    CHECK(rac_stt_component_create(&stt) == RAC_SUCCESS, "mock STT component creates");
    CHECK(rac_stt_component_load_model(stt, "mock-stt", "mock-stt", "Mock STT") == RAC_SUCCESS,
          "mock STT model loads");

    const int16_t audio[] = {0, 1, 2, 3};
    runanywhere::v1::STTTranscriptionRequest request;
    request.mutable_options()->set_language("en");
    request.mutable_audio()->set_audio_data(audio, sizeof(audio));
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "STTTranscriptionRequest serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_stt_component_transcribe_proto(stt, bytes.data(), bytes.size(), &out);
    runanywhere::v1::STTOutput result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result), "STTOutput parses");
    CHECK(result.text() == "hello mock", "STTOutput text matches mock");
    CHECK(result.metadata().processing_time_ms() == 12, "STT metadata uses milliseconds");
    rac_proto_buffer_free(&out);

    struct SttEvents {
        int count{0};
        bool saw_started{false};
        bool saw_final{false};
        bool valid_envelope{true};
    } events;
    auto stream_cb = [](const uint8_t* data, size_t size, void* user_data) {
        auto* p = static_cast<SttEvents*>(user_data);
        runanywhere::v1::STTStreamEvent event;
        if (event.ParseFromArray(data, static_cast<int>(size))) {
            p->count++;
            p->valid_envelope = p->valid_envelope && event.seq() > 0 && event.timestamp_us() > 0 &&
                                !event.request_id().empty();
            p->saw_started =
                p->saw_started || event.kind() == runanywhere::v1::STT_STREAM_EVENT_KIND_STARTED;
            p->saw_final =
                p->saw_final || (event.kind() == runanywhere::v1::STT_STREAM_EVENT_KIND_FINAL &&
                                 event.has_partial() && event.partial().is_final());
        }
    };
    rc = rac_stt_component_transcribe_stream_proto(stt, bytes.data(), bytes.size(), stream_cb,
                                                   &events);
    CHECK(rc == RAC_SUCCESS && events.count == 3 && events.saw_started && events.saw_final &&
              events.valid_envelope,
          "STT stream emits generated STTStreamEvent envelopes");
    rac_stt_component_destroy(stt);
    return 0;
}

int test_mocked_tts() {
    rac_handle_t tts = nullptr;
    CHECK(rac_tts_component_create(&tts) == RAC_SUCCESS, "mock TTS component creates");
    CHECK(rac_tts_component_load_voice(tts, "mock-tts", "mock-voice", "Mock Voice") == RAC_SUCCESS,
          "mock TTS voice loads");

    int voices = 0;
    auto voice_cb = [](const uint8_t* data, size_t size, void* user_data) {
        auto* count = static_cast<int*>(user_data);
        runanywhere::v1::TTSVoiceInfo voice;
        if (voice.ParseFromArray(data, static_cast<int>(size)) && voice.id() == "mock-voice") {
            ++(*count);
        }
    };
    CHECK(rac_tts_component_list_voices_proto(tts, voice_cb, &voices) == RAC_SUCCESS && voices == 1,
          "TTS voices enumerate as proto messages");

    runanywhere::v1::TTSOptions options;
    options.set_language_code("en-US");
    std::vector<uint8_t> bytes;
    CHECK(serialize(options, &bytes), "TTSOptions serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_tts_component_synthesize_proto(tts, "hello", bytes.data(), bytes.size(), &out);
    runanywhere::v1::TTSOutput result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result), "TTSOutput parses");
    CHECK(result.duration_ms() == 1234, "TTS duration remains milliseconds");
    // TTSSynthesisMetadata.audio_duration_ms was reserved: it always equalled
    // the parent TTSOutput.duration_ms, already checked above.
    rac_proto_buffer_free(&out);

    int chunks = 0;
    auto chunk_cb = [](const uint8_t* data, size_t size, void* user_data) {
        auto* count = static_cast<int*>(user_data);
        runanywhere::v1::TTSOutput output;
        if (output.ParseFromArray(data, static_cast<int>(size)) && !output.audio_data().empty()) {
            ++(*count);
        }
    };
    rc = rac_tts_component_synthesize_stream_proto(tts, "hello", bytes.data(), bytes.size(),
                                                   chunk_cb, &chunks);
    CHECK(rc == RAC_SUCCESS && chunks == 1, "TTS stream emits proto chunks");
    rac_tts_component_destroy(tts);
    return 0;
}

int test_mocked_vad_and_activity() {
    rac_sdk_event_clear_queue();
    rac_handle_t vad = nullptr;
    CHECK(rac_vad_component_create(&vad) == RAC_SUCCESS, "mock VAD component creates");
    CHECK(rac_vad_component_load_model(vad, "mock-vad", "mock-vad", "Mock VAD") == RAC_SUCCESS,
          "mock VAD model loads");
    CHECK(g_last_mock_vad && g_last_mock_vad->active,
          "VAD load starts the model detector");
    CHECK(rac_vad_component_get_energy_threshold(vad) == 0.5f,
          "model VAD reports its detector threshold");
    CHECK(rac_vad_component_set_energy_threshold(vad, 0.2f) == RAC_SUCCESS &&
              g_last_mock_vad->threshold == 0.2f,
          "model VAD threshold routes to the backend");
    CHECK(rac_vad_component_stop(vad) == RAC_SUCCESS && !g_last_mock_vad->active,
          "VAD stop routes to the model backend");
    CHECK(rac_vad_component_start(vad) == RAC_SUCCESS && g_last_mock_vad->active,
          "VAD start routes to the model backend");

    const float speech[] = {0.3f, 0.4f, 0.5f, 0.6f};
    runanywhere::v1::VADProcessRequest vad_request;
    vad_request.mutable_options()->set_activation_threshold(0.1f);
    vad_request.mutable_audio()->set_audio_data(speech, sizeof(speech));
    vad_request.mutable_audio()->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE);
    std::vector<uint8_t> bytes;
    CHECK(serialize(vad_request, &bytes), "VADProcessRequest serializes");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_vad_component_process_proto(vad, bytes.data(), bytes.size(), &out);
    runanywhere::v1::VADResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result), "VADResult parses");
    CHECK(result.is_speech(), "mock VAD detects speech");
    CHECK(rac_vad_component_get_energy_threshold(vad) == 0.2f &&
              g_last_mock_vad->threshold == 0.2f,
          "per-call model threshold override is restored");
    CHECK(rac_vad_component_is_speech_active(vad) == RAC_TRUE,
          "model VAD active-state query routes to the backend");
    CHECK(rac_vad_component_reset(vad) == RAC_SUCCESS &&
              rac_vad_component_is_speech_active(vad) == RAC_FALSE,
          "VAD reset routes to the model backend");
    rac_proto_buffer_free(&out);

    rac_proto_buffer_init(&out);
    rc = rac_vad_component_get_statistics_proto(vad, &out);
    runanywhere::v1::VADStatistics stats;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &stats), "VADStatistics parses");
    rac_proto_buffer_free(&out);

    bool saw_vad_event = false;
    for (int i = 0; i < 12; ++i) {
        rac_proto_buffer_t event;
        rac_proto_buffer_init(&event);
        if (rac_sdk_event_poll(&event) != RAC_SUCCESS)
            break;
        runanywhere::v1::SDKEvent decoded;
        if (decoded.ParseFromArray(event.data, static_cast<int>(event.size)) &&
            decoded.has_voice_pipeline() && decoded.voice_pipeline().has_vad()) {
            saw_vad_event = true;
        }
        rac_proto_buffer_free(&event);
    }
    CHECK(saw_vad_event, "VAD process publishes canonical SDKEvent VoiceEvent bytes");
    rac_vad_component_destroy(vad);

    rac_handle_t threshold_vad = nullptr;
    CHECK(rac_vad_component_create(&threshold_vad) == RAC_SUCCESS,
          "threshold VAD component creates");
    runanywhere::v1::VADConfiguration threshold_config;
    threshold_config.set_sample_rate(16000);
    threshold_config.set_activation_threshold(0.0f);
    std::vector<uint8_t> threshold_bytes;
    CHECK(serialize(threshold_config, &threshold_bytes),
          "zero-threshold VADConfiguration serializes");
    CHECK(rac_vad_component_configure_proto(threshold_vad, threshold_bytes.data(),
                                            threshold_bytes.size()) == RAC_SUCCESS,
          "zero-threshold VAD configure proto succeeds");
    CHECK(rac_vad_component_get_energy_threshold(threshold_vad) == 0.0f,
          "explicit 0.0 activation_threshold reaches the detector");
    threshold_config.clear_activation_threshold();
    CHECK(serialize(threshold_config, &threshold_bytes),
          "unset-threshold VADConfiguration serializes");
    CHECK(rac_vad_component_configure_proto(threshold_vad, threshold_bytes.data(),
                                            threshold_bytes.size()) == RAC_SUCCESS,
          "unset-threshold VAD configure proto succeeds");
    CHECK(rac_vad_component_get_energy_threshold(threshold_vad) == RAC_VAD_DEFAULT_ENERGY_THRESHOLD,
          "unset activation_threshold falls back to the default");

    const float invalid_thresholds[] = {std::nanf(""), INFINITY, -0.1f, 1.5f};
    for (const float invalid : invalid_thresholds) {
        threshold_config.set_activation_threshold(invalid);
        CHECK(serialize(threshold_config, &threshold_bytes),
              "invalid-threshold VADConfiguration serializes");
        CHECK(rac_vad_component_configure_proto(threshold_vad, threshold_bytes.data(),
                                                threshold_bytes.size()) ==
                  RAC_ERROR_INVALID_PARAMETER,
              "component configure rejects a NaN or out-of-range activation_threshold");
        CHECK(rac_vad_component_set_energy_threshold(threshold_vad, invalid) ==
                  RAC_ERROR_INVALID_PARAMETER,
              "set_energy_threshold rejects a NaN or out-of-range threshold");
        rac_proto_buffer_t rejected;
        rac_proto_buffer_init(&rejected);
        CHECK(rac_vad_configure_lifecycle_proto(threshold_bytes.data(), threshold_bytes.size(),
                                                &rejected) == RAC_ERROR_INVALID_PARAMETER,
              "lifecycle configure rejects a NaN or out-of-range activation_threshold");
        rac_proto_buffer_free(&rejected);
    }
    CHECK(rac_vad_component_get_energy_threshold(threshold_vad) == RAC_VAD_DEFAULT_ENERGY_THRESHOLD,
          "a rejected activation_threshold leaves the configured threshold untouched");

    threshold_config.set_activation_threshold(0.0f);
    CHECK(serialize(threshold_config, &threshold_bytes),
          "zero-threshold VADConfiguration serializes");
    CHECK(rac_vad_component_configure_proto(threshold_vad, threshold_bytes.data(),
                                            threshold_bytes.size()) == RAC_SUCCESS &&
              rac_vad_component_initialize(threshold_vad) == RAC_SUCCESS,
          "zero-threshold VAD configures and initializes");
    const float quiet[] = {0.001f, -0.001f, 0.001f, -0.001f};
    runanywhere::v1::VADProcessRequest quiet_request;
    quiet_request.mutable_audio()->set_audio_data(quiet, sizeof(quiet));
    quiet_request.mutable_audio()->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE);
    std::vector<uint8_t> quiet_bytes;
    CHECK(serialize(quiet_request, &quiet_bytes), "quiet VADProcessRequest serializes");
    rac_proto_buffer_t quiet_out;
    rac_proto_buffer_init(&quiet_out);
    runanywhere::v1::VADResult quiet_result;
    CHECK(rac_vad_component_process_proto(threshold_vad, quiet_bytes.data(), quiet_bytes.size(),
                                          &quiet_out) == RAC_SUCCESS &&
              parse_buffer(quiet_out, &quiet_result),
          "zero-threshold VAD processes a quiet frame");
    CHECK(quiet_result.probability() == (quiet_result.is_speech() ? 1.0f : 0.0f),
          "confidence is computed against the configured 0.0 threshold, not the default");
    rac_proto_buffer_free(&quiet_out);

    quiet_request.mutable_options()->set_activation_threshold(std::nanf(""));
    CHECK(serialize(quiet_request, &quiet_bytes), "NaN-override VADProcessRequest serializes");
    rac_proto_buffer_init(&quiet_out);
    CHECK(rac_vad_component_process_proto(threshold_vad, quiet_bytes.data(), quiet_bytes.size(),
                                          &quiet_out) == RAC_ERROR_INVALID_PARAMETER,
          "component process rejects a NaN activation_threshold override");
    rac_proto_buffer_free(&quiet_out);
    rac_proto_buffer_init(&quiet_out);
    CHECK(rac_vad_process_lifecycle_proto(quiet_bytes.data(), quiet_bytes.size(), &quiet_out) ==
              RAC_ERROR_INVALID_PARAMETER,
          "lifecycle process rejects a NaN activation_threshold override");
    rac_proto_buffer_free(&quiet_out);
    rac_vad_component_destroy(threshold_vad);

    rac_handle_t energy_vad = nullptr;
    CHECK(rac_vad_component_create(&energy_vad) == RAC_SUCCESS, "energy VAD component creates");
    runanywhere::v1::VADConfiguration config;
    config.set_sample_rate(16000);
    config.set_frame_length_ms(100);
    config.set_activation_threshold(0.01f);
    std::vector<uint8_t> config_bytes;
    CHECK(serialize(config, &config_bytes), "VADConfiguration serializes");
    CHECK(rac_vad_component_configure_proto(energy_vad, config_bytes.data(), config_bytes.size()) ==
              RAC_SUCCESS,
          "VAD configure proto succeeds");
    int activity_count = 0;
    auto activity_cb = [](const uint8_t* data, size_t size, void* user_data) {
        auto* count = static_cast<int*>(user_data);
        runanywhere::v1::VADStreamEvent event;
        if (event.ParseFromArray(data, static_cast<int>(size)) &&
            event.kind() == runanywhere::v1::VAD_STREAM_EVENT_KIND_SPEECH_ACTIVITY &&
            event.has_activity() &&
            event.activity().event_type() == runanywhere::v1::SPEECH_ACTIVITY_KIND_SPEECH_STARTED &&
            event.seq() > 0 && event.timestamp_us() > 0 && !event.request_id().empty()) {
            ++(*count);
        }
    };
    CHECK(rac_vad_component_set_activity_proto_callback(energy_vad, activity_cb, &activity_count) ==
              RAC_SUCCESS,
          "VAD activity proto callback registers");
    CHECK(rac_vad_component_initialize(energy_vad) == RAC_SUCCESS, "energy VAD initializes");
    std::vector<float> silence(1600, 0.0f);
    rac_bool_t is_speech = RAC_FALSE;
    for (int i = 0; i < 20; ++i) {
        (void)rac_vad_component_process(energy_vad, silence.data(), silence.size(), &is_speech);
    }
    std::vector<float> loud(1600, 0.5f);
    (void)rac_vad_component_process(energy_vad, loud.data(), loud.size(), &is_speech);
    CHECK(activity_count >= 1, "VAD activity callback emits VADStreamEvent bytes");
    rac_vad_component_destroy(energy_vad);
    return 0;
}

struct VoiceCapture {
    std::vector<runanywhere::v1::VoiceEvent> events;
};

void voice_callback(const uint8_t* data, size_t size, void* user_data) {
    auto* capture = static_cast<VoiceCapture*>(user_data);
    runanywhere::v1::VoiceEvent event;
    if (event.ParseFromArray(data, static_cast<int>(size))) {
        capture->events.push_back(event);
    }
}

bool saw_turn_kind(const VoiceCapture& capture, runanywhere::v1::TurnLifecycleEventKind kind) {
    for (const auto& event : capture.events) {
        if (event.has_turn_lifecycle() && event.turn_lifecycle().kind() == kind) {
            return true;
        }
    }
    return false;
}

struct VadActivityCounts {
    int started = 0;
    int ended = 0;
};

// Calibration takes 20 frames; after it, one loud frame starts speech.
void calibrate_then_speak(rac_handle_t vad) {
    const std::vector<float> silence(1600, 0.0f);
    const std::vector<float> loud(1600, 0.5f);
    rac_bool_t is_speech = RAC_FALSE;
    for (int i = 0; i < 20; ++i) {
        (void)rac_vad_component_process(vad, silence.data(), silence.size(), &is_speech);
    }
    (void)rac_vad_component_process(vad, loud.data(), loud.size(), &is_speech);
}

int test_vad_reconfigure_after_initialize() {
    rac_voice_agent_handle_t agent = nullptr;
    CHECK(rac_voice_agent_create_standalone(&agent) == RAC_SUCCESS, "reconfigure agent creates");
    rac_voice_agent_config_t agent_config = RAC_VOICE_AGENT_CONFIG_DEFAULT;
    agent_config.vad_config.energy_threshold = 0.25f;
    CHECK(rac_voice_agent_initialize(agent, &agent_config) == RAC_SUCCESS &&
              rac_vad_component_get_energy_threshold(agent->vad_handle) == 0.25f,
          "voice agent applies its first VAD threshold");
    CHECK(rac_voice_agent_cleanup(agent) == RAC_SUCCESS, "voice agent cleans up");
    agent_config.vad_config.energy_threshold = 0.5f;
    CHECK(rac_voice_agent_initialize(agent, &agent_config) == RAC_SUCCESS &&
              rac_vad_component_get_energy_threshold(agent->vad_handle) == 0.5f,
          "re-initializing a voice agent changes the detector's threshold");
    rac_voice_agent_destroy(agent);

    rac_handle_t vad = nullptr;
    CHECK(rac_vad_component_create(&vad) == RAC_SUCCESS, "reconfigure VAD creates");
    VadActivityCounts counts;
    auto on_activity = [](rac_speech_activity_t activity, void* user_data) {
        auto* c = static_cast<VadActivityCounts*>(user_data);
        ++(activity == RAC_SPEECH_STARTED ? c->started : c->ended);
    };
    rac_vad_config_t config = RAC_VAD_CONFIG_DEFAULT;
    config.sample_rate = 16000;
    config.energy_threshold = 0.25f;
    CHECK(rac_vad_component_set_activity_callback(vad, on_activity, &counts) == RAC_SUCCESS &&
              rac_vad_component_configure(vad, &config) == RAC_SUCCESS &&
              rac_vad_component_initialize(vad) == RAC_SUCCESS,
          "reconfigure VAD initializes");
    calibrate_then_speak(vad);
    CHECK(counts.started == 1 && counts.ended == 0, "speech is active before reconfiguring");

    rac_vad_config_t rejected = config;
    rejected.sample_rate = 0;
    CHECK(rac_vad_component_configure(vad, &rejected) == RAC_ERROR_INVALID_PARAMETER &&
              rac_vad_component_is_speech_active(vad) == RAC_TRUE && counts.ended == 0,
          "a rejected config leaves the running detector alone");

    // Development managers send each event as soon as a callback exists.
    std::string telemetry;
    auto on_telemetry = [](void* user_data, const char*, const char* body, size_t size,
                           rac_bool_t) {
        static_cast<std::string*>(user_data)->append(body, size);
    };
    auto* manager =
        rac_telemetry_manager_create(RAC_ENV_DEVELOPMENT, "vad-device", "test", "0.20.0");
    rac_telemetry_manager_set_http_callback(manager, on_telemetry, &telemetry);
    rac_events_set_telemetry_sink(manager);
    config.sample_rate = 8000;
    config.energy_threshold = 0.5f;
    CHECK(rac_vad_component_configure(vad, &config) == RAC_SUCCESS &&
              rac_vad_component_get_energy_threshold(vad) == 0.5f,
          "configure rebuilds an initialized detector");
    rac_events_set_telemetry_sink(nullptr);
    rac_telemetry_manager_destroy(manager);
    CHECK(counts.ended == 1 && rac_vad_component_is_speech_active(vad) == RAC_FALSE,
          "the replaced detector ends its open utterance once");
    CHECK(telemetry.find("\"sample_rate\":16000") != std::string::npos &&
              telemetry.find("\"sample_rate\":8000") == std::string::npos,
          "the final speech-ended event keeps the old sample rate");

    calibrate_then_speak(vad);
    CHECK(counts.started == 2, "the replacement detector reports activity");
    rac_vad_component_destroy(vad);
    return 0;
}

struct VadReentrantCallbackState {
    rac_handle_t vad = nullptr;
    int started = 0;
    int ended = 0;
    int queries = 0;
};

// The activity callback runs outside component->mtx, so querying the component
// from inside it must return instead of deadlocking.
int test_vad_activity_callback_can_query_component() {
    rac_handle_t vad = nullptr;
    CHECK(rac_vad_component_create(&vad) == RAC_SUCCESS, "reentrant VAD creates");
    VadReentrantCallbackState state;
    state.vad = vad;
    auto on_activity = [](rac_speech_activity_t activity, void* user_data) {
        auto* s = static_cast<VadReentrantCallbackState*>(user_data);
        if (activity == RAC_SPEECH_STARTED) {
            ++s->started;
        } else {
            ++s->ended;
        }
        (void)rac_vad_component_is_speech_active(s->vad);
        (void)rac_vad_component_get_energy_threshold(s->vad);
        ++s->queries;
    };
    rac_vad_config_t config = RAC_VAD_CONFIG_DEFAULT;
    config.sample_rate = 16000;
    config.energy_threshold = 0.25f;
    CHECK(rac_vad_component_set_activity_callback(vad, on_activity, &state) == RAC_SUCCESS &&
              rac_vad_component_configure(vad, &config) == RAC_SUCCESS &&
              rac_vad_component_initialize(vad) == RAC_SUCCESS,
          "reentrant VAD initializes");

    calibrate_then_speak(vad);
    CHECK(state.started == 1 && state.queries == 1,
          "process activity callback queries the component");

    CHECK(rac_vad_component_stop(vad) == RAC_SUCCESS, "reentrant VAD stops");
    CHECK(state.ended == 1 && state.queries == 2,
          "stop activity callback queries the component");

    CHECK(rac_vad_component_start(vad) == RAC_SUCCESS, "reentrant VAD restarts");
    const std::vector<float> loud(1600, 0.5f);
    rac_bool_t is_speech = RAC_FALSE;
    (void)rac_vad_component_process(vad, loud.data(), loud.size(), &is_speech);
    CHECK(state.started == 2 && state.queries == 3,
          "restarted detector reports speech through the callback");

    config.energy_threshold = 0.5f;
    CHECK(rac_vad_component_configure(vad, &config) == RAC_SUCCESS,
          "reentrant VAD reconfigures while speaking");
    CHECK(state.ended == 2 && state.queries == 4,
          "configure activity callback queries the component");

    calibrate_then_speak(vad);
    CHECK(state.started == 3 && state.queries == 5,
          "replacement detector reports speech through the callback");

    CHECK(rac_vad_component_cleanup(vad) == RAC_SUCCESS, "reentrant VAD cleans up");
    CHECK(state.ended == 3 && state.queries == 6,
          "cleanup activity callback queries the component");
    rac_vad_component_destroy(vad);
    return 0;
}

struct VadAudioQueryState {
    rac_handle_t vad = nullptr;
    int calls = 0;
    rac_bool_t initialized = RAC_FALSE;
    rac_bool_t loaded = RAC_TRUE;
    bool destroy_returned = false;
    rac_result_t invalid_threshold_rc = RAC_SUCCESS;
};

void vad_audio_query_callback(const float*, size_t, void* user_data) {
    auto* state = static_cast<VadAudioQueryState*>(user_data);
    state->initialized = rac_vad_component_is_initialized(state->vad);
    state->loaded = rac_vad_component_is_loaded(state->vad);
    (void)rac_vad_component_get_state(state->vad);
    state->invalid_threshold_rc = rac_vad_component_set_energy_threshold(state->vad, -1.0f);
    rac_vad_component_destroy(state->vad);
    state->destroy_returned = true;
    ++state->calls;
}

// The raw audio callback runs while component->mtx is held, so lifecycle
// queries must not try to drain activity or lock that mutex, and destroy must
// be rejected instead of waiting on the calling thread's own operation.
int test_vad_audio_callback_can_query_component() {
    rac_handle_t vad = nullptr;
    CHECK(rac_vad_component_create(&vad) == RAC_SUCCESS, "audio-query VAD creates");
    VadAudioQueryState state;
    state.vad = vad;
    CHECK(rac_vad_component_set_audio_callback(vad, vad_audio_query_callback, &state) ==
              RAC_SUCCESS,
          "audio-query callback registers");
    rac_vad_config_t config = RAC_VAD_CONFIG_DEFAULT;
    config.sample_rate = 16000;
    config.energy_threshold = 0.25f;
    CHECK(rac_vad_component_configure(vad, &config) == RAC_SUCCESS &&
              rac_vad_component_initialize(vad) == RAC_SUCCESS,
          "audio-query VAD initializes");
    const std::vector<float> samples(1600, 0.0f);
    rac_bool_t is_speech = RAC_FALSE;
    CHECK(rac_vad_component_process(vad, samples.data(), samples.size(), &is_speech) == RAC_SUCCESS,
          "processing invokes the audio callback without deadlocking");
    CHECK(state.calls == 1 && state.initialized == RAC_TRUE && state.loaded == RAC_FALSE &&
              state.destroy_returned && state.invalid_threshold_rc == RAC_ERROR_INVALID_PARAMETER,
          "audio callback queries state, gets threshold validation, and destroy is rejected");
    CHECK(rac_vad_component_is_initialized(vad) == RAC_TRUE,
          "rejected audio-callback destroy keeps the component alive");
    rac_vad_component_destroy(vad);
    return 0;
}

struct VadReplacementState {
    rac_handle_t vad = nullptr;
    int old_started = 0;
    int new_ended = 0;
    int destroy_calls = 0;
    bool replaced = false;
    bool alive_after_destroy = false;
};

void vad_new_activity_callback(rac_speech_activity_t activity, void* user_data) {
    auto* state = static_cast<VadReplacementState*>(user_data);
    if (activity == RAC_SPEECH_ENDED) {
        ++state->new_ended;
    }
}

void vad_replacing_activity_callback(rac_speech_activity_t activity, void* user_data) {
    auto* state = static_cast<VadReplacementState*>(user_data);
    if (activity != RAC_SPEECH_STARTED || state->replaced) {
        return;
    }
    ++state->old_started;
    state->replaced =
        rac_vad_component_set_activity_callback(state->vad, vad_new_activity_callback, state) ==
        RAC_SUCCESS;
    // Destruction requested from inside the callback must not free the
    // component while the dispatcher is still on its stack.
    rac_vad_component_destroy(state->vad);
    ++state->destroy_calls;
    state->alive_after_destroy = rac_vad_component_get_energy_threshold(state->vad) >= 0.0f;
}

int test_vad_activity_callback_replacement_and_destroy() {
    rac_handle_t vad = nullptr;
    CHECK(rac_vad_component_create(&vad) == RAC_SUCCESS, "replacement VAD creates");
    VadReplacementState state;
    state.vad = vad;
    rac_vad_config_t config = RAC_VAD_CONFIG_DEFAULT;
    config.sample_rate = 16000;
    config.energy_threshold = 0.25f;
    CHECK(rac_vad_component_set_activity_callback(vad, vad_replacing_activity_callback, &state) ==
                  RAC_SUCCESS &&
              rac_vad_component_configure(vad, &config) == RAC_SUCCESS &&
              rac_vad_component_initialize(vad) == RAC_SUCCESS,
          "replacement VAD initializes");
    calibrate_then_speak(vad);
    CHECK(state.old_started == 1 && state.replaced,
          "callback replaces its own registration");
    CHECK(state.destroy_calls == 1 && state.alive_after_destroy,
          "destroy from inside callback is rejected without freeing the component");
    CHECK(rac_vad_component_stop(vad) == RAC_SUCCESS, "replacement VAD stops");
    CHECK(state.new_ended == 1, "replacement callback receives later activity");
    rac_vad_component_destroy(vad);
    return 0;
}

struct VadBlockedActivityState {
    std::mutex mutex;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    bool exited = false;
    int calls = 0;
};

void vad_blocking_activity_callback(rac_speech_activity_t, void* user_data) {
    auto* state = static_cast<VadBlockedActivityState*>(user_data);
    std::unique_lock<std::mutex> lock(state->mutex);
    ++state->calls;
    state->entered = true;
    state->cv.notify_all();
    state->cv.wait(lock, [state] { return state->release; });
    state->exited = true;
    state->cv.notify_all();
}

void vad_replacement_activity_callback(rac_speech_activity_t, void*) {}

template <typename Predicate>
bool wait_for_test_condition(Predicate predicate, int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

int test_vad_activity_callback_replacement_waits_for_running_callback() {
    rac_handle_t vad = nullptr;
    CHECK(rac_vad_component_create(&vad) == RAC_SUCCESS, "concurrent VAD creates");
    rac_vad_config_t config = RAC_VAD_CONFIG_DEFAULT;
    config.sample_rate = 16000;
    config.energy_threshold = 0.25f;
    CHECK(rac_vad_component_configure(vad, &config) == RAC_SUCCESS &&
              rac_vad_component_initialize(vad) == RAC_SUCCESS,
          "concurrent VAD initializes");

    const std::vector<float> silence(1600, 0.0f);
    const std::vector<float> loud(1600, 0.5f);
    rac_bool_t is_speech = RAC_FALSE;
    for (int i = 0; i < 20; ++i) {
        (void)rac_vad_component_process(vad, silence.data(), silence.size(), &is_speech);
    }

    VadBlockedActivityState state;
    CHECK(rac_vad_component_set_activity_callback(vad, vad_blocking_activity_callback, &state) ==
              RAC_SUCCESS,
          "blocking activity callback registers");

    std::thread process_thread([&] {
        rac_bool_t speech = RAC_FALSE;
        (void)rac_vad_component_process(vad, loud.data(), loud.size(), &speech);
    });
    const bool callback_entered = wait_for_test_condition([&] {
        std::lock_guard<std::mutex> lock(state.mutex);
        return state.entered;
    });
    CHECK(callback_entered, "blocked activity callback starts");

    // Queue an ENDED event behind the blocked STARTED callback, then start
    // teardown. The queued event must be discarded rather than delivered.
    CHECK(rac_vad_component_stop(vad) == RAC_SUCCESS, "blocking callback VAD stops");

    std::atomic<bool> replace_done{false};
    std::atomic<rac_result_t> replace_result{RAC_ERROR_UNKNOWN};
    std::thread replace_thread([&] {
        replace_result.store(rac_vad_component_set_activity_callback(
                                 vad, vad_replacement_activity_callback, nullptr),
                             std::memory_order_release);
        replace_done.store(true, std::memory_order_release);
    });
    const bool replace_waiting = wait_for_test_condition([] {
        return rac::vad::activity_callback_replace_waiters_for_test() > 0;
    });
    CHECK(replace_waiting, "callback replacement waits for the running callback");

    std::atomic<bool> destroy_done{false};
    std::thread destroy_thread([&] {
        rac_vad_component_destroy(vad);
        destroy_done.store(true, std::memory_order_release);
    });
    const bool destroy_waiting = wait_for_test_condition([] {
        return rac::vad::activity_component_destroy_waiters_for_test() > 0;
    });
    CHECK(destroy_waiting, "destroy waits for admitted component operations");
    CHECK(!replace_done.load(std::memory_order_acquire) &&
              !destroy_done.load(std::memory_order_acquire),
          "replacement and destroy wait while the old callback is blocked");

    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.release = true;
    }
    state.cv.notify_all();

    process_thread.join();
    replace_thread.join();
    destroy_thread.join();

    CHECK(state.exited, "old callback releases user_data before waiters return");
    CHECK(state.calls == 1, "teardown discards queued activity events");
    CHECK(replace_result.load(std::memory_order_acquire) == RAC_SUCCESS,
          "callback replacement succeeds after the old callback returns");
    CHECK(destroy_done.load(std::memory_order_acquire),
          "destroy completes after admitted operations return");
    return 0;
}

int test_vad_concurrent_clears_wait_for_retired_callback() {
    rac_handle_t vad = nullptr;
    CHECK(rac_vad_component_create(&vad) == RAC_SUCCESS, "concurrent clear VAD creates");
    rac_vad_config_t config = RAC_VAD_CONFIG_DEFAULT;
    config.sample_rate = 16000;
    config.energy_threshold = 0.25f;
    CHECK(rac_vad_component_configure(vad, &config) == RAC_SUCCESS &&
              rac_vad_component_initialize(vad) == RAC_SUCCESS,
          "concurrent clear VAD initializes");

    const std::vector<float> silence(1600, 0.0f);
    const std::vector<float> loud(1600, 0.5f);
    rac_bool_t is_speech = RAC_FALSE;
    for (int i = 0; i < 20; ++i) {
        (void)rac_vad_component_process(vad, silence.data(), silence.size(), &is_speech);
    }

    VadBlockedActivityState state;
    CHECK(rac_vad_component_set_activity_callback(vad, vad_blocking_activity_callback, &state) ==
              RAC_SUCCESS,
          "concurrent clear callback registers");

    std::thread process_thread([&] {
        rac_bool_t speech = RAC_FALSE;
        (void)rac_vad_component_process(vad, loud.data(), loud.size(), &speech);
    });
    const bool callback_entered = wait_for_test_condition([&] {
        std::lock_guard<std::mutex> lock(state.mutex);
        return state.entered;
    });
    CHECK(callback_entered, "concurrent clear callback starts");

    std::atomic<bool> clear_a_done{false};
    std::atomic<bool> clear_b_done{false};
    std::atomic<rac_result_t> clear_a_result{RAC_ERROR_UNKNOWN};
    std::atomic<rac_result_t> clear_b_result{RAC_ERROR_UNKNOWN};
    std::thread clear_a([&] {
        clear_a_result.store(rac_vad_component_set_activity_callback(vad, nullptr, nullptr),
                             std::memory_order_release);
        clear_a_done.store(true, std::memory_order_release);
    });
    std::thread clear_b([&] {
        clear_b_result.store(rac_vad_component_set_activity_callback(vad, nullptr, nullptr),
                             std::memory_order_release);
        clear_b_done.store(true, std::memory_order_release);
    });
    const bool both_clears_waiting = wait_for_test_condition([] {
        return rac::vad::activity_callback_replace_waiters_for_test() >= 2;
    });
    CHECK(both_clears_waiting, "both external clears wait for the retired callback");
    CHECK(!clear_a_done.load(std::memory_order_acquire) &&
              !clear_b_done.load(std::memory_order_acquire),
          "neither clear returns before the retired callback finishes");

    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.release = true;
    }
    state.cv.notify_all();

    process_thread.join();
    clear_a.join();
    clear_b.join();

    CHECK(clear_a_result.load(std::memory_order_acquire) == RAC_SUCCESS &&
              clear_b_result.load(std::memory_order_acquire) == RAC_SUCCESS,
          "both external clears succeed after the callback returns");
    CHECK(state.calls == 1, "cleared callback runs once");
    rac_vad_component_destroy(vad);
    return 0;
}

int test_voice_agent_proto_sequence_and_component_failure() {
    rac_voice_agent_handle_t missing = nullptr;
    CHECK(rac_voice_agent_create_standalone(&missing) == RAC_SUCCESS,
          "missing-component voice agent creates");
    VoiceCapture missing_capture;
    CHECK(rac_voice_agent_set_proto_callback(missing, voice_callback, &missing_capture) ==
              RAC_SUCCESS,
          "missing-agent proto callback registers");
    CHECK(rac_voice_agent_initialize(missing, nullptr) == RAC_SUCCESS,
          "missing-agent initializes VAD only");
    const int16_t audio[] = {0, 1, 2, 3};
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_voice_agent_process_voice_turn_proto(missing, audio, sizeof(audio), &out);
    CHECK(rc == RAC_ERROR_NOT_INITIALIZED, "voice agent reports missing STT component");
    bool saw_stt_failure = false;
    for (const auto& event : missing_capture.events) {
        if (event.has_session_error() && event.session_error().has_failed_component() &&
            event.session_error().failed_component() == "stt") {
            saw_stt_failure = true;
        }
    }
    CHECK(saw_stt_failure, "voice agent emits component failure VoiceEvent");
    rac_proto_buffer_free(&out);
    rac_voice_agent_destroy(missing);

    rac_voice_agent_handle_t agent = nullptr;
    CHECK(rac_voice_agent_create_standalone(&agent) == RAC_SUCCESS, "voice agent creates");
    VoiceCapture capture;
    CHECK(rac_voice_agent_set_proto_callback(agent, voice_callback, &capture) == RAC_SUCCESS,
          "voice-agent proto callback registers");
    init_mock_voice_agent(agent, /*stt=*/true, /*llm=*/true, /*tts=*/true);
    CHECK(rac_voice_agent_initialize_with_loaded_models(agent) == RAC_SUCCESS,
          "voice-agent initializes with loaded models");

    rac_proto_buffer_init(&out);
    rc = rac_voice_agent_component_states_proto(agent, &out);
    runanywhere::v1::VoiceAgentComponentStates states;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &states), "voice component states parse");
    CHECK(states.ready(), "voice component states report ready");
    rac_proto_buffer_free(&out);

    g_mock_llm_response = "<think>private plan</think>\nassistant mock";
    g_last_tts_input.clear();
    rac_proto_buffer_init(&out);
    rc = rac_voice_agent_process_voice_turn_proto(agent, audio, sizeof(audio), &out);
    runanywhere::v1::VoiceAgentResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result), "VoiceAgentResult parses");
    CHECK(result.transcription() == "hello mock", "voice turn transcription matches");
    CHECK(result.assistant_response() == "assistant mock", "voice turn response matches");
    CHECK(result.thinking_content() == "private plan",
          "voice turn retains reasoning as separate metadata");
    CHECK(g_last_tts_input == "assistant mock", "voice turn sends only clean answer text to TTS");
    CHECK(result.has_final_state() && result.final_state().ready(),
          "voice turn final state is ready");
    CHECK(saw_turn_kind(capture, runanywhere::v1::TURN_LIFECYCLE_EVENT_KIND_STARTED),
          "voice turn emits started event");
    CHECK(saw_turn_kind(capture, runanywhere::v1::TURN_LIFECYCLE_EVENT_KIND_TRANSCRIPTION_FINAL),
          "voice turn emits transcription final event");
    CHECK(saw_turn_kind(capture, runanywhere::v1::TURN_LIFECYCLE_EVENT_KIND_COMPLETED),
          "voice turn emits completed event");
    rac_proto_buffer_free(&out);
    g_mock_llm_response = "assistant mock";
    rac_voice_agent_destroy(agent);
    return 0;
}

// -----------------------------------------------------------------------------
// Full-session voice-agent ABI coverage.
// -----------------------------------------------------------------------------

int test_voice_agent_d7_process_turn_proto_full_flow() {
    rac_voice_agent_handle_t agent = nullptr;
    CHECK(rac_voice_agent_create_standalone(&agent) == RAC_SUCCESS, "D-7 voice agent creates");
    init_mock_voice_agent(agent, /*stt=*/true, /*llm=*/true, /*tts=*/true);
    CHECK(rac_voice_agent_initialize_with_loaded_models(agent) == RAC_SUCCESS,
          "D-7 voice agent initializes");

    // VoiceAgentTurnRequest is now just {request_id, session_id, audio_data,
    // language, metadata} -- sample_rate_hz/channels/encoding and
    // session_config were dropped. audio_data must be PCM S16LE mono 16kHz
    // (commons rejects any other encoding but does not check/resample rate
    // or channel count); `language` is the per-turn override, replacing the
    // deleted VoiceSessionConfig.language_code.
    runanywhere::v1::VoiceAgentTurnRequest request;
    request.set_request_id("req-d7-1");
    request.set_session_id("session-d7-1");
    const int16_t audio[] = {0, 1, 2, 3};
    request.set_audio_data(audio, sizeof(audio));
    request.set_language("en-US");
    (*request.mutable_metadata())["source"] = "unit-test";

    std::vector<uint8_t> request_bytes;
    CHECK(serialize(request, &request_bytes), "D-7 VoiceAgentTurnRequest serializes");

    struct TurnCapture {
        std::vector<runanywhere::v1::VoiceEvent> events;
    } capture;

    auto cb = [](const uint8_t* data, size_t size, void* user_data) {
        auto* c = static_cast<TurnCapture*>(user_data);
        runanywhere::v1::VoiceEvent event;
        if (event.ParseFromArray(data, static_cast<int>(size))) {
            c->events.push_back(event);
        }
    };

    g_mock_llm_response = "<think>private plan</think>\nassistant mock";
    g_last_tts_input.clear();
    rac_result_t rc = rac_voice_agent_process_turn_proto(agent, request_bytes.data(),
                                                         request_bytes.size(), cb, &capture);
    CHECK(rc == RAC_SUCCESS, "D-7 process_turn_proto returns success");
    CHECK(capture.events.size() >= 6, "D-7 emits at least 6 events on happy path");

    bool saw_state_listening = false;
    bool saw_state_idle = false;
    int vad_speech_start_count = 0;
    int vad_speech_end_count = 0;
    bool saw_user_said = false;
    bool saw_assistant_token = false;
    bool saw_thought_token = false;
    bool saw_clean_answer_token = false;
    bool saw_audio = false;
    bool envelope_valid = true;
    for (const auto& event : capture.events) {
        envelope_valid = envelope_valid && event.session_id() == "session-d7-1" &&
                         event.request_id() == "req-d7-1";
        if (event.has_state() &&
            event.state().current() == runanywhere::v1::PIPELINE_STATE_LISTENING) {
            saw_state_listening = true;
        }
        if (event.has_state() && event.state().current() == runanywhere::v1::PIPELINE_STATE_IDLE) {
            saw_state_idle = true;
        }
        if (event.has_vad() &&
            event.vad().type() == runanywhere::v1::VAD_STREAM_EVENT_KIND_SPEECH_ACTIVITY) {
            if (event.vad().is_speech()) {
                ++vad_speech_start_count;
            } else {
                ++vad_speech_end_count;
            }
        }
        if (event.has_user_said() && event.user_said().is_final()) {
            saw_user_said = true;
        }
        if (event.has_assistant_token() && event.assistant_token().is_final()) {
            saw_assistant_token = true;
            saw_clean_answer_token =
                event.assistant_token().kind() == runanywhere::v1::TOKEN_KIND_ANSWER &&
                event.assistant_token().text() == "assistant mock";
        }
        if (event.has_assistant_token() &&
            event.assistant_token().kind() == runanywhere::v1::TOKEN_KIND_THOUGHT) {
            saw_thought_token = event.assistant_token().text() == "private plan";
        }
        if (event.has_audio() && event.audio().is_final()) {
            saw_audio = true;
        }
    }
    CHECK(envelope_valid, "D-7 every event carries session_id + request_id");
    CHECK(saw_state_listening, "D-7 emits state=LISTENING");
    CHECK(saw_state_idle, "D-7 emits state=IDLE at end");
    // commons-043-A: D-7 must run real VAD over the turn audio and only
    // emit SPEECH_ACTIVITY events when speech is genuinely detected.
    // The fixture audio `{0,1,2,3}` (int16, near-zero) is silent under the
    // default energy VAD, so the turn produces zero VAD events. Frontends
    // exercising the real-speech path should see SPEECH_ACTIVITY pairs
    // mirroring the underlying detector. Either way speech-start/end must
    // be balanced (no orphan end without a start).
    CHECK(vad_speech_start_count == 0, "D-7 does not fabricate VAD speech-start for silent audio");
    CHECK(vad_speech_end_count == vad_speech_start_count,
          "D-7 SPEECH_ENDED count matches SPEECH_STARTED count");
    CHECK(saw_user_said, "D-7 emits userSaid");
    CHECK(saw_assistant_token, "D-7 emits assistant_token");
    CHECK(saw_thought_token, "D-7 emits reasoning only as a typed thought token");
    CHECK(saw_clean_answer_token, "D-7 emits a tag-free typed answer token");
    CHECK(g_last_tts_input == "assistant mock", "D-7 sends only clean answer text to TTS");
    CHECK(saw_audio, "D-7 emits audio frame with is_final");

    g_mock_llm_response = "assistant mock";
    rac_voice_agent_destroy(agent);
    return 0;
}

int test_voice_agent_d7_queued_cancel_and_next_request_isolation() {
    rac_voice_agent_handle_t agent = nullptr;
    CHECK(rac_voice_agent_create_standalone(&agent) == RAC_SUCCESS,
          "D-7 queued-cancel voice agent creates");
    init_mock_voice_agent(agent, /*stt=*/true, /*llm=*/true, /*tts=*/true);
    CHECK(rac_voice_agent_initialize_with_loaded_models(agent) == RAC_SUCCESS,
          "D-7 queued-cancel voice agent initializes");

    VoiceCapture handle_capture;
    CHECK(rac_voice_agent_set_proto_callback(agent, voice_callback, &handle_capture) == RAC_SUCCESS,
          "D-7 queued-cancel handle callback registers");

    runanywhere::v1::VoiceAgentTurnRequest cancelled_request;
    cancelled_request.set_request_id("req-cancel-queued");
    cancelled_request.set_session_id("session-cancel-queued");
    const int16_t audio[] = {0, 1, 2, 3};
    cancelled_request.set_audio_data(audio, sizeof(audio));
    std::vector<uint8_t> cancelled_bytes;
    CHECK(serialize(cancelled_request, &cancelled_bytes), "D-7 queued-cancel request serializes");

    g_llm_cancel_calls = 0;
    CHECK(rac_voice_agent_cancel_turn_proto(agent, cancelled_bytes.data(),
                                            cancelled_bytes.size()) == RAC_SUCCESS,
          "D-7 accepts cancellation before worker turn starts");
    CHECK(g_llm_cancel_calls.load() == 0,
          "D-7 cancel-before-start latches without interrupting an inactive backend");

    VoiceCapture turn_capture;
    const rac_result_t cancelled_rc = rac_voice_agent_process_turn_proto(
        agent, cancelled_bytes.data(), cancelled_bytes.size(), voice_callback, &turn_capture);
    CHECK(cancelled_rc == RAC_ERROR_CANCELLED, "D-7 queued request exits with RAC_ERROR_CANCELLED");
    CHECK(g_llm_cancel_calls.load() == 0, "D-7 latched cancellation refuses backend admission");

    bool saw_app_stop = false;
    bool saw_stopped = false;
    for (const auto& event : turn_capture.events) {
        saw_app_stop = saw_app_stop ||
                       (event.has_interrupted() &&
                        event.interrupted().reason() == runanywhere::v1::INTERRUPT_REASON_APP_STOP);
        saw_stopped =
            saw_stopped || (event.has_state() &&
                            event.state().current() == runanywhere::v1::PIPELINE_STATE_STOPPED);
    }
    CHECK(saw_app_stop, "D-7 queued cancellation emits structured APP_STOP interruption");
    CHECK(saw_stopped, "D-7 queued cancellation emits STOPPED pipeline state");
    CHECK(saw_turn_kind(handle_capture, runanywhere::v1::TURN_LIFECYCLE_EVENT_KIND_CANCELLED),
          "D-7 queued cancellation emits TURN_CANCELLED lifecycle event");

    runanywhere::v1::VoiceAgentTurnRequest next_request = cancelled_request;
    next_request.set_request_id("req-after-cancel");
    next_request.set_session_id("session-after-cancel");
    std::vector<uint8_t> next_bytes;
    CHECK(serialize(next_request, &next_bytes), "D-7 post-cancel request serializes");
    VoiceCapture next_capture;
    const rac_result_t next_rc = rac_voice_agent_process_turn_proto(
        agent, next_bytes.data(), next_bytes.size(), voice_callback, &next_capture);
    CHECK(next_rc == RAC_SUCCESS, "D-7 cancellation is isolated and the next request completes");

    (void)rac_voice_agent_set_proto_callback(agent, nullptr, nullptr);
    rac_voice_agent_proto_quiesce();
    rac_voice_agent_destroy(agent);
    return 0;
}

int test_voice_agent_d7_active_llm_cancel() {
    rac_voice_agent_handle_t agent = nullptr;
    CHECK(rac_voice_agent_create_standalone(&agent) == RAC_SUCCESS,
          "D-7 active-cancel voice agent creates");
    init_mock_voice_agent(agent, /*stt=*/true, /*llm=*/true, /*tts=*/true);
    CHECK(rac_voice_agent_initialize_with_loaded_models(agent) == RAC_SUCCESS,
          "D-7 active-cancel voice agent initializes");

    VoiceCapture handle_capture;
    CHECK(rac_voice_agent_set_proto_callback(agent, voice_callback, &handle_capture) == RAC_SUCCESS,
          "D-7 active-cancel handle callback registers");

    runanywhere::v1::VoiceAgentTurnRequest request;
    request.set_request_id("req-cancel-active-llm");
    request.set_session_id("session-cancel-active-llm");
    const int16_t audio[] = {0, 1, 2, 3};
    request.set_audio_data(audio, sizeof(audio));
    std::vector<uint8_t> request_bytes;
    CHECK(serialize(request, &request_bytes), "D-7 active-cancel request serializes");

    {
        std::lock_guard<std::mutex> lock(g_llm_cancel_mutex);
        g_llm_block_until_cancel = true;
        g_llm_generate_entered = false;
        g_llm_cancel_requested = false;
    }
    g_llm_cancel_calls = 0;

    VoiceCapture turn_capture;
    std::atomic<rac_result_t> process_rc{RAC_ERROR_UNKNOWN};
    std::thread worker([&] {
        process_rc = rac_voice_agent_process_turn_proto(
            agent, request_bytes.data(), request_bytes.size(), voice_callback, &turn_capture);
    });

    bool entered_llm = false;
    {
        std::unique_lock<std::mutex> lock(g_llm_cancel_mutex);
        entered_llm = g_llm_cancel_cv.wait_for(lock, std::chrono::seconds(2),
                                               [] { return g_llm_generate_entered; });
    }
    CHECK(entered_llm, "D-7 active-cancel fixture reaches blocking LLM stage");
    CHECK(rac_voice_agent_cancel_turn_proto(agent, request_bytes.data(), request_bytes.size()) ==
              RAC_SUCCESS,
          "D-7 active LLM cancellation request is accepted");
    worker.join();

    CHECK(g_llm_cancel_calls.load() == 1,
          "D-7 active LLM cancellation forwards exactly one backend interrupt");
    CHECK(process_rc.load() == RAC_ERROR_CANCELLED,
          "D-7 active LLM turn exits with RAC_ERROR_CANCELLED");
    CHECK(saw_turn_kind(handle_capture, runanywhere::v1::TURN_LIFECYCLE_EVENT_KIND_CANCELLED),
          "D-7 active LLM cancellation emits TURN_CANCELLED lifecycle event");

    {
        std::lock_guard<std::mutex> lock(g_llm_cancel_mutex);
        g_llm_block_until_cancel = false;
        g_llm_generate_entered = false;
        g_llm_cancel_requested = false;
    }
    (void)rac_voice_agent_set_proto_callback(agent, nullptr, nullptr);
    rac_voice_agent_proto_quiesce();
    rac_voice_agent_destroy(agent);
    return 0;
}

int test_voice_agent_d7_transcribe_proto() {
    rac_voice_agent_handle_t agent = nullptr;
    CHECK(rac_voice_agent_create_standalone(&agent) == RAC_SUCCESS, "D-7 transcribe agent creates");
    init_mock_voice_agent(agent, /*stt=*/true, /*llm=*/false, /*tts=*/false);

    // VoiceAgentTranscribeProtoRequest is {audio_data, session_id, language};
    // sample_rate/channels were dropped and language_hint renamed to
    // `language` (BCP-47, empty = auto-detect).
    runanywhere::v1::VoiceAgentTranscribeProtoRequest request;
    const int16_t audio[] = {0, 1, 2, 3};
    request.set_audio_data(audio, sizeof(audio));
    request.set_language("en-US");

    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "D-7 VoiceAgentTranscribeProtoRequest serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_voice_agent_transcribe_proto(agent, bytes.data(), bytes.size(), &out);
    runanywhere::v1::STTOutput result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "D-7 transcribe_proto returns STTOutput");
    CHECK(result.text() == "hello mock", "D-7 transcribe text matches mock");
    rac_proto_buffer_free(&out);
    rac_voice_agent_destroy(agent);
    return 0;
}

int test_voice_agent_d7_synthesize_speech_proto() {
    rac_voice_agent_handle_t agent = nullptr;
    CHECK(rac_voice_agent_create_standalone(&agent) == RAC_SUCCESS, "D-7 synthesize agent creates");
    init_mock_voice_agent(agent, /*stt=*/false, /*llm=*/false, /*tts=*/true);

    runanywhere::v1::VoiceAgentSynthesizeSpeechProtoRequest request;
    request.set_text("hello world");

    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "D-7 VoiceAgentSynthesizeSpeechProtoRequest serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_voice_agent_synthesize_speech_proto(agent, bytes.data(), bytes.size(), &out);
    runanywhere::v1::TTSOutput result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "D-7 synthesize_speech_proto returns TTSOutput");
    CHECK(!result.audio_data().empty(), "D-7 TTSOutput carries audio bytes");
    CHECK(result.is_final(), "D-7 TTSOutput is_final=true");
    rac_proto_buffer_free(&out);
    rac_voice_agent_destroy(agent);
    return 0;
}

int test_voice_agent_d7_component_create_destroy_proto() {
    rac_voice_agent_handle_t handle = nullptr;
    rac_result_t rc = rac_voice_agent_component_create_proto(nullptr, 0, &handle);
    CHECK(rc == RAC_SUCCESS && handle != nullptr,
          "D-7 component_create_proto with empty config succeeds");
    CHECK(rac_voice_agent_component_destroy_proto(handle) == RAC_SUCCESS,
          "D-7 component_destroy_proto accepts handle");
    CHECK(rac_voice_agent_component_destroy_proto(nullptr) == RAC_SUCCESS,
          "D-7 component_destroy_proto is null-safe");

    runanywhere::v1::VoiceAgentComposeConfig config;
    config.mutable_vad_config()->set_activation_threshold(0.02f);
    std::vector<uint8_t> bytes;
    CHECK(serialize(config, &bytes), "VoiceAgentComposeConfig serializes");
    rac_voice_agent_handle_t configured = nullptr;
    CHECK(rac_voice_agent_component_create_proto(bytes.data(), bytes.size(), &configured) ==
              RAC_SUCCESS,
          "D-7 component_create_proto with a VAD config succeeds");
    CHECK(rac_vad_component_get_energy_threshold(configured->vad_handle) == 0.02f,
          "D-7 create applies activation_threshold to the VAD component");
    rac_voice_agent_component_destroy_proto(configured);

    config.mutable_vad_config()->set_activation_threshold(1.5f);
    CHECK(serialize(config, &bytes), "out-of-range VoiceAgentComposeConfig serializes");
    rac_voice_agent_handle_t rejected = nullptr;
    CHECK(rac_voice_agent_component_create_proto(bytes.data(), bytes.size(), &rejected) ==
              RAC_ERROR_INVALID_PARAMETER,
          "D-7 create reports an invalid VAD config");
    CHECK(rac_voice_agent_create_standalone(&rejected) == RAC_SUCCESS, "voice agent creates");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    CHECK(rac_voice_agent_initialize_proto(rejected, bytes.data(), bytes.size(), &out) ==
              RAC_ERROR_INVALID_PARAMETER,
          "initialize_proto reports an invalid VAD config");
    rac_proto_buffer_free(&out);
    rac_voice_agent_destroy(rejected);
    return 0;
}

int test_stt_proto_adapters_mapping() {
    // 1. rac_stt_word_from_proto
    runanywhere::v1::WordTimestamp word_proto;
    word_proto.set_word("hello");
    word_proto.set_start_ms(100);
    word_proto.set_end_ms(250);
    word_proto.set_confidence(0.95f);

    CHECK(!rac::foundation::rac_stt_word_from_proto(word_proto, nullptr),
          "stt word adapter rejects null destination");

    rac_stt_word_t word{};
    CHECK(rac::foundation::rac_stt_word_from_proto(word_proto, &word),
          "stt word adapter maps valid proto");
    CHECK(word.text != nullptr && std::strcmp(word.text, "hello") == 0,
          "stt word text matches");
    CHECK(word.start_ms == 100 && word.end_ms == 250 && word.confidence == 0.95f,
          "stt word timings and confidence match");
    rac_free(const_cast<char*>(word.text));

    // Empty word still allocates valid non-null empty C-string
    runanywhere::v1::WordTimestamp empty_word_proto;
    word = {};
    CHECK(rac::foundation::rac_stt_word_from_proto(empty_word_proto, &word),
          "stt word adapter maps empty word proto");
    CHECK(word.text != nullptr && word.text[0] == '\0',
          "stt word adapter provides non-null empty string");
    rac_free(const_cast<char*>(word.text));

    // 2. rac_transcription_metadata_from_proto
    runanywhere::v1::TranscriptionMetadata meta_proto;
    meta_proto.set_model_id("whisper-base");
    meta_proto.set_processing_time_ms(120);

    CHECK(!rac::foundation::rac_transcription_metadata_from_proto(meta_proto, nullptr),
          "transcription metadata adapter rejects null destination");

    rac_transcription_metadata_t meta{};
    CHECK(rac::foundation::rac_transcription_metadata_from_proto(meta_proto, &meta),
          "transcription metadata adapter maps valid proto");
    CHECK(meta.model_id != nullptr && std::strcmp(meta.model_id, "whisper-base") == 0,
          "transcription metadata model_id matches");
    CHECK(meta.processing_time_ms == 120 && meta.audio_length_ms == 0,
          "transcription metadata processing_time_ms matches and audio_length_ms is 0");
    rac_free(const_cast<char*>(meta.model_id));

    // Empty model_id leaves model_id as nullptr
    runanywhere::v1::TranscriptionMetadata empty_meta_proto;
    meta = {};
    CHECK(rac::foundation::rac_transcription_metadata_from_proto(empty_meta_proto, &meta),
          "transcription metadata adapter maps empty model_id proto");
    CHECK(meta.model_id == nullptr,
          "transcription metadata empty model_id maps to nullptr");

    // 3. rac_transcription_alternative_from_proto
    runanywhere::v1::TranscriptionAlternative alt_proto;
    alt_proto.set_text("alternative text");
    alt_proto.set_confidence(0.88f);

    CHECK(!rac::foundation::rac_transcription_alternative_from_proto(alt_proto, nullptr),
          "transcription alternative adapter rejects null destination");

    rac_transcription_alternative_t alt{};
    CHECK(rac::foundation::rac_transcription_alternative_from_proto(alt_proto, &alt),
          "transcription alternative adapter maps valid proto");
    CHECK(alt.text != nullptr && std::strcmp(alt.text, "alternative text") == 0,
          "transcription alternative text matches");
    CHECK(alt.confidence == 0.88f,
          "transcription alternative confidence matches");
    rac_free(const_cast<char*>(alt.text));

    return 0;
}

#endif

}  // namespace

int main() {
    try {
        std::fprintf(stdout, "test_speech_proto_abi\n");
#if !defined(RAC_HAVE_PROTOBUF)
        std::fprintf(stdout, "  skip: speech proto ABI tests (no protobuf)\n");
        return 0;
#else
        test_tts_stream_event_shape();
        install_mock_plugin();
        test_stt_service_serializes_shared_engine();
        test_parse_failure_and_missing_component();
        test_mocked_stt();
        test_mocked_tts();
        test_mocked_vad_and_activity();
        test_vad_reconfigure_after_initialize();
        test_vad_activity_callback_can_query_component();
        test_vad_audio_callback_can_query_component();
        test_vad_activity_callback_replacement_and_destroy();
        test_vad_activity_callback_replacement_waits_for_running_callback();
        test_vad_concurrent_clears_wait_for_retired_callback();
        test_voice_agent_proto_sequence_and_component_failure();
        test_voice_agent_d7_process_turn_proto_full_flow();
        test_voice_agent_d7_queued_cancel_and_next_request_isolation();
        test_voice_agent_d7_active_llm_cancel();
        test_voice_agent_d7_transcribe_proto();
        test_voice_agent_d7_synthesize_speech_proto();
        test_voice_agent_d7_component_create_destroy_proto();
        test_stt_proto_adapters_mapping();
        rac_plugin_unregister("llamacpp");
        rac_plugin_unregister("onnx");
        std::fprintf(stdout, "  %d checks, %d failures\n", test_count, fail_count);
        return fail_count == 0 ? 0 : 1;
#endif
    } catch (const std::exception& e) {
        std::fprintf(stderr, "fatal: unhandled exception: %s\n", e.what());
        return 2;
    } catch (...) {
        std::fprintf(stderr, "fatal: unhandled non-std exception\n");
        return 2;
    }
}

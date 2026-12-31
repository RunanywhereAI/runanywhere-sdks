/**
 * @file test_nonllm_lifecycle_proto_abi.cpp
 * @brief Lifecycle-owned generated-proto ABI coverage for non-LLM one-shots.
 */

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "features/rac_nonllm_lifecycle_bridge.h"
#include "rac/core/capabilities/rac_lifecycle.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_model_lifecycle.h"
#include "rac/features/diffusion/rac_diffusion_service.h"
#include "rac/features/embeddings/rac_embeddings_service.h"
#include "rac/features/stt/rac_stt_service.h"
#include "rac/features/tts/rac_tts_service.h"
#include "rac/features/tts/rac_tts_stream.h"
#include "rac/features/vad/rac_vad_service.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"
#include "rac/plugin/rac_plugin_entry.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "rac/features/diffusion/rac_diffusion_proto_adapters.h"
#include "rac/features/embeddings/rac_embeddings_proto_adapters.h"
#include "rac/features/stt/rac_stt_proto_adapters.h"
#include "rac/features/vlm/rac_vlm_proto_adapters.h"

#include "diffusion_options.pb.h"
#include "embeddings_options.pb.h"
#include "llm_options.pb.h"
#include "model_types.pb.h"
#include "stt_options.pb.h"
#include "tts_options.pb.h"
#include "vad_options.pb.h"
#include "vlm_options.pb.h"
#if defined(RAC_TEST_HAVE_SOLUTIONS)
#include "pipeline.pb.h"
#include "rac/solutions/operator_registry.hpp"
#include "rac/solutions/solution_runner.hpp"
#endif
#endif

#if defined(RAC_TEST_INTERPOSE_RAC_MEMORY)
// Enabled on static builds (where these definitions supersede
// core/src/core/rac_memory.cpp's archive member) and on shared Linux builds
// (where rac_commons uses default symbol visibility and ELF interposition
// routes calls inside librac_commons.so here). Disabled on shared macOS and
// Windows builds. rac_strdup fails for one sentinel string so a test can
// force an allocation failure inside a proto adapter.
constexpr char kOomSentinel[] = "rac-test-oom";

extern "C" {

void* rac_alloc(size_t size) {
    return size == 0 ? nullptr : std::malloc(size);
}

void rac_free(void* ptr) {
    std::free(ptr);
}

char* rac_strdup(const char* str) {
    if (!str || std::strcmp(str, kOomSentinel) == 0)
        return nullptr;
    const size_t len = std::strlen(str) + 1;
    auto* copy = static_cast<char*>(std::malloc(len));
    if (copy)
        std::memcpy(copy, str, len);
    return copy;
}

}  // extern "C"
#endif

namespace {

int test_count = 0;
int fail_count = 0;

#define CHECK(cond, label)                                                                       \
    do {                                                                                         \
        ++test_count;                                                                            \
        const bool check_result = static_cast<bool>(cond);                                       \
        if (check_result) {                                                                      \
            std::fprintf(stdout, "  ok:   %s\n", label);                                         \
        } else {                                                                                 \
            ++fail_count;                                                                        \
            std::fprintf(stderr, "  FAIL: %s (%s:%d) - %s\n", label, __FILE__, __LINE__, #cond); \
        }                                                                                        \
    } while (0)

#if defined(RAC_HAVE_PROTOBUF)

struct MockState {
    std::string model_path;
    float vad_threshold{0.015f};
};

bool g_mock_vad_fail_get_threshold = false;
bool g_mock_vad_fail_process = false;
bool g_mock_vad_fail_restore_threshold = false;
int g_mock_vad_set_threshold_calls = 0;

const std::filesystem::path& test_model_root() {
    static const auto root =
        std::filesystem::temp_directory_path() /
        ("runanywhere-nonllm-lifecycle-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    return root;
}

struct TestModelRootCleanup {
    ~TestModelRootCleanup() {
        std::error_code ignored;
        std::filesystem::remove_all(test_model_root(), ignored);
    }
};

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

rac_result_t mock_create(const char* model_id, const char*, void** out_impl) {
    if (!out_impl)
        return RAC_ERROR_NULL_POINTER;
    auto* state = new MockState();
    state->model_path = model_id ? model_id : "";
    *out_impl = state;
    return RAC_SUCCESS;
}

rac_result_t mock_initialize_with_path(void* impl, const char* model_path) {
    if (!impl || !model_path)
        return RAC_ERROR_NULL_POINTER;
    static_cast<MockState*>(impl)->model_path = model_path;
    return RAC_SUCCESS;
}

rac_result_t mock_tts_initialize(void* impl) {
    return impl ? RAC_SUCCESS : RAC_ERROR_NULL_POINTER;
}

rac_result_t mock_diffusion_initialize(void* impl, const char* model_path,
                                       const rac_diffusion_config_t*) {
    return mock_initialize_with_path(impl, model_path);
}

rac_result_t mock_cleanup(void*) {
    return RAC_SUCCESS;
}

void mock_destroy(void* impl) {
    delete static_cast<MockState*>(impl);
}

rac_result_t mock_stt_transcribe(void*, const void* audio_data, size_t audio_size,
                                 const rac_stt_options_t*, rac_stt_result_t* out_result) {
    if (!audio_data || audio_size == 0 || !out_result)
        return RAC_ERROR_NULL_POINTER;
    *out_result = {};
    out_result->text = dup_cstr("hello lifecycle");
    out_result->detected_language = dup_cstr("en");
    out_result->confidence = 0.93f;
    out_result->processing_time_ms = 12;
    return (out_result->text && out_result->detected_language) ? RAC_SUCCESS
                                                               : RAC_ERROR_OUT_OF_MEMORY;
}

rac_result_t mock_stt_transcribe_stream(void*, const void* audio_data, size_t audio_size,
                                        const rac_stt_options_t*,
                                        rac_stt_stream_callback_t callback, void* user_data) {
    if (!audio_data || audio_size == 0 || !callback)
        return RAC_ERROR_INVALID_ARGUMENT;
    callback("stream-draft", RAC_FALSE, user_data);
    callback("stream-final", RAC_TRUE, user_data);
    return RAC_SUCCESS;
}

rac_result_t mock_tts_synthesize(void*, const char* text, const rac_tts_options_t* options,
                                 rac_tts_result_t* out_result) {
    if (!text || !out_result)
        return RAC_ERROR_NULL_POINTER;
    *out_result = {};
    constexpr size_t kAudioSize = 8;
    auto* audio = static_cast<unsigned char*>(std::malloc(kAudioSize));
    if (!audio)
        return RAC_ERROR_OUT_OF_MEMORY;
    for (size_t i = 0; i < kAudioSize; ++i) {
        audio[i] = static_cast<unsigned char>(text[0] + static_cast<char>(i));
    }
    out_result->audio_data = audio;
    out_result->audio_size = kAudioSize;
    out_result->audio_format = options ? options->audio_format : RAC_AUDIO_FORMAT_PCM;
    out_result->sample_rate =
        options && options->sample_rate > 0 ? options->sample_rate : RAC_TTS_DEFAULT_SAMPLE_RATE;
    out_result->duration_ms = 250;
    out_result->processing_time_ms = 7;
    return RAC_SUCCESS;
}

rac_result_t mock_tts_synthesize_stream(void*, const char* text, const rac_tts_options_t*,
                                        rac_tts_stream_callback_t callback, void* user_data) {
    if (!text || !callback)
        return RAC_ERROR_NULL_POINTER;
    const unsigned char audio[4] = {};
    callback(audio, sizeof(audio), user_data);
    return RAC_SUCCESS;
}

rac_result_t mock_vad_process(void* impl, const float* samples, size_t num_samples,
                              rac_bool_t* out_is_speech) {
    if (!impl || !samples || !out_is_speech)
        return RAC_ERROR_NULL_POINTER;
    if (g_mock_vad_fail_process)
        return RAC_ERROR_INFERENCE_FAILED;
    const auto* state = static_cast<const MockState*>(impl);
    double sum = 0.0;
    for (size_t i = 0; i < num_samples; ++i) {
        sum += std::fabs(samples[i]);
    }
    const double average = num_samples > 0 ? sum / static_cast<double>(num_samples) : 0.0;
    *out_is_speech = average > state->vad_threshold ? RAC_TRUE : RAC_FALSE;
    return RAC_SUCCESS;
}

rac_result_t mock_vad_set_threshold(void* impl, float threshold) {
    if (!impl)
        return RAC_ERROR_NULL_POINTER;
    ++g_mock_vad_set_threshold_calls;
    if (g_mock_vad_fail_restore_threshold && g_mock_vad_set_threshold_calls == 2)
        return RAC_ERROR_INFERENCE_FAILED;
    static_cast<MockState*>(impl)->vad_threshold = threshold;
    return RAC_SUCCESS;
}

rac_result_t mock_vad_get_threshold(void* impl, float* out_threshold) {
    if (!impl || !out_threshold)
        return RAC_ERROR_NULL_POINTER;
    if (g_mock_vad_fail_get_threshold)
        return RAC_ERROR_INFERENCE_FAILED;
    *out_threshold = static_cast<const MockState*>(impl)->vad_threshold;
    return RAC_SUCCESS;
}

rac_result_t mock_vad_process_with_threshold(void* impl, const float* samples, size_t num_samples,
                                             float threshold, rac_bool_t* out_is_speech) {
    if (!impl || !samples || !out_is_speech)
        return RAC_ERROR_NULL_POINTER;
    auto* state = static_cast<MockState*>(impl);
    const float saved = state->vad_threshold;
    state->vad_threshold = threshold;
    const rac_result_t rc = mock_vad_process(impl, samples, num_samples, out_is_speech);
    state->vad_threshold = saved;
    return rc;
}

rac_bool_t mock_vad_is_speech_active(void*) {
    return RAC_FALSE;
}

rac_result_t mock_embeddings_batch(void*, const char* const* texts, size_t num_texts,
                                   const rac_embeddings_options_t*,
                                   rac_embeddings_result_t* out_result) {
    if (!texts || !out_result)
        return RAC_ERROR_NULL_POINTER;
    *out_result = {};
    out_result->num_embeddings = num_texts;
    out_result->dimension = 3;
    out_result->processing_time_ms = 5;
    out_result->total_tokens = static_cast<int32_t>(num_texts * 2);
    out_result->embeddings = static_cast<rac_embedding_vector_t*>(
        std::calloc(num_texts, sizeof(rac_embedding_vector_t)));
    if (!out_result->embeddings)
        return RAC_ERROR_OUT_OF_MEMORY;
    for (size_t i = 0; i < num_texts; ++i) {
        auto& vector = out_result->embeddings[i];
        vector.dimension = out_result->dimension;
        vector.data = static_cast<float*>(std::malloc(sizeof(float) * vector.dimension));
        if (!vector.data)
            return RAC_ERROR_OUT_OF_MEMORY;
        vector.data[0] = static_cast<float>(i);
        vector.data[1] = static_cast<float>(std::strlen(texts[i]));
        vector.data[2] = 1.0f;
    }
    return RAC_SUCCESS;
}

rac_result_t mock_diffusion_generate(void*, const rac_diffusion_options_t* options,
                                     rac_diffusion_result_t* out_result) {
    if (!options || !out_result)
        return RAC_ERROR_NULL_POINTER;
    *out_result = {};
    out_result->width = options->width;
    out_result->height = options->height;
    out_result->seed_used = options->seed >= 0 ? options->seed : 42;
    out_result->generation_time_ms = 33;
    out_result->error_code = RAC_SUCCESS;
    out_result->image_size =
        static_cast<size_t>(out_result->width) * static_cast<size_t>(out_result->height) * 4U;
    out_result->image_data = static_cast<uint8_t*>(std::malloc(out_result->image_size));
    if (!out_result->image_data)
        return RAC_ERROR_OUT_OF_MEMORY;
    std::memset(out_result->image_data, 0x7f, out_result->image_size);
    return RAC_SUCCESS;
}

runanywhere::v1::ModelInfo build_model(const char* id, runanywhere::v1::ModelCategory category) {
    runanywhere::v1::ModelInfo model;
    model.set_id(id);
    model.set_name(id);
    model.set_category(category);
    model.set_format(runanywhere::v1::MODEL_FORMAT_ONNX);
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_ONNX);
    const auto model_path = test_model_root() / (std::string(id) + ".onnx");
    std::ofstream(model_path, std::ios::binary).put('\0');
    model.set_local_path(model_path.string());
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    model.set_is_available(true);
    return model;
}

bool register_model(rac_model_registry_handle_t registry, const runanywhere::v1::ModelInfo& model) {
    std::vector<uint8_t> bytes;
    return serialize(model, &bytes) &&
           rac_model_registry_register_proto(registry, bytes.empty() ? nullptr : bytes.data(),
                                             bytes.size()) == RAC_SUCCESS;
}

bool load_model(rac_model_registry_handle_t registry, const char* model_id) {
    runanywhere::v1::ModelLoadRequest request;
    request.set_model_id(model_id);
    std::vector<uint8_t> bytes;
    if (!serialize(request, &bytes))
        return false;

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc =
        rac_model_lifecycle_load_proto(registry, bytes.data(), bytes.size(), &out);
    runanywhere::v1::ModelLoadResult result;
    const bool ok = rc == RAC_SUCCESS && parse_buffer(out, &result) && result.has_error() == false;
    rac_proto_buffer_free(&out);
    return ok;
}

rac_engine_vtable_t make_mock_vtable(rac_stt_service_ops_t* stt_ops, rac_tts_service_ops_t* tts_ops,
                                     rac_vad_service_ops_ext_v1_t* vad_ops_ext,
                                     rac_embeddings_service_ops_t* embeddings_ops,
                                     rac_diffusion_service_ops_t* diffusion_ops) {
    static const uint32_t kOnnxFormats[] = {
        static_cast<uint32_t>(runanywhere::v1::MODEL_FORMAT_ONNX)};
    rac_engine_vtable_t v{};
    v.metadata.abi_version = RAC_PLUGIN_API_VERSION;
    v.metadata.name = "onnx";
    v.metadata.display_name = "mock ONNX lifecycle ops";
    v.metadata.engine_version = "0.0.0";
    v.metadata.priority = 10000;
    v.metadata.formats = kOnnxFormats;
    v.metadata.formats_count = 1;
    v.metadata.capability_flags = RAC_ENGINE_CAP_VAD_GET_THRESHOLD_V1;
    v.stt_ops = stt_ops;
    v.tts_ops = tts_ops;
    v.vad_ops = &vad_ops_ext->legacy;
    v.embedding_ops = embeddings_ops;
    v.diffusion_ops = diffusion_ops;
    return v;
}

rac_vad_service_ops_ext_v1_t* g_mock_vad_ops_ext = nullptr;

bool install_mock_plugin() {
    rac_stt_service_ops_t stt_ops{};
    stt_ops.initialize = mock_initialize_with_path;
    stt_ops.transcribe = mock_stt_transcribe;
    stt_ops.transcribe_stream = mock_stt_transcribe_stream;
    stt_ops.cleanup = mock_cleanup;
    stt_ops.destroy = mock_destroy;
    stt_ops.create = mock_create;

    rac_tts_service_ops_t tts_ops{};
    tts_ops.initialize = mock_tts_initialize;
    tts_ops.synthesize = mock_tts_synthesize;
    tts_ops.synthesize_stream = mock_tts_synthesize_stream;
    tts_ops.cleanup = mock_cleanup;
    tts_ops.destroy = mock_destroy;
    tts_ops.create = mock_create;

    rac_vad_service_ops_ext_v1_t vad_ops_ext{};
    rac_vad_service_ops_t& vad_ops = vad_ops_ext.legacy;
    vad_ops.process = mock_vad_process;
    vad_ops.set_threshold = mock_vad_set_threshold;
    vad_ops.is_speech_active = mock_vad_is_speech_active;
    vad_ops.destroy = mock_destroy;
    vad_ops.initialize = mock_initialize_with_path;
    vad_ops.create = mock_create;
    vad_ops_ext.get_threshold = mock_vad_get_threshold;
    vad_ops_ext.process_with_threshold = mock_vad_process_with_threshold;

    rac_embeddings_service_ops_t embeddings_ops{};
    embeddings_ops.initialize = mock_initialize_with_path;
    embeddings_ops.embed_batch = mock_embeddings_batch;
    embeddings_ops.cleanup = mock_cleanup;
    embeddings_ops.destroy = mock_destroy;
    embeddings_ops.create = mock_create;

    rac_diffusion_service_ops_t diffusion_ops{};
    diffusion_ops.initialize = mock_diffusion_initialize;
    diffusion_ops.generate = mock_diffusion_generate;
    diffusion_ops.cleanup = mock_cleanup;
    diffusion_ops.destroy = mock_destroy;
    diffusion_ops.create = mock_create;

    static rac_stt_service_ops_t static_stt_ops;
    static rac_tts_service_ops_t static_tts_ops;
    static rac_vad_service_ops_ext_v1_t static_vad_ops;
    static rac_embeddings_service_ops_t static_embeddings_ops;
    static rac_diffusion_service_ops_t static_diffusion_ops;
    static rac_engine_vtable_t static_vtable;

    static_stt_ops = stt_ops;
    static_tts_ops = tts_ops;
    static_vad_ops = vad_ops_ext;
    g_mock_vad_ops_ext = &static_vad_ops;
    static_embeddings_ops = embeddings_ops;
    static_diffusion_ops = diffusion_ops;
    static_vtable = make_mock_vtable(&static_stt_ops, &static_tts_ops, &static_vad_ops,
                                     &static_embeddings_ops, &static_diffusion_ops);

    (void)rac_plugin_unregister("onnx");
    return rac_plugin_register(&static_vtable) == RAC_SUCCESS;
}

int test_lifecycle_proto_operations(rac_model_registry_handle_t registry) {
    rac_model_lifecycle_reset();
    CHECK(install_mock_plugin(), "mock non-LLM lifecycle plugin registers");

    CHECK(register_model(registry, build_model("lifecycle.stt",
                                               runanywhere::v1::MODEL_CATEGORY_SPEECH_RECOGNITION)),
          "STT lifecycle model registers");
    CHECK(register_model(registry, build_model("lifecycle.tts",
                                               runanywhere::v1::MODEL_CATEGORY_SPEECH_SYNTHESIS)),
          "TTS lifecycle model registers");
    CHECK(register_model(registry,
                         build_model("lifecycle.vad",
                                     runanywhere::v1::MODEL_CATEGORY_VOICE_ACTIVITY_DETECTION)),
          "VAD lifecycle model registers");
    CHECK(register_model(registry, build_model("lifecycle.embeddings",
                                               runanywhere::v1::MODEL_CATEGORY_EMBEDDING)),
          "embeddings lifecycle model registers");
    CHECK(register_model(registry, build_model("lifecycle.diffusion",
                                               runanywhere::v1::MODEL_CATEGORY_IMAGE_GENERATION)),
          "diffusion lifecycle model registers");

    CHECK(load_model(registry, "lifecycle.stt"), "STT lifecycle model loads");
    CHECK(load_model(registry, "lifecycle.tts"), "TTS lifecycle model loads");
    CHECK(load_model(registry, "lifecycle.vad"), "VAD lifecycle model loads");
    CHECK(load_model(registry, "lifecycle.embeddings"), "embeddings lifecycle model loads");
    CHECK(load_model(registry, "lifecycle.diffusion"), "diffusion lifecycle model loads");

    int16_t stt_samples[] = {0, 1200, -1200, 0};
    runanywhere::v1::STTTranscriptionRequest stt_request;
    stt_request.set_request_id("stt-1");
    auto* stt_audio = stt_request.mutable_audio();
    stt_audio->set_audio_data(reinterpret_cast<const char*>(stt_samples), sizeof(stt_samples));
    stt_audio->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_S16_LE);
    stt_audio->set_audio_format(runanywhere::v1::AUDIO_FORMAT_PCM);
    stt_audio->set_sample_rate(16000);
    stt_request.mutable_options()->set_language("en-US");
    std::vector<uint8_t> bytes;
    CHECK(serialize(stt_request, &bytes), "STT lifecycle request serializes");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_stt_transcribe_lifecycle_proto(bytes.data(), bytes.size(), &out);
    runanywhere::v1::STTOutput stt_output;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &stt_output),
          "STT lifecycle ABI returns STTOutput");
    CHECK(stt_output.text() == "hello lifecycle", "STT lifecycle ABI uses loaded STT ops");
    CHECK(stt_output.metadata().model_id() == "lifecycle.stt",
          "STT lifecycle output carries loaded model id");
    rac_proto_buffer_free(&out);

    // Lifecycle-owned STT streaming should emit the canonical STTStreamEvent
    // envelope (STARTED → PARTIAL → FINAL) off the mock backend's
    // transcribe_stream callbacks.
    {
        std::vector<runanywhere::v1::STTStreamEvent> stream_events;
        auto stream_cb = [](const uint8_t* data, size_t size, void* user_data) {
            auto* out = static_cast<std::vector<runanywhere::v1::STTStreamEvent>*>(user_data);
            runanywhere::v1::STTStreamEvent event;
            if (event.ParseFromArray(data, static_cast<int>(size))) {
                out->push_back(event);
            }
        };
        std::vector<uint8_t> stream_bytes;
        CHECK(serialize(stt_request, &stream_bytes), "STT lifecycle stream request serializes");
        rc = rac_stt_transcribe_stream_lifecycle_proto(stream_bytes.data(), stream_bytes.size(),
                                                       stream_cb, &stream_events);
        CHECK(rc == RAC_SUCCESS, "STT lifecycle stream ABI returns success");
        CHECK(stream_events.size() == 3,
              "STT lifecycle stream ABI emits started, partial and final events");
        if (stream_events.size() == 3) {
            CHECK(stream_events[0].kind() == runanywhere::v1::STT_STREAM_EVENT_KIND_STARTED &&
                      stream_events[0].seq() == 1,
                  "STT lifecycle stream first event is STARTED with seq=1");
            CHECK(stream_events[1].kind() == runanywhere::v1::STT_STREAM_EVENT_KIND_PARTIAL &&
                      stream_events[1].has_partial() &&
                      stream_events[1].partial().text() == "stream-draft" &&
                      !stream_events[1].partial().is_final(),
                  "STT lifecycle stream second event is PARTIAL with draft text");
            CHECK(stream_events[2].kind() == runanywhere::v1::STT_STREAM_EVENT_KIND_FINAL &&
                      stream_events[2].has_partial() && stream_events[2].partial().is_final() &&
                      stream_events[2].has_final_output() &&
                      stream_events[2].final_output().text() == "stream-final",
                  "STT lifecycle stream third event is FINAL with final text");
            CHECK(stream_events[0].seq() == 1 && stream_events[1].seq() == 2 &&
                      stream_events[2].seq() == 3,
                  "STT lifecycle stream sequence is monotonic");
            const std::string request_id = stream_events[0].request_id();
            CHECK(!request_id.empty() && stream_events[1].request_id() == request_id &&
                      stream_events[2].request_id() == request_id,
                  "STT lifecycle stream request_id is stable across events");
        }
    }

    runanywhere::v1::TTSSynthesisRequest tts_request;
    tts_request.set_request_id("tts-1");
    tts_request.set_text("hello");
    tts_request.mutable_options()->set_voice("voice-a");
    tts_request.mutable_options()->set_language_code("en-US");
    tts_request.mutable_options()->set_sample_rate(24000);
    CHECK(serialize(tts_request, &bytes), "TTS lifecycle request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_tts_synthesize_lifecycle_proto(bytes.data(), bytes.size(), &out);
    runanywhere::v1::TTSOutput tts_output;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &tts_output),
          "TTS lifecycle ABI returns TTSOutput");
    CHECK(tts_output.audio_data().size() == 8, "TTS lifecycle ABI uses loaded TTS ops");
    CHECK(tts_output.sample_rate() == 24000, "TTS lifecycle ABI preserves TTS sample rate");
    CHECK(tts_output.metadata().voice_id() == "voice-a",
          "TTS lifecycle output carries requested voice id");
    CHECK(tts_output.is_final(), "TTS lifecycle output marks one-shot result final");
    rac_proto_buffer_free(&out);

#if defined(RAC_TEST_INTERPOSE_RAC_MEMORY)
    // An allocation failure while converting TTSOptions is reported as
    // out-of-memory at every call site, not as a malformed request.
    {
        auto noop_stream_cb = [](const uint8_t*, size_t, void*) {};
        auto expect_oom = [&](const runanywhere::v1::TTSSynthesisRequest& request,
                              const char* field) {
            std::vector<uint8_t> oom_bytes;
            CHECK(serialize(request, &oom_bytes), "TTS OOM request serializes");
            const std::string prefix = std::string("TTS ") + field + " allocation failure ";

            rac_proto_buffer_t oom_out;
            rac_proto_buffer_init(&oom_out);
            const rac_result_t oom_rc =
                rac_tts_synthesize_lifecycle_proto(oom_bytes.data(), oom_bytes.size(), &oom_out);
            CHECK(oom_rc == RAC_ERROR_OUT_OF_MEMORY && oom_out.status == RAC_ERROR_OUT_OF_MEMORY,
                  (prefix + "is OUT_OF_MEMORY on the lifecycle ABI").c_str());
            rac_proto_buffer_free(&oom_out);

            CHECK(rac_tts_synthesize_stream_lifecycle_proto(oom_bytes.data(), oom_bytes.size(),
                                                            noop_stream_cb,
                                                            nullptr) == RAC_ERROR_OUT_OF_MEMORY,
                  (prefix + "is OUT_OF_MEMORY on the lifecycle stream ABI").c_str());

            int dummy_handle = 0;
            uint64_t session_id = 0;
            CHECK(rac_tts_stream_start_proto(&dummy_handle, oom_bytes.data(), oom_bytes.size(),
                                             &session_id) == RAC_ERROR_OUT_OF_MEMORY &&
                      session_id == 0,
                  (prefix + "is OUT_OF_MEMORY on the stream-session ABI").c_str());
        };

        runanywhere::v1::TTSSynthesisRequest oom_language = tts_request;
        oom_language.mutable_options()->set_language_code(kOomSentinel);
        expect_oom(oom_language, "language");

        runanywhere::v1::TTSSynthesisRequest oom_voice = tts_request;
        oom_voice.mutable_options()->set_voice(kOomSentinel);
        expect_oom(oom_voice, "voice");
    }
#endif

    // Malformed request bytes still surface as a decoding error.
    {
        const uint8_t malformed[] = {0x0a, 0x05, 'h'};
        rac_proto_buffer_t bad_out;
        rac_proto_buffer_init(&bad_out);
        CHECK(rac_tts_synthesize_lifecycle_proto(malformed, sizeof(malformed), &bad_out) ==
                  RAC_ERROR_DECODING_ERROR,
              "malformed TTS request is DECODING_ERROR on the lifecycle ABI");
        rac_proto_buffer_free(&bad_out);
        CHECK(rac_tts_synthesize_stream_lifecycle_proto(
                  malformed, sizeof(malformed), [](const uint8_t*, size_t, void*) {}, nullptr) ==
                  RAC_ERROR_DECODING_ERROR,
              "malformed TTS request is DECODING_ERROR on the lifecycle stream ABI");
        int dummy_handle = 0;
        uint64_t session_id = 0;
        CHECK(rac_tts_stream_start_proto(&dummy_handle, malformed, sizeof(malformed),
                                         &session_id) == RAC_ERROR_DECODING_ERROR,
              "malformed TTS request is DECODING_ERROR on the stream-session ABI");
    }

    float vad_samples[] = {0.0f, 0.4f, -0.4f, 0.0f};
    runanywhere::v1::VADProcessRequest vad_request;
    // VADProcessRequest has no request_id field (only audio + options).
    auto* vad_audio = vad_request.mutable_audio();
    vad_audio->set_audio_data(reinterpret_cast<const char*>(vad_samples), sizeof(vad_samples));
    vad_audio->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE);
    vad_audio->set_sample_rate(16000);
    vad_audio->set_channels(1);
    vad_request.mutable_options()->set_activation_threshold(0.1f);
    CHECK(serialize(vad_request, &bytes), "VAD lifecycle request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
    runanywhere::v1::VADResult vad_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &vad_result),
          "VAD lifecycle ABI returns VADResult");
    CHECK(vad_result.is_speech(), "VAD lifecycle ABI uses loaded VAD ops");
    CHECK(vad_result.duration_ms() > 0, "VAD lifecycle result carries duration");
    rac_proto_buffer_free(&out);

    runanywhere::v1::EmbeddingsRequest embeddings_request;
    embeddings_request.set_request_id("emb-1");
    embeddings_request.set_model_id("lifecycle.embeddings");
    embeddings_request.add_texts("alpha");
    embeddings_request.add_texts("beta");
    CHECK(serialize(embeddings_request, &bytes), "embeddings lifecycle request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_embeddings_embed_batch_lifecycle_proto(bytes.data(), bytes.size(), &out);
    runanywhere::v1::EmbeddingsResult embeddings_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &embeddings_result),
          "embeddings lifecycle ABI returns EmbeddingsResult");
    CHECK(embeddings_result.vectors_size() == 2,
          "embeddings lifecycle ABI uses loaded embeddings ops");
    CHECK(embeddings_result.model_id() == "lifecycle.embeddings",
          "embeddings lifecycle result carries loaded model id");
    // EmbeddingVector.text was deleted outright (dead surface, no consumer);
    // vectors[i] corresponds to texts[i] by position, not by echoed text.
    CHECK(embeddings_result.vectors(0).input_index() == 0,
          "embeddings lifecycle result preserves positional ordering");
    rac_proto_buffer_free(&out);

    runanywhere::v1::EmbeddingsRequest embeddings_empty_entry_request = embeddings_request;
    embeddings_empty_entry_request.clear_texts();
    embeddings_empty_entry_request.add_texts("alpha");
    embeddings_empty_entry_request.add_texts("");
    embeddings_empty_entry_request.add_texts("beta");
    CHECK(serialize(embeddings_empty_entry_request, &bytes),
          "embeddings empty-entry request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_embeddings_embed_batch_lifecycle_proto(bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT && out.status == RAC_ERROR_INVALID_ARGUMENT,
          "embeddings lifecycle ABI rejects empty entries without shifting indices");
    rac_proto_buffer_free(&out);

    runanywhere::v1::DiffusionGenerationRequest diffusion_request;
    // DiffusionGenerationRequest has no request_id field (only options + model_id).
    diffusion_request.set_model_id("lifecycle.diffusion");
    auto* diffusion_options = diffusion_request.mutable_options();
    diffusion_options->set_prompt("a lifecycle image");
    diffusion_options->set_width(4);
    diffusion_options->set_height(2);
    diffusion_options->set_steps(1);
    diffusion_options->set_seed(123);
    CHECK(serialize(diffusion_request, &bytes), "diffusion lifecycle request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_diffusion_generate_lifecycle_proto(bytes.data(), bytes.size(), &out);
    runanywhere::v1::DiffusionResult diffusion_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &diffusion_result),
          "diffusion lifecycle ABI returns DiffusionResult");
    // DiffusionResult.width/height/image_data were replaced by a repeated
    // `images` field (one DiffusionImage per requested image; commons emits
    // exactly one until the C ABI grows a list) carrying its own width/
    // height/data per entry.
    CHECK(diffusion_result.images_size() == 1, "diffusion lifecycle result carries one image");
    CHECK(diffusion_result.images(0).width() == 4 && diffusion_result.images(0).height() == 2,
          "diffusion lifecycle ABI uses loaded diffusion ops");
    CHECK(diffusion_result.images(0).data().size() == 32,
          "diffusion lifecycle result carries generated bytes");
    rac_proto_buffer_free(&out);

    embeddings_request.set_model_id("other.embeddings");
    CHECK(serialize(embeddings_request, &bytes), "embeddings mismatched model request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_embeddings_embed_batch_lifecycle_proto(bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT && out.status == RAC_ERROR_INVALID_ARGUMENT,
          "embeddings lifecycle ABI rejects mismatched model id");
    rac_proto_buffer_free(&out);

    rac_model_lifecycle_reset();
    rac_plugin_unregister("onnx");
    return 0;
}

#if defined(RAC_HAVE_PROTOBUF)
MockState* g_facade_vad_state = nullptr;

rac_result_t facade_vad_create(const char*, void*, rac_handle_t* out_service) {
    if (!out_service || !g_mock_vad_ops_ext)
        return RAC_ERROR_NULL_POINTER;
    auto* state = new MockState();
    auto* service = static_cast<rac_vad_service_t*>(std::malloc(sizeof(rac_vad_service_t)));
    if (!state || !service) {
        delete state;
        std::free(service);
        return RAC_ERROR_OUT_OF_MEMORY;
    }
    service->ops = &g_mock_vad_ops_ext->legacy;
    service->impl = state;
    service->model_id = dup_cstr("facade.vad");
    service->get_threshold = g_mock_vad_ops_ext->get_threshold;
    service->process_with_threshold = g_mock_vad_ops_ext->process_with_threshold;
    g_facade_vad_state = state;
    *out_service = service;
    return RAC_SUCCESS;
}

void facade_vad_destroy(rac_handle_t service, void*) {
    auto* s = static_cast<rac_vad_service_t*>(service);
    if (!s)
        return;
    if (s->ops && s->ops->destroy)
        s->ops->destroy(s->impl);
    if (s->impl == g_facade_vad_state)
        g_facade_vad_state = nullptr;
    std::free(const_cast<char*>(s->model_id));
    std::free(s);
}

// The per-handle lifecycle facade must expose the VAD extended ops it cached
// on the service wrapper; otherwise explicit thresholds leak into later
// omitted-threshold requests.
int test_lifecycle_facade_vad_threshold() {
    rac_model_lifecycle_reset();
    CHECK(install_mock_plugin(), "mock VAD plugin registers for facade threshold test");

    rac_lifecycle_config_t config{};
    config.resource_type = RAC_RESOURCE_TYPE_VAD_MODEL;
    config.logger_category = "VAD.Facade.Test";
    rac_handle_t manager = nullptr;
    CHECK(rac_lifecycle_create(&config, facade_vad_create, facade_vad_destroy, &manager) ==
                  RAC_SUCCESS &&
              manager != nullptr,
          "VAD lifecycle facade creates");
    rac_handle_t service = nullptr;
    CHECK(rac_lifecycle_load(manager, "/tmp/facade-vad", "facade.vad", "Facade VAD",
                             &service) == RAC_SUCCESS &&
              service != nullptr,
          "VAD lifecycle facade loads");
    CHECK(g_facade_vad_state != nullptr && g_facade_vad_state->vad_threshold == 0.015f,
          "facade VAD starts at its initial threshold");

    float samples[] = {0.01f, -0.01f, 0.01f, -0.01f};
    const auto process_request = [&](bool with_threshold, bool expected_speech) {
        runanywhere::v1::VADProcessRequest request;
        auto* audio = request.mutable_audio();
        audio->set_audio_data(reinterpret_cast<const char*>(samples), sizeof(samples));
        audio->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE);
        audio->set_sample_rate(16000);
        audio->set_channels(1);
        if (with_threshold)
            request.mutable_options()->set_activation_threshold(0.0f);
        std::vector<uint8_t> bytes;
        CHECK(serialize(request, &bytes), "facade VAD request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc = rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        runanywhere::v1::VADResult result;
        const bool parsed = rc == RAC_SUCCESS && parse_buffer(out, &result);
        rac_proto_buffer_free(&out);
        CHECK(parsed, "facade VAD request succeeds");
        CHECK(result.is_speech() == expected_speech,
              "facade VAD applies the request threshold");
    };

    process_request(true, true);
    CHECK(g_facade_vad_state != nullptr && g_facade_vad_state->vad_threshold == 0.015f,
          "facade VAD restores its threshold after an explicit override");
    process_request(false, false);

    CHECK(rac_lifecycle_unload(manager) == RAC_SUCCESS, "VAD lifecycle facade unloads");
    rac_lifecycle_destroy(manager);
    rac_model_lifecycle_reset();
    return 0;
}
#endif

int test_portable_source_blockers() {
    runanywhere::v1::STTTranscriptionRequest stt_request;
    stt_request.mutable_audio()->set_file_uri("file:///tmp/audio.wav");
    std::vector<uint8_t> bytes;
    CHECK(serialize(stt_request, &bytes), "STT file-uri request serializes");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_stt_transcribe_lifecycle_proto(bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_ERROR_NOT_SUPPORTED && out.status == RAC_ERROR_NOT_SUPPORTED,
          "STT lifecycle ABI rejects native file URI source");
    rac_proto_buffer_free(&out);

    // VADAudioSource.adapter_handle was deleted outright (no SDK set it, no
    // engine read it -- same dead surface as STTAudioSource's). The
    // remaining portable-ABI blocker is a container-encoded native format:
    // decode_vad_samples only understands PCM_F32_LE/PCM_S16_LE (and
    // UNSPECIFIED, treated as F32_LE) and rejects AUDIO_ENCODING_CONTAINER.
    runanywhere::v1::VADProcessRequest vad_request;
    vad_request.mutable_audio()->set_audio_data("native-container-bytes");
    vad_request.mutable_audio()->set_encoding(runanywhere::v1::AUDIO_ENCODING_CONTAINER);
    CHECK(serialize(vad_request, &bytes), "VAD container-encoding request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_ERROR_NOT_SUPPORTED && out.status == RAC_ERROR_NOT_SUPPORTED,
          "VAD lifecycle ABI rejects native adapter handle source");
    rac_proto_buffer_free(&out);
    return 0;
}

// The options adapters report their failures by kind: a null destination is
// NULL_POINTER, a malformed request is DECODING_ERROR, and a failed allocation
// is OUT_OF_MEMORY, so a caller can tell a bad request from memory pressure.
int test_options_adapter_result_codes() {
    runanywhere::v1::STTOptions stt;
    CHECK(rac::foundation::rac_stt_options_from_proto(stt, nullptr) == RAC_ERROR_NULL_POINTER,
          "STT options adapter rejects a null destination");

    // normalize=false is written before the n_threads check rejects the
    // request, so this also proves out is reset rather than left half-written.
    runanywhere::v1::EmbeddingsOptions embeddings;
    embeddings.set_normalize(false);
    embeddings.set_n_threads(-1);
    rac_embeddings_options_t embeddings_raw = RAC_EMBEDDINGS_OPTIONS_DEFAULT;
    const rac_embeddings_options_t embeddings_defaults = RAC_EMBEDDINGS_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_embeddings_options_from_proto(embeddings, &embeddings_raw) ==
                  RAC_ERROR_DECODING_ERROR &&
              embeddings_raw.normalize == embeddings_defaults.normalize,
          "embeddings options adapter reports an out-of-range value as DECODING_ERROR and "
          "resets out");

    // An image that is not a PNG/JPEG container is a malformed request, not an
    // allocation failure.
    runanywhere::v1::DiffusionGenerationOptions bad_image;
    bad_image.set_prompt("a cat");
    bad_image.set_image("not-an-image");
    bad_image.set_image_media_type("image/png");
    rac_diffusion_options_t diffusion_raw = RAC_DIFFUSION_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_diffusion_options_from_proto(bad_image, &diffusion_raw) ==
                  RAC_ERROR_DECODING_ERROR &&
              diffusion_raw.prompt == nullptr && diffusion_raw.input_image_data == nullptr,
          "diffusion options adapter reports a mismatched image as DECODING_ERROR");

    runanywhere::v1::DiffusionGenerationOptions mask_only;
    mask_only.set_prompt("a cat");
    mask_only.set_width(768);
    mask_only.set_mask_image("\x89PNG\r\n\x1a\n");
    const auto& defaults = RAC_DIFFUSION_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_diffusion_options_from_proto(mask_only, &diffusion_raw) ==
                  RAC_ERROR_DECODING_ERROR &&
              diffusion_raw.prompt == defaults.prompt &&
              diffusion_raw.input_image_data == defaults.input_image_data &&
              diffusion_raw.input_image_size == defaults.input_image_size &&
              diffusion_raw.mask_data == defaults.mask_data &&
              diffusion_raw.mask_size == defaults.mask_size &&
              diffusion_raw.width == defaults.width && diffusion_raw.mode == defaults.mode,
          "diffusion options adapter rejects a mask without an image and resets out");

#if defined(RAC_TEST_INTERPOSE_RAC_MEMORY)
    {
        runanywhere::v1::DiffusionGenerationOptions oom_prompt;
        oom_prompt.set_prompt(kOomSentinel);
        diffusion_raw = RAC_DIFFUSION_OPTIONS_DEFAULT;
        CHECK(rac::foundation::rac_diffusion_options_from_proto(oom_prompt, &diffusion_raw) ==
                      RAC_ERROR_OUT_OF_MEMORY &&
                  diffusion_raw.prompt == nullptr,
              "diffusion prompt allocation failure is OUT_OF_MEMORY");

        // The prompt copy succeeds first, so this also proves it is released.
        runanywhere::v1::DiffusionGenerationOptions oom_negative;
        oom_negative.set_prompt("a cat");
        oom_negative.set_negative_prompt(kOomSentinel);
        diffusion_raw = RAC_DIFFUSION_OPTIONS_DEFAULT;
        CHECK(rac::foundation::rac_diffusion_options_from_proto(oom_negative, &diffusion_raw) ==
                      RAC_ERROR_OUT_OF_MEMORY &&
                  diffusion_raw.prompt == nullptr && diffusion_raw.negative_prompt == nullptr,
              "diffusion negative-prompt allocation failure is OUT_OF_MEMORY with no leftovers");
    }
    {
        runanywhere::v1::LLMGenerationOptions oom_system;
        oom_system.set_system_prompt(kOomSentinel);
        rac_vlm_options_t vlm_raw = RAC_VLM_OPTIONS_DEFAULT;
        CHECK(rac::foundation::rac_vlm_options_from_proto(oom_system, nullptr, &vlm_raw) ==
                      RAC_ERROR_OUT_OF_MEMORY &&
                  vlm_raw.system_prompt == nullptr,
              "VLM system-prompt allocation failure is OUT_OF_MEMORY");

        // The chat template is allocated before the marker override fails.
        runanywhere::v1::LLMGenerationOptions plain;
        runanywhere::v1::VLMVisionOptions oom_marker;
        oom_marker.mutable_custom_chat_template()->set_template_text("{{prompt}}");
        oom_marker.set_image_marker_override(kOomSentinel);
        vlm_raw = RAC_VLM_OPTIONS_DEFAULT;
        CHECK(rac::foundation::rac_vlm_options_from_proto(plain, &oom_marker, &vlm_raw) ==
                      RAC_ERROR_OUT_OF_MEMORY &&
                  vlm_raw.custom_chat_template == nullptr &&
                  vlm_raw.image_marker_override == nullptr,
              "VLM marker-override allocation failure is OUT_OF_MEMORY with no leftovers");

        runanywhere::v1::LLMGenerationOptions oom_stop;
        oom_stop.set_system_prompt("be brief");
        oom_stop.add_stop_sequences(kOomSentinel);
        vlm_raw = RAC_VLM_OPTIONS_DEFAULT;
        CHECK(rac::foundation::rac_vlm_options_from_proto(oom_stop, nullptr, &vlm_raw) ==
                      RAC_ERROR_OUT_OF_MEMORY &&
                  vlm_raw.system_prompt == nullptr && vlm_raw.stop_sequences == nullptr,
              "VLM stop-sequence allocation failure is OUT_OF_MEMORY with no leftovers");
    }
#endif
    return 0;
}

// idl/llm_options.proto: an explicit top_p of 0 reaches the VLM engine, while
// max_output_tokens and repeat_penalty have no usable zero, so 0 keeps the
// RAC_VLM_OPTIONS_DEFAULT value, the same as an absent field.
int test_vlm_options_explicit_zero() {
    const rac_vlm_options_t defaults = RAC_VLM_OPTIONS_DEFAULT;
    runanywhere::v1::LLMGenerationOptions zeros;
    zeros.set_max_output_tokens(0);
    zeros.set_top_p(0.0f);
    zeros.set_repeat_penalty(0.0f);
    rac_vlm_options_t vlm_raw = RAC_VLM_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_vlm_options_from_proto(zeros, nullptr, &vlm_raw) == RAC_SUCCESS,
          "VLM options adapter accepts explicit zeros");
    CHECK(vlm_raw.top_p == 0.0f, "VLM options adapter honours an explicit top_p of 0");
    CHECK(vlm_raw.max_tokens == defaults.max_tokens,
          "VLM options adapter keeps the default max_tokens for max_output_tokens 0");
    CHECK(vlm_raw.repetition_penalty == defaults.repetition_penalty,
          "VLM options adapter keeps the default repetition_penalty for repeat_penalty 0");
    rac::foundation::rac_vlm_options_free_owned(&vlm_raw);

    runanywhere::v1::LLMGenerationOptions values;
    values.set_max_output_tokens(64);
    values.set_top_p(0.5f);
    values.set_repeat_penalty(1.3f);
    vlm_raw = RAC_VLM_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_vlm_options_from_proto(values, nullptr, &vlm_raw) == RAC_SUCCESS &&
              vlm_raw.max_tokens == 64 && vlm_raw.top_p == 0.5f &&
              vlm_raw.repetition_penalty == 1.3f,
          "VLM options adapter forwards non-zero values");
    rac::foundation::rac_vlm_options_free_owned(&vlm_raw);

    runanywhere::v1::LLMGenerationOptions out_of_range;
    out_of_range.set_top_p(-0.5f);
    vlm_raw = RAC_VLM_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_vlm_options_from_proto(out_of_range, nullptr, &vlm_raw) ==
                  RAC_SUCCESS &&
              vlm_raw.top_p == 0.0f,
          "VLM options adapter clamps a negative top_p to 0");
    rac::foundation::rac_vlm_options_free_owned(&vlm_raw);
    out_of_range.set_top_p(1.5f);
    vlm_raw = RAC_VLM_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_vlm_options_from_proto(out_of_range, nullptr, &vlm_raw) ==
                  RAC_SUCCESS &&
              vlm_raw.top_p == 1.0f,
          "VLM options adapter clamps a top_p above 1 to 1");
    rac::foundation::rac_vlm_options_free_owned(&vlm_raw);
    return 0;
}

#if defined(RAC_TEST_HAVE_SOLUTIONS)
class DetectVoiceForwardNode final : public rac::solutions::OperatorNode {
   public:
    explicit DetectVoiceForwardNode(std::string name)
        : rac::graph::PipelineNode<rac::solutions::Item, rac::solutions::Item>(std::move(name)) {}

   protected:
    void process(rac::solutions::Item item, OutputEdge& out) override {
        out.push(std::move(item), this->cancel_token());
    }
};

class DetectVoiceCountingSinkNode final : public rac::solutions::OperatorNode {
   public:
    DetectVoiceCountingSinkNode(std::string name, std::shared_ptr<std::atomic<int>> count)
        : rac::graph::PipelineNode<rac::solutions::Item, rac::solutions::Item>(std::move(name)),
          count_(std::move(count)) {}

   protected:
    void process(rac::solutions::Item /*item*/, OutputEdge& /*out*/) override {
        count_->fetch_add(1, std::memory_order_acq_rel);
    }

   private:
    std::shared_ptr<std::atomic<int>> count_;
};

rac::solutions::OperatorPortSchema detect_voice_audio_schema(std::vector<std::string> inputs,
                                                            std::vector<std::string> outputs) {
    rac::solutions::OperatorPortSchema schema;
    schema.input_ports = std::move(inputs);
    schema.output_ports = std::move(outputs);
    for (const auto& port : schema.input_ports) {
        schema.input_port_types.emplace(port, rac::solutions::kPayloadAudioPcmS16Le);
    }
    for (const auto& port : schema.output_ports) {
        schema.output_port_types.emplace(port, rac::solutions::kPayloadAudioPcmS16Le);
    }
    return schema;
}

// Issue #1394: detect_voice used to drop explicit zero, negative and NaN
// thresholds. Exercise the operator against the mock VAD backend, whose
// initial threshold is 0.015 and whose process compares average amplitude
// against the configured threshold.
int test_detect_voice_explicit_threshold(rac_model_registry_handle_t registry) {
    rac_model_lifecycle_reset();
    CHECK(install_mock_plugin(), "mock VAD plugin registers for detect_voice threshold test");
    CHECK(register_model(registry,
                         build_model("operator.detect_voice.vad",
                                     runanywhere::v1::MODEL_CATEGORY_VOICE_ACTIVITY_DETECTION)),
          "detect_voice VAD model registers");
    CHECK(load_model(registry, "operator.detect_voice.vad"), "detect_voice VAD model loads");

    auto& operators = rac::solutions::OperatorRegistry::instance();
    CHECK(rac::solutions::register_engine_backed_operators(operators) == 7,
          "engine-backed operators register for detect_voice");
    operators.register_factory(
        "test_detect_voice_source",
        [](const runanywhere::v1::OperatorSpec& spec) {
            return std::make_shared<DetectVoiceForwardNode>(spec.name());
        },
        detect_voice_audio_schema({"in"}, {"out"}));
    auto captured = std::make_shared<std::atomic<int>>(0);
    operators.register_factory(
        "test_detect_voice_sink",
        [captured](const runanywhere::v1::OperatorSpec& spec) {
            return std::make_shared<DetectVoiceCountingSinkNode>(spec.name(), captured);
        },
        detect_voice_audio_schema({"in"}, {}));

    // Four S16LE samples of amplitude 64 average 0.00195: above an explicit
    // zero threshold, below the mock backend's initial 0.015 threshold.
    std::string frame(8, '\0');
    frame[0] = 0x40;
    frame[2] = 0x40;
    frame[4] = 0x40;
    frame[6] = 0x40;

    // Each case starts from a fresh load so the mock backend's threshold is back
    // at 0.015 instead of whatever the previous case left behind.
    const auto reload_model = [&]() {
        rac_model_lifecycle_reset();
        CHECK(load_model(registry, "operator.detect_voice.vad"),
              "detect_voice VAD model reloads with its initial threshold");
    };
    const auto run_case = [&](const char* threshold, int expected_count,
                              const char* expected_error) {
        captured->store(0, std::memory_order_release);
        rac_error_clear_details();
        runanywhere::v1::PipelineSpec spec;
        spec.set_name("detect_voice_threshold");
        auto* source = spec.add_operators();
        source->set_name("audio");
        source->set_type("test_detect_voice_source");
        auto* vad = spec.add_operators();
        vad->set_name("vad");
        vad->set_type("detect_voice");
        if (threshold != nullptr) {
            (*vad->mutable_params())["threshold"] = threshold;
        }
        auto* sink = spec.add_operators();
        sink->set_name("sink");
        sink->set_type("test_detect_voice_sink");
        auto* in_edge = spec.add_edges();
        in_edge->set_from("audio.out");
        in_edge->set_to("vad.in");
        auto* out_edge = spec.add_edges();
        out_edge->set_from("vad.out");
        out_edge->set_to("sink.in");

        rac::solutions::SolutionRunner runner(spec);
        CHECK(runner.start() == RAC_SUCCESS, "detect_voice pipeline starts");
        if (expected_error != nullptr) {
            // Feed past the edge capacities on a worker: if the failure only
            // cancels this node instead of the graph root, feed() blocks once
            // the upstream source fills the VAD input.
            std::atomic<bool> timed_out{false};
            std::thread feeder([&]() {
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (std::chrono::steady_clock::now() < deadline) {
                    const rac_result_t feed_rc =
                        runner.feed(rac::solutions::Item::audio_pcm_s16le(frame));
                    if (feed_rc != RAC_SUCCESS)
                        return;
                }
                timed_out.store(true, std::memory_order_release);
                runner.cancel();
            });
            feeder.join();
            CHECK(!timed_out.load(std::memory_order_acquire),
                  "invalid detect_voice threshold cancels the graph so feed() unblocks");
        } else {
            CHECK(runner.feed(rac::solutions::Item::audio_pcm_s16le(frame)) == RAC_SUCCESS,
                  "detect_voice pipeline accepts an audio frame");
        }
        runner.close_input();
        runner.wait();
        CHECK(captured->load(std::memory_order_acquire) == expected_count,
              expected_error != nullptr ? "invalid detect_voice threshold fails the graph"
                                        : "detect_voice forwards the threshold as expected");
        if (expected_error != nullptr) {
            const char* details = rac_error_get_details();
            CHECK(details != nullptr &&
                      std::string(details).find(expected_error) != std::string::npos,
                  "detect_voice threshold error names the parameter");
        }
    };

    reload_model();
    run_case(nullptr, 0, nullptr);
    reload_model();
    run_case("0", 1, nullptr);
    reload_model();
    run_case("0.0", 1, nullptr);
    reload_model();
    run_case("-0.1", 0, "threshold");
    reload_model();
    run_case("nan", 0, "threshold");
    reload_model();
    run_case("abc", 0, "threshold");
    // An explicit threshold is request-scoped: the following call on the same
    // loaded model, with no threshold set, must see the original 0.015 again.
    reload_model();
    run_case("0", 1, nullptr);
    run_case(nullptr, 0, nullptr);

    operators.unregister_factory("test_detect_voice_source");
    operators.unregister_factory("test_detect_voice_sink");
    for (const char* type : {"anomaly_detect", "detect_voice", "embed", "generate_text",
                             "retrieve", "synthesize", "transcribe"}) {
        operators.unregister_factory(type);
    }
    rac::solutions::register_builtin_operators(operators);
    rac_model_lifecycle_reset();
    rac_plugin_unregister("onnx");
    return 0;
}
#endif  // RAC_TEST_HAVE_SOLUTIONS

struct ReentrantVadConfigState {
    std::vector<uint8_t> config_bytes;
    std::atomic<int> calls{0};
    rac_result_t rc{RAC_ERROR_UNKNOWN};
};

void reentrant_vad_config_cb(const uint8_t*, size_t, void* user_data) {
    auto* state = static_cast<ReentrantVadConfigState*>(user_data);
    if (!state || state->calls.fetch_add(1) != 0)
        return;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    state->rc = rac_vad_configure_lifecycle_proto(
        state->config_bytes.data(), state->config_bytes.size(), &out);
    rac_proto_buffer_free(&out);
}

struct UnloadOnVadEventState {
    const char* model_id;
    std::atomic<int> calls{0};
    rac_result_t rc{RAC_ERROR_UNKNOWN};
};

void unload_on_vad_event_cb(const uint8_t*, size_t, void* user_data) {
    auto* state = static_cast<UnloadOnVadEventState*>(user_data);
    if (!state || state->calls.fetch_add(1) != 0)
        return;
    state->rc = rac::lifecycle::unload_model(state->model_id);
}

int test_lifecycle_vad_threshold_failures(rac_model_registry_handle_t registry) {
    rac_model_lifecycle_reset();
    CHECK(install_mock_plugin(), "mock plugin registers for VAD threshold failure tests");
    CHECK(g_mock_vad_ops_ext != nullptr, "mock VAD ops available for failure tests");
    g_mock_vad_ops_ext->process_with_threshold = nullptr;
    CHECK(register_model(registry,
                         build_model("failure.vad",
                                     runanywhere::v1::MODEL_CATEGORY_VOICE_ACTIVITY_DETECTION)),
          "VAD failure model registers");
    CHECK(load_model(registry, "failure.vad"), "VAD failure model loads");
    g_mock_vad_fail_get_threshold = false;
    g_mock_vad_fail_process = false;
    g_mock_vad_fail_restore_threshold = false;
    g_mock_vad_set_threshold_calls = 0;

    float samples[] = {0.0f, 0.4f, -0.4f, 0.0f};
    auto serialize_process = [&](bool explicit_threshold, std::vector<uint8_t>* out) {
        runanywhere::v1::VADProcessRequest request;
        auto* audio = request.mutable_audio();
        audio->set_audio_data(reinterpret_cast<const char*>(samples), sizeof(samples));
        audio->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE);
        audio->set_sample_rate(16000);
        audio->set_channels(1);
        if (explicit_threshold)
            request.mutable_options()->set_activation_threshold(0.0f);
        return serialize(request, out);
    };

    // A getter failure must stop before applying the override.
    g_mock_vad_fail_get_threshold = true;
    {
        std::vector<uint8_t> bytes;
        CHECK(serialize_process(true, &bytes), "VAD getter failure request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_ERROR_INFERENCE_FAILED,
              "VAD threshold getter failure is propagated");
        CHECK(g_mock_vad_set_threshold_calls == 0,
              "VAD threshold getter failure does not apply an override");
        rac_proto_buffer_free(&out);
    }
    g_mock_vad_fail_get_threshold = false;

    // A restore failure marks the model unusable; later verbs must not fall
    // back to the energy detector while that model is still loaded.
    g_mock_vad_fail_restore_threshold = true;
    g_mock_vad_set_threshold_calls = 0;
    {
        std::vector<uint8_t> bytes;
        CHECK(serialize_process(true, &bytes), "VAD restore failure request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_ERROR_INFERENCE_FAILED,
              "VAD threshold restore failure is propagated");
        CHECK(g_mock_vad_set_threshold_calls == 2,
              "VAD threshold restore failure attempts set and restore");
        rac_proto_buffer_free(&out);
    }
    g_mock_vad_fail_restore_threshold = false;

    {
        std::vector<uint8_t> bytes;
        CHECK(serialize_process(false, &bytes), "unusable VAD process request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_ERROR_INVALID_STATE,
              "unusable VAD model does not fall back to the energy detector");
        rac_proto_buffer_free(&out);
    }
    {
        runanywhere::v1::VADConfiguration config;
        config.set_activation_threshold(0.02f);
        config.set_sample_rate(16000);
        config.set_frame_length_ms(20);
        std::vector<uint8_t> bytes;
        CHECK(serialize(config, &bytes), "unusable VAD configure request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_vad_configure_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_ERROR_INVALID_STATE,
              "unusable VAD model rejects configure instead of using the energy fallback");
        rac_proto_buffer_free(&out);
    }

    // Error-event subscribers run synchronously; a subscriber that configures
    // the threshold must not deadlock on the processing lock.
    rac_model_lifecycle_reset();
    CHECK(load_model(registry, "failure.vad"), "VAD failure model reloads for re-entry test");
    g_mock_vad_fail_process = true;
    g_mock_vad_set_threshold_calls = 0;
    ReentrantVadConfigState reentrant;
    runanywhere::v1::VADConfiguration config;
    config.set_activation_threshold(0.02f);
    config.set_sample_rate(16000);
    config.set_frame_length_ms(20);
    CHECK(serialize(config, &reentrant.config_bytes), "reentrant VAD config serializes");
    uint64_t subscription = rac_sdk_event_subscribe(reentrant_vad_config_cb, &reentrant);
    CHECK(subscription != 0, "VAD failure event subscriber registers");
    {
        std::vector<uint8_t> bytes;
        CHECK(serialize_process(true, &bytes), "VAD re-entry request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_ERROR_INFERENCE_FAILED, "VAD process failure is propagated");
        CHECK(reentrant.calls.load() == 1,
              "VAD failure event subscriber re-entered configure");
        CHECK(reentrant.rc == RAC_SUCCESS,
              "VAD configure re-entered from the error event succeeds");
        rac_proto_buffer_free(&out);
    }
    if (subscription != 0)
        rac_sdk_event_unsubscribe(subscription);
    g_mock_vad_fail_process = false;

    // Event subscribers run synchronously; unloading the same model from the
    // failure event must not wait on a model pin held by this thread.
    rac_model_lifecycle_reset();
    CHECK(load_model(registry, "failure.vad"), "VAD failure model reloads for unload test");
    g_mock_vad_fail_process = true;
    UnloadOnVadEventState unload_error{"failure.vad"};
    subscription = rac_sdk_event_subscribe(unload_on_vad_event_cb, &unload_error);
    CHECK(subscription != 0, "VAD failure-event unload subscriber registers");
    {
        std::vector<uint8_t> bytes;
        CHECK(serialize_process(false, &bytes), "VAD failure unload request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_ERROR_INFERENCE_FAILED,
              "VAD process failure is returned after subscriber unload");
        CHECK(unload_error.calls.load() >= 1,
              "VAD failure-event subscriber re-entered unload");
        CHECK(unload_error.rc == RAC_SUCCESS,
              "VAD model unload from failure event succeeds");
        rac_proto_buffer_free(&out);
    }
    if (subscription != 0)
        rac_sdk_event_unsubscribe(subscription);
    g_mock_vad_fail_process = false;

    // The success path publishes telemetry too; release the pin before that
    // publish so a telemetry subscriber can unload the same model.
    rac_model_lifecycle_reset();
    CHECK(load_model(registry, "failure.vad"), "VAD model reloads for success unload test");
    UnloadOnVadEventState unload_success{"failure.vad"};
    subscription = rac_sdk_event_subscribe(unload_on_vad_event_cb, &unload_success);
    CHECK(subscription != 0, "VAD success-event unload subscriber registers");
    {
        std::vector<uint8_t> bytes;
        CHECK(serialize_process(false, &bytes), "VAD success unload request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_SUCCESS,
              "VAD process succeeds while subscriber unloads model");
        CHECK(unload_success.calls.load() >= 1,
              "VAD telemetry subscriber re-entered unload");
        CHECK(unload_success.rc == RAC_SUCCESS,
              "VAD model unload from telemetry event succeeds");
        rac_proto_buffer_free(&out);
    }
    if (subscription != 0)
        rac_sdk_event_unsubscribe(subscription);

    rac_model_lifecycle_reset();
    rac_plugin_unregister("onnx");
    return 0;
}

int test_lifecycle_legacy_vad_override(rac_model_registry_handle_t registry) {
    rac_model_lifecycle_reset();
    CHECK(install_mock_plugin(), "mock plugin registers for legacy VAD override test");
    CHECK(g_mock_vad_ops_ext != nullptr, "mock VAD ops available for legacy override test");
    g_mock_vad_ops_ext->get_threshold = nullptr;
    g_mock_vad_ops_ext->process_with_threshold = nullptr;
    CHECK(register_model(registry,
                         build_model("legacy.vad",
                                     runanywhere::v1::MODEL_CATEGORY_VOICE_ACTIVITY_DETECTION)),
          "legacy VAD model registers");
    CHECK(load_model(registry, "legacy.vad"), "legacy VAD model loads");
    g_mock_vad_fail_get_threshold = false;
    g_mock_vad_fail_process = false;
    g_mock_vad_fail_restore_threshold = false;
    g_mock_vad_set_threshold_calls = 0;

    float samples[] = {0.0f, 0.4f, -0.4f, 0.0f};
    auto serialize_process = [&](bool explicit_threshold, std::vector<uint8_t>* out) {
        runanywhere::v1::VADProcessRequest request;
        auto* audio = request.mutable_audio();
        audio->set_audio_data(reinterpret_cast<const char*>(samples), sizeof(samples));
        audio->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE);
        audio->set_sample_rate(16000);
        audio->set_channels(1);
        if (explicit_threshold)
            request.mutable_options()->set_activation_threshold(0.0f);
        return serialize(request, out);
    };

    {
        std::vector<uint8_t> bytes;
        CHECK(serialize_process(true, &bytes), "legacy VAD override request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_ERROR_NOT_SUPPORTED,
              "legacy VAD rejects temporary override without a threshold getter");
        CHECK(g_mock_vad_set_threshold_calls == 0,
              "legacy VAD override does not change the shared threshold");
        rac_proto_buffer_free(&out);
    }
    {
        std::vector<uint8_t> bytes;
        CHECK(serialize_process(false, &bytes), "legacy VAD plain process request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_SUCCESS, "legacy VAD ordinary processing still works");
        rac_proto_buffer_free(&out);
    }
    {
        runanywhere::v1::VADConfiguration config;
        config.set_activation_threshold(0.02f);
        config.set_sample_rate(16000);
        config.set_frame_length_ms(20);
        std::vector<uint8_t> bytes;
        CHECK(serialize(config, &bytes), "legacy VAD configure request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_vad_configure_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_SUCCESS, "legacy VAD persistent configure still works");
        CHECK(g_mock_vad_set_threshold_calls == 1,
              "legacy VAD persistent configure updates the threshold");
        rac_proto_buffer_free(&out);
    }

    rac_model_lifecycle_reset();
    rac_plugin_unregister("onnx");
    return 0;
}

#endif  // RAC_HAVE_PROTOBUF

}  // namespace

int main() {
    try {
        std::fprintf(stdout, "test_nonllm_lifecycle_proto_abi\n");
#if !defined(RAC_HAVE_PROTOBUF)
        std::fprintf(stdout, "  skip: non-LLM lifecycle proto ABI tests (no protobuf)\n");
        return 0;
#else
        std::error_code filesystem_error;
        std::filesystem::create_directories(test_model_root(), filesystem_error);
        TestModelRootCleanup model_root_cleanup;
        CHECK(!filesystem_error, "isolated model fixture directory creates");

        rac_model_registry_handle_t registry = nullptr;
        CHECK(rac_model_registry_create(&registry) == RAC_SUCCESS && registry != nullptr,
              "model registry creates");

        test_lifecycle_proto_operations(registry);
        test_lifecycle_facade_vad_threshold();
        test_portable_source_blockers();
        test_options_adapter_result_codes();
        test_vlm_options_explicit_zero();
#if defined(RAC_TEST_HAVE_SOLUTIONS)
        test_detect_voice_explicit_threshold(registry);
#endif
        test_lifecycle_vad_threshold_failures(registry);
        test_lifecycle_legacy_vad_override(registry);

        rac_model_lifecycle_reset();
        rac_plugin_unregister("onnx");
        rac_model_registry_destroy(registry);
        std::fprintf(stdout, "  %d checks, %d failures\n", test_count, fail_count);
        return fail_count == 0 ? 0 : 1;
#endif
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FATAL: uncaught exception: %s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "FATAL: uncaught unknown exception\n");
        return 1;
    }
}

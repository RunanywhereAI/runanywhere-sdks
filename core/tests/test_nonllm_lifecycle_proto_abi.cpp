/**
 * @file test_nonllm_lifecycle_proto_abi.cpp
 * @brief Lifecycle-owned generated-proto ABI coverage for non-LLM one-shots.
 */

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "features/rac_nonllm_lifecycle_bridge.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_model_lifecycle.h"
#include "rac/features/diffusion/rac_diffusion_service.h"
#include "rac/features/embeddings/rac_embeddings_service.h"
#include "rac/features/stt/rac_stt_service.h"
#include "rac/features/tts/rac_tts_service.h"
#include "rac/features/tts/rac_tts_stream.h"
#include "rac/features/vad/rac_vad_service.h"
#include "rac/foundation/rac_proto_buffer.h"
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

// The raw bytes the STT engine was last handed.
std::string last_stt_audio;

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
    last_stt_audio.assign(static_cast<const char*>(audio_data), audio_size);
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
    last_stt_audio.assign(static_cast<const char*>(audio_data), audio_size);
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
    const auto* state = static_cast<const MockState*>(impl);
    double sum = 0.0;
    for (size_t i = 0; i < num_samples; ++i) {
        sum += std::fabs(samples[i]);
    }
    const double average = num_samples > 0 ? sum / static_cast<double>(num_samples) : 0.0;
    *out_is_speech = average > state->vad_threshold ? RAC_TRUE : RAC_FALSE;
    return RAC_SUCCESS;
}

// Counts set_threshold calls: on Sherpa each one rebuilds the detector.
int g_vad_set_threshold_calls = 0;

rac_result_t mock_vad_set_threshold(void* impl, float threshold) {
    if (!impl)
        return RAC_ERROR_NULL_POINTER;
    ++g_vad_set_threshold_calls;
    static_cast<MockState*>(impl)->vad_threshold = threshold;
    return RAC_SUCCESS;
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
                                     rac_vad_service_ops_t* vad_ops,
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
    v.stt_ops = stt_ops;
    v.tts_ops = tts_ops;
    v.vad_ops = vad_ops;
    v.embedding_ops = embeddings_ops;
    v.diffusion_ops = diffusion_ops;
    return v;
}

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

    rac_vad_service_ops_t vad_ops{};
    vad_ops.process = mock_vad_process;
    vad_ops.set_threshold = mock_vad_set_threshold;
    vad_ops.is_speech_active = mock_vad_is_speech_active;
    vad_ops.destroy = mock_destroy;
    vad_ops.initialize = mock_initialize_with_path;
    vad_ops.create = mock_create;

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
    static rac_vad_service_ops_t static_vad_ops;
    static rac_embeddings_service_ops_t static_embeddings_ops;
    static rac_diffusion_service_ops_t static_diffusion_ops;
    static rac_engine_vtable_t static_vtable;

    static_stt_ops = stt_ops;
    static_tts_ops = tts_ops;
    static_vad_ops = vad_ops;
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

    // Engines read 16-bit samples, so float audio is converted on the way in.
    // 1600 samples at 16 kHz are 100 ms in either encoding.
    {
        const std::vector<float> float_samples(1600, 0.5f);
        const std::vector<int16_t> expected(1600, 16384);
        const std::string expected_bytes(reinterpret_cast<const char*>(expected.data()),
                                         expected.size() * sizeof(int16_t));
        runanywhere::v1::STTTranscriptionRequest float_request = stt_request;
        auto* float_audio = float_request.mutable_audio();
        float_audio->set_audio_data(float_samples.data(), float_samples.size() * sizeof(float));
        float_audio->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE);
        CHECK(serialize(float_request, &bytes), "STT float request serializes");

        last_stt_audio.clear();
        rac_proto_buffer_init(&out);
        rc = rac_stt_transcribe_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_SUCCESS && parse_buffer(out, &stt_output), "STT accepts float audio");
        CHECK(last_stt_audio == expected_bytes, "STT engine gets float audio as 16-bit samples");
        CHECK(stt_output.duration_ms() == 100, "STT float audio keeps its duration");
        rac_proto_buffer_free(&out);

        last_stt_audio.clear();
        int64_t stream_duration_ms = 0;
        auto duration_cb = [](const uint8_t* data, size_t size, void* user_data) {
            runanywhere::v1::STTStreamEvent event;
            if (event.ParseFromArray(data, static_cast<int>(size)) && event.has_final_output()) {
                *static_cast<int64_t*>(user_data) = event.final_output().duration_ms();
            }
        };
        rc = rac_stt_transcribe_stream_lifecycle_proto(bytes.data(), bytes.size(), duration_cb,
                                                       &stream_duration_ms);
        CHECK(rc == RAC_SUCCESS && last_stt_audio == expected_bytes,
              "STT streaming engine gets float audio as 16-bit samples");
        CHECK(stream_duration_ms == 100, "STT streamed float audio keeps its duration");

        float_audio->mutable_audio_data()->pop_back();
        CHECK(serialize(float_request, &bytes), "truncated STT float request serializes");
        rac_proto_buffer_init(&out);
        CHECK(rac_stt_transcribe_lifecycle_proto(bytes.data(), bytes.size(), &out) ==
                  RAC_ERROR_INVALID_ARGUMENT,
              "STT refuses float audio that ends inside a sample");
        rac_proto_buffer_free(&out);
        CHECK(rac_stt_transcribe_stream_lifecycle_proto(bytes.data(), bytes.size(), duration_cb,
                                                        &stream_duration_ms) ==
                  RAC_ERROR_INVALID_ARGUMENT,
              "STT streaming refuses float audio that ends inside a sample");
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

    // A freshly loaded detector is at the backend's own threshold (the mock's
    // 0.015), not kDefaultModelVadThreshold. The samples average 0.2.
    {
        runanywhere::v1::VADResult fresh_result;
        const int calls_before = g_vad_set_threshold_calls;
        CHECK(serialize(vad_request, &bytes), "fresh VAD request serializes");
        rac_proto_buffer_init(&out);
        rc = rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_SUCCESS && parse_buffer(out, &fresh_result) && fresh_result.is_speech(),
              "VAD request without override on a fresh model runs at the backend's own "
              "threshold");
        rac_proto_buffer_free(&out);
        CHECK(g_vad_set_threshold_calls == calls_before,
              "VAD request without override on a fresh model does not set the threshold");

        // An explicit 0.5 must be applied, not skipped as "already the default".
        vad_request.mutable_options()->set_activation_threshold(0.5f);
        CHECK(serialize(vad_request, &bytes), "fresh VAD 0.5 override serializes");
        rac_proto_buffer_init(&out);
        rc = rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_SUCCESS && parse_buffer(out, &fresh_result) && !fresh_result.is_speech(),
              "first VAD override of 0.5 on a fresh model is applied");
        rac_proto_buffer_free(&out);
        CHECK(g_vad_set_threshold_calls == calls_before + 1,
              "first VAD override on a fresh model calls set_threshold");
    }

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

    // #896: a per-request activation_threshold is for that request only. The
    // samples average 0.2: speech at the 0.1 override, silence at the 0.3
    // configured value. Before the fix the override stuck, so the follow-up
    // request without one still reported speech.
    {
        runanywhere::v1::VADConfiguration vad_config;
        vad_config.set_activation_threshold(0.3f);
        std::vector<uint8_t> config_bytes;
        CHECK(serialize(vad_config, &config_bytes), "VAD lifecycle configuration serializes");
        rac_proto_buffer_init(&out);
        rc = rac_vad_configure_lifecycle_proto(config_bytes.data(), config_bytes.size(), &out);
        CHECK(rc == RAC_SUCCESS, "VAD lifecycle configure applies 0.3");
        rac_proto_buffer_free(&out);
        const int calls_after_configure = g_vad_set_threshold_calls;

        CHECK(serialize(vad_request, &bytes), "VAD override request serializes");
        for (int i = 0; i < 2; ++i) {
            rac_proto_buffer_init(&out);
            rc = rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
            CHECK(rc == RAC_SUCCESS && parse_buffer(out, &vad_result) && vad_result.is_speech(),
                  "VAD lifecycle override (0.1) applies to its own request");
            rac_proto_buffer_free(&out);
        }
        // set_threshold rebuilds a Sherpa detector, dropping its speech state:
        // consecutive requests at the same override must not re-apply it.
        CHECK(g_vad_set_threshold_calls == calls_after_configure + 1,
              "consecutive VAD requests at the same override set the threshold once");

        runanywhere::v1::VADProcessRequest plain_request = vad_request;
        plain_request.clear_options();
        CHECK(serialize(plain_request, &bytes), "VAD request without override serializes");
        for (int i = 0; i < 2; ++i) {
            rac_proto_buffer_init(&out);
            rc = rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
            CHECK(rc == RAC_SUCCESS && parse_buffer(out, &vad_result) && !vad_result.is_speech(),
                  "VAD lifecycle request without override runs at the configured 0.3, "
                  "not the previous request's override");
            rac_proto_buffer_free(&out);
        }
        CHECK(g_vad_set_threshold_calls == calls_after_configure + 2,
              "the configured VAD threshold is put back once, before the first "
              "request without an override");
    }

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

// A load makes the new model visible before the old model's calls have drained,
// so one of them can still run after the new model was configured. It must not
// disturb the new model's configured threshold.
int test_vad_threshold_survives_late_call_on_replaced_model(rac_model_registry_handle_t registry) {
    constexpr const char* kNextModel = "lifecycle.vad.next";
    rac_model_lifecycle_reset();
    CHECK(install_mock_plugin(), "mock lifecycle plugin registers for the VAD replacement");
    CHECK(register_model(
              registry,
              build_model(kNextModel, runanywhere::v1::MODEL_CATEGORY_VOICE_ACTIVITY_DETECTION)),
          "replacement VAD model registers");
    CHECK(load_model(registry, "lifecycle.vad"), "first VAD model loads");
    rac::lifecycle::LifecycleVadRef old_ref;
    CHECK(rac::lifecycle::acquire_lifecycle_vad(&old_ref) == RAC_SUCCESS,
          "first VAD model is acquired");

    // The load returns only once old_ref is released.
    bool next_loaded = false;
    std::thread loader([&] { next_loaded = load_model(registry, kNextModel); });
    bool next_visible = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!next_visible && std::chrono::steady_clock::now() < deadline) {
        rac::lifecycle::LifecycleVadRef ref;
        if (rac::lifecycle::acquire_lifecycle_vad(&ref) == RAC_SUCCESS) {
            next_visible = ref.model_id && std::string(ref.model_id) == kNextModel;
            rac::lifecycle::release_lifecycle_vad(&ref);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    runanywhere::v1::VADConfiguration config;
    config.set_activation_threshold(0.3f);
    std::vector<uint8_t> bytes;
    serialize(config, &bytes);
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t configure_rc =
        rac_vad_configure_lifecycle_proto(bytes.data(), bytes.size(), &out);
    rac_proto_buffer_free(&out);
    {
        std::lock_guard<std::mutex> lock(rac::lifecycle::lifecycle_vad_mutex());
        (void)rac::lifecycle::lifecycle_vad_settle_threshold(old_ref);
    }
    rac::lifecycle::release_lifecycle_vad(&old_ref);
    loader.join();
    CHECK(next_visible && next_loaded, "replacement VAD model loads while the old one is in use");
    CHECK(configure_rc == RAC_SUCCESS, "replacement VAD model is configured at 0.3");

    // The samples average 0.4: speech at the configured 0.3, silence at the 0.5
    // default a lost configuration would fall back to.
    const float samples[] = {0.4f, -0.4f, 0.4f, -0.4f};
    runanywhere::v1::VADProcessRequest request;
    request.mutable_audio()->set_audio_data(reinterpret_cast<const char*>(samples),
                                            sizeof(samples));
    request.mutable_audio()->set_encoding(runanywhere::v1::AUDIO_ENCODING_PCM_F32_LE);
    request.mutable_audio()->set_sample_rate(16000);
    request.mutable_audio()->set_channels(1);
    const auto hears_speech = [&](const char* label) {
        runanywhere::v1::VADResult result;
        serialize(request, &bytes);
        rac_proto_buffer_init(&out);
        const rac_result_t rc = rac_vad_process_lifecycle_proto(bytes.data(), bytes.size(), &out);
        CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result), label);
        rac_proto_buffer_free(&out);
        return result.is_speech();
    };
    request.mutable_options()->set_activation_threshold(0.6f);
    CHECK(!hears_speech("VAD override request succeeds"), "the 0.6 override applies");
    request.clear_options();
    CHECK(hears_speech("VAD request without override succeeds"),
          "a late call on the old model leaves the new model's configured 0.3 in place");

    rac_model_lifecycle_reset();
    rac_plugin_unregister("onnx");
    return 0;
}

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
        test_vad_threshold_survives_late_call_on_replaced_model(registry);
        test_portable_source_blockers();
        test_options_adapter_result_codes();
        test_vlm_options_explicit_zero();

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

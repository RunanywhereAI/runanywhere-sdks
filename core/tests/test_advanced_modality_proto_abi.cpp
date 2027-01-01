/**
 * @file test_advanced_modality_proto_abi.cpp
 * @brief Focused proto-byte ABI tests for advanced modality service boundaries.
 */

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "features/rag/rag_backend.h"
#include "rac/core/rac_core.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_model_lifecycle.h"
#include "rac/features/diffusion/rac_diffusion_service.h"
#include "rac/features/embeddings/rac_embeddings_proto_adapters.h"
#include "rac/features/embeddings/rac_embeddings_service.h"
#include "rac/features/llm/rac_llm_component.h"
#include "rac/features/llm/rac_llm_service.h"
#include "rac/features/lora/rac_lora_service.h"
#include "rac/features/rag/rac_rag.h"
#include "rac/features/vlm/rac_vlm_component.h"
#include "rac/features/vlm/rac_vlm_proto_adapters.h"
#include "rac/features/vlm/rac_vlm_service.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/model_management/rac_lora_registry.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"
#include "rac/plugin/rac_plugin_entry.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "diffusion_options.pb.h"
#include "embeddings_options.pb.h"
#include "lora_options.pb.h"
#include "model_types.pb.h"
#include "rag.pb.h"
#include "sdk_events.pb.h"
#include "vlm_options.pb.h"
#if defined(RAC_TEST_HAVE_SOLUTIONS)
#include "pipeline.pb.h"
#include "rac/solutions/operator_registry.hpp"
#include "rac/solutions/solution_runner.hpp"
#endif
#endif

namespace {

int test_count = 0;
int fail_count = 0;

#define CHECK(cond, label)                                                                       \
    do {                                                                                         \
        ++test_count;                                                                            \
        const bool rac_check_result = static_cast<bool>(cond);                                   \
        if (rac_check_result) {                                                                  \
            std::fprintf(stdout, "  ok:   %s\n", label);                                         \
        } else {                                                                                 \
            ++fail_count;                                                                        \
            std::fprintf(stderr, "  FAIL: %s (%s:%d) - %s\n", label, __FILE__, __LINE__, #cond); \
        }                                                                                        \
    } while (0)

#if defined(RAC_HAVE_PROTOBUF)

struct DummyVlm {
    int cancel_count{0};
    float last_temperature{-1.0f};
};

struct DummyEmbeddings {
    int embed_count{0};
    size_t output_dimension{3};
    size_t reported_dimension{0};
};

struct DummyDiffusion {
    int cancel_count{0};
};

struct DummyLlm {
    int load_lora_count{0};
    int remove_lora_count{0};
    int clear_lora_count{0};
    std::atomic<bool> cancel_requested{false};
};

std::string g_last_vlm_create_model;
std::string g_last_vlm_create_config;
size_t g_dummy_embedding_output_dimension = 3;
size_t g_dummy_embedding_reported_dimension = 0;
std::atomic<bool> g_dummy_llm_block_stream{false};
std::atomic<bool> g_dummy_llm_stream_started{false};
std::atomic<bool> g_dummy_llm_block_cancel{false};
std::atomic<bool> g_dummy_llm_cancel_started{false};
std::atomic<bool> g_dummy_llm_cancel_release{false};
std::atomic<int> g_dummy_llm_destroy_count{0};
std::atomic<bool> g_dummy_llm_callback_after_cancel{false};
std::atomic<int> g_dummy_llm_post_cancel_result{RAC_ERROR_CANCELLED};
std::atomic<int> g_dummy_llm_consumer_stop_result{RAC_ERROR_CANCELLED};
std::atomic<bool> g_dummy_llm_callback_after_consumer_stop{false};
std::atomic<bool> g_dummy_embeddings_block{false};
std::atomic<bool> g_dummy_embeddings_block_batch{false};
std::atomic<int> g_dummy_embeddings_fail_count{0};
std::atomic<bool> g_dummy_embeddings_throw_once{false};
// What RAG said the texts of its last embed and embed_batch calls are for.
std::atomic<int32_t> g_dummy_embed_input_type{-1};
std::atomic<int32_t> g_dummy_embed_batch_input_type{-1};
std::atomic<bool> g_dummy_embeddings_started{false};
std::atomic<bool> g_dummy_embeddings_release{false};
float g_dummy_llm_last_temperature = -1.0f;
int32_t g_dummy_llm_last_max_tokens = 0;
int32_t g_dummy_llm_last_top_k = -1;
float g_dummy_llm_last_top_p = -1.0f;
float g_dummy_llm_last_repetition_penalty = -1.0f;
float g_dummy_llm_last_frequency_penalty = -1.0f;
float g_dummy_llm_last_presence_penalty = -1.0f;
float g_dummy_llm_last_min_p = -1.0f;
int64_t g_dummy_llm_last_seed = -1;
std::vector<std::string> g_dummy_llm_last_stop_sequences;
rac_bool_t g_dummy_llm_last_disable_thinking = RAC_FALSE;
// The non-streaming op is what the RAG reranker's relevance scorer calls, as
// opposed to the streaming op above, which produces the answer.
int g_dummy_llm_generate_calls = 0;
size_t g_dummy_llm_generate_last_num_stop_sequences = 0;
float g_dummy_llm_generate_last_repetition_penalty = -1.0f;
float g_dummy_llm_generate_last_frequency_penalty = -1.0f;
float g_dummy_llm_generate_last_presence_penalty = -1.0f;
float g_dummy_llm_generate_last_min_p = -1.0f;
int64_t g_dummy_llm_generate_last_seed = -1;
std::atomic<bool> g_dummy_capture_rag_text{false};
std::string g_dummy_llm_generate_last_prompt;
std::string g_dummy_llm_stream_last_prompt;
std::vector<std::string> g_dummy_embeddings_last_texts;
std::string g_dummy_llm_stream_response;
std::vector<std::string> g_dummy_llm_stream_chunks;

bool serialize(const google::protobuf::MessageLite& message, std::vector<uint8_t>* out) {
    out->resize(message.ByteSizeLong());
    return out->empty() || message.SerializeToArray(out->data(), static_cast<int>(out->size()));
}

int test_vlm_raw_image_proto_adapter_validation() {
    const std::string rgb_bytes{'\x01', '\x02', '\x03', '\x04', '\x05', '\x06'};
    // The adapter reports failures through a proto error buffer as well as its
    // return code; init once and free it after the last assertion.
    rac_proto_buffer_t err;
    rac_proto_buffer_init(&err);
    runanywhere::v1::VLMImage rgb;
    rgb.set_width(2);
    rgb.set_height(1);
    rgb.set_raw_rgb(rgb_bytes);

    rac_vlm_image_t out{};
    CHECK(rac::foundation::rac_vlm_image_from_proto(rgb, &out, &err) == RAC_SUCCESS,
          "exact-size raw RGB converts");
    CHECK(out.format == RAC_VLM_IMAGE_FORMAT_RGB_PIXELS && out.width == 2 && out.height == 1 &&
              out.data_size == rgb_bytes.size(),
          "raw RGB conversion preserves dimensions and size");
    CHECK(out.pixel_data != nullptr &&
              std::memcmp(out.pixel_data, rgb_bytes.data(), rgb_bytes.size()) == 0,
          "raw RGB conversion copies every byte");
    rac_free(const_cast<uint8_t*>(out.pixel_data));

    runanywhere::v1::VLMImage short_rgb;
    short_rgb.set_width(2);
    short_rgb.set_height(1);
    short_rgb.set_raw_rgb(std::string(5, '\x01'));
    out = {};
    CHECK(rac::foundation::rac_vlm_image_from_proto(short_rgb, &out, &err) != RAC_SUCCESS,
          "short raw RGB payload is rejected");
    CHECK(out.pixel_data == nullptr && out.data_size == 0,
          "rejected raw RGB publishes no pixel buffer");

    runanywhere::v1::VLMImage long_rgb;
    long_rgb.set_width(2);
    long_rgb.set_height(1);
    long_rgb.set_raw_rgb(std::string(7, '\x01'));
    out = {};
    CHECK(rac::foundation::rac_vlm_image_from_proto(long_rgb, &out, &err) != RAC_SUCCESS,
          "long raw RGB payload is rejected");
    CHECK(out.pixel_data == nullptr && out.data_size == 0,
          "oversized raw RGB publishes no pixel buffer");

    runanywhere::v1::VLMImage zero_width_rgb;
    zero_width_rgb.set_width(0);
    zero_width_rgb.set_height(1);
    zero_width_rgb.set_raw_rgb(std::string(3, '\x01'));
    out = {};
    CHECK(rac::foundation::rac_vlm_image_from_proto(zero_width_rgb, &out, &err) != RAC_SUCCESS,
          "zero-width raw RGB is rejected");
    CHECK(out.pixel_data == nullptr && out.data_size == 0,
          "zero-width raw RGB publishes no pixel buffer");

    runanywhere::v1::VLMImage negative_height_rgba;
    negative_height_rgba.set_width(1);
    negative_height_rgba.set_height(-1);
    negative_height_rgba.set_raw_rgba(std::string(4, '\x01'));
    out = {};
    CHECK(rac::foundation::rac_vlm_image_from_proto(negative_height_rgba, &out, &err) != RAC_SUCCESS,
          "negative-height raw RGBA is rejected");
    CHECK(out.pixel_data == nullptr && out.data_size == 0,
          "negative-height raw RGBA publishes no pixel buffer");

    if constexpr (sizeof(size_t) == sizeof(uint32_t)) {
        const int32_t max_dimension = std::numeric_limits<int32_t>::max();

        runanywhere::v1::VLMImage pixel_count_overflow;
        pixel_count_overflow.set_width(max_dimension);
        pixel_count_overflow.set_height(max_dimension);
        pixel_count_overflow.set_raw_rgb("");
        out = {};
        CHECK(rac::foundation::rac_vlm_image_from_proto(pixel_count_overflow, &out, &err) != RAC_SUCCESS,
              "32-bit raw RGB pixel-count overflow is rejected");
        CHECK(out.pixel_data == nullptr && out.data_size == 0,
              "raw RGB overflow publishes no pixel buffer");

        runanywhere::v1::VLMImage byte_count_overflow;
        byte_count_overflow.set_width(max_dimension);
        byte_count_overflow.set_height(2);
        byte_count_overflow.set_raw_rgba("");
        out = {};
        CHECK(rac::foundation::rac_vlm_image_from_proto(byte_count_overflow, &out, &err) != RAC_SUCCESS,
              "32-bit raw RGBA byte-count overflow is rejected");
        CHECK(out.pixel_data == nullptr && out.data_size == 0,
              "raw RGBA overflow publishes no pixel buffer");
    } else {
        std::fprintf(stdout, "  skip: raw image size_t overflow checks require a 32-bit build\n");
    }

    const std::string rgba_bytes{'\x01', '\x02', '\x03', '\xAA',
                                 '\x04', '\x05', '\x06', '\xBB'};
    const uint8_t expected_rgb[] = {1, 2, 3, 4, 5, 6};
    runanywhere::v1::VLMImage rgba;
    rgba.set_width(2);
    rgba.set_height(1);
    rgba.set_raw_rgba(rgba_bytes);
    out = {};
    CHECK(rac::foundation::rac_vlm_image_from_proto(rgba, &out, &err) == RAC_SUCCESS,
          "exact-size raw RGBA converts");
    CHECK(out.format == RAC_VLM_IMAGE_FORMAT_RGB_PIXELS && out.width == 2 && out.height == 1 &&
              out.data_size == sizeof(expected_rgb),
          "raw RGBA conversion publishes tightly packed RGB metadata");
    CHECK(out.pixel_data != nullptr &&
              std::memcmp(out.pixel_data, expected_rgb, sizeof(expected_rgb)) == 0,
          "raw RGBA conversion drops alpha byte-for-byte");
    rac_free(const_cast<uint8_t*>(out.pixel_data));

    runanywhere::v1::VLMImage long_rgba;
    long_rgba.set_width(2);
    long_rgba.set_height(1);
    long_rgba.set_raw_rgba(std::string(9, '\x01'));
    out = {};
    CHECK(rac::foundation::rac_vlm_image_from_proto(long_rgba, &out, &err) != RAC_SUCCESS,
          "long raw RGBA payload is rejected");
    CHECK(out.pixel_data == nullptr && out.data_size == 0,
          "oversized raw RGBA publishes no pixel buffer");

    rac_proto_buffer_free(&err);

    return 0;
}

template <typename T>
bool parse_buffer(const rac_proto_buffer_t& buffer, T* out) {
    return buffer.status == RAC_SUCCESS &&
           out->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
}

bool poll_event(runanywhere::v1::SDKEvent* out) {
    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    const rac_result_t rc = rac_sdk_event_poll(&buffer);
    if (rc != RAC_SUCCESS)
        return false;
    const bool ok = out->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
    rac_proto_buffer_free(&buffer);
    return ok;
}

bool poll_capability(runanywhere::v1::CapabilityOperationEventKind kind) {
    for (int i = 0; i < 32; ++i) {
        runanywhere::v1::SDKEvent event;
        if (!poll_event(&event))
            return false;
        if (event.has_capability() && event.capability().kind() == kind)
            return true;
    }
    return false;
}

std::filesystem::path temp_root(const char* name) {
    auto root =
        std::filesystem::temp_directory_path() / ("rac-advanced-modality-" + std::string(name));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    return root;
}

void write_file(const std::filesystem::path& path, const std::string& contents) {
    std::ofstream out(path, std::ios::binary);
    out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
}

rac_result_t dummy_vlm_create(const char* model_id, const char* config_json, void** out_impl) {
    if (!out_impl)
        return RAC_ERROR_NULL_POINTER;
    auto* impl = new DummyVlm();
    g_last_vlm_create_model = model_id ? model_id : "";
    g_last_vlm_create_config = config_json ? config_json : "";
    *out_impl = impl;
    return RAC_SUCCESS;
}

rac_result_t dummy_vlm_initialize(void*, const char*, const char*) {
    return RAC_SUCCESS;
}

rac_result_t dummy_vlm_get_info(void*, rac_vlm_info_t* out_info) {
    if (!out_info)
        return RAC_ERROR_NULL_POINTER;
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->is_ready = RAC_TRUE;
    out_info->supports_streaming = RAC_TRUE;
    return RAC_SUCCESS;
}

rac_result_t dummy_vlm_process(void* impl, const rac_vlm_image_t* image, const char* prompt,
                               const rac_vlm_options_t* options, rac_vlm_result_t* out_result) {
    if (!impl || !image || !prompt || !options || !out_result)
        return RAC_ERROR_NULL_POINTER;
    static_cast<DummyVlm*>(impl)->last_temperature = options->temperature;
    std::string text = std::string("vlm:") + prompt;
    out_result->text = rac_strdup(text.c_str());
    out_result->prompt_tokens = 2;
    out_result->image_tokens = 256;
    out_result->completion_tokens = 3;
    out_result->total_tokens = 5;
    out_result->time_to_first_token_ms = 4;
    out_result->image_encode_time_ms = 6;
    out_result->total_time_ms = 7;
    out_result->tokens_per_second = 42.0f;
    return out_result->text ? RAC_SUCCESS : RAC_ERROR_OUT_OF_MEMORY;
}

rac_result_t dummy_vlm_stream(void*, const rac_vlm_image_t*, const char*, const rac_vlm_options_t*,
                              rac_vlm_stream_callback_fn callback, void* user_data) {
    if (!callback)
        return RAC_ERROR_NULL_POINTER;
    if (callback("hello", user_data) != RAC_TRUE)
        return RAC_ERROR_CANCELLED;
    if (callback(" vision", user_data) != RAC_TRUE)
        return RAC_ERROR_CANCELLED;
    return RAC_SUCCESS;
}

// Milliseconds spent before the first token, standing in for the image encode.
// Large relative to the decode burst below so the two windows cannot be
// confused by scheduler jitter on a loaded runner.
constexpr int64_t kPrefillMs = 400;
constexpr int64_t kDecodeGapMs = 10;
constexpr int kDecodeTokens = 4;

rac_result_t slow_prefill_vlm_stream(void*, const rac_vlm_image_t*, const char*,
                                     const rac_vlm_options_t*, rac_vlm_stream_callback_fn callback,
                                     void* user_data) {
    if (!callback)
        return RAC_ERROR_NULL_POINTER;
    std::this_thread::sleep_for(std::chrono::milliseconds(kPrefillMs));
    for (int i = 0; i < kDecodeTokens; ++i) {
        if (callback("tok ", user_data) != RAC_TRUE)
            return RAC_ERROR_CANCELLED;
        // Decode has to be measurable in whole milliseconds. A tight loop puts
        // the first token in the same millisecond as the last, and the guard
        // that requires ttft strictly inside the span then falls back to the
        // full span for a reason that has nothing to do with the arithmetic.
        std::this_thread::sleep_for(std::chrono::milliseconds(kDecodeGapMs));
    }
    return RAC_SUCCESS;
}

rac_result_t silent_vlm_stream(void*, const rac_vlm_image_t*, const char*, const rac_vlm_options_t*,
                               rac_vlm_stream_callback_fn callback, void* user_data) {
    (void)callback;
    (void)user_data;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return RAC_SUCCESS;
}

// Splits a valid character across callbacks, mixes in a byte that can never be
// part of one, and ends on a dangling lead byte.
rac_result_t split_utf8_vlm_stream(void*, const rac_vlm_image_t*, const char*,
                                   const rac_vlm_options_t*, rac_vlm_stream_callback_fn callback,
                                   void* user_data) {
    if (!callback)
        return RAC_ERROR_NULL_POINTER;
    for (const char* token : {"\xE4\xBD", "\xA0 a\xFF", "b\xF0\x9F"}) {
        if (callback(token, user_data) != RAC_TRUE)
            return RAC_ERROR_CANCELLED;
    }
    return RAC_SUCCESS;
}

// Ends on lead bytes that cannot start a valid character. They have to come
// out as U+FFFD instead of being held and dropped when the stream ends.
rac_result_t invalid_lead_vlm_stream(void*, const rac_vlm_image_t*, const char*,
                                     const rac_vlm_options_t*, rac_vlm_stream_callback_fn callback,
                                     void* user_data) {
    if (!callback)
        return RAC_ERROR_NULL_POINTER;
    for (const char* token : {"ok\xC0", "\xF5"}) {
        if (callback(token, user_data) != RAC_TRUE)
            return RAC_ERROR_CANCELLED;
    }
    return RAC_SUCCESS;
}

rac_result_t dummy_vlm_cancel(void* impl) {
    static_cast<DummyVlm*>(impl)->cancel_count += 1;
    return RAC_SUCCESS;
}

void dummy_vlm_destroy(void* impl) {
    delete static_cast<DummyVlm*>(impl);
}

rac_result_t fill_embeddings(const char* const* texts, size_t count, size_t dimension,
                             rac_embeddings_result_t* out_result) {
    if (!texts || !out_result)
        return RAC_ERROR_NULL_POINTER;
    out_result->embeddings =
        static_cast<rac_embedding_vector_t*>(rac_alloc(sizeof(rac_embedding_vector_t) * count));
    if (!out_result->embeddings)
        return RAC_ERROR_OUT_OF_MEMORY;
    std::memset(out_result->embeddings, 0, sizeof(rac_embedding_vector_t) * count);
    out_result->num_embeddings = count;
    out_result->dimension = dimension;
    out_result->processing_time_ms = 4;
    out_result->total_tokens = static_cast<int32_t>(count);
    for (size_t i = 0; i < count; ++i) {
        out_result->embeddings[i].dimension = dimension;
        out_result->embeddings[i].data = static_cast<float*>(rac_alloc(sizeof(float) * dimension));
        if (!out_result->embeddings[i].data)
            return RAC_ERROR_OUT_OF_MEMORY;
        std::memset(out_result->embeddings[i].data, 0, sizeof(float) * dimension);
        if (dimension > 0)
            out_result->embeddings[i].data[0] = 1.0f;
    }
    return RAC_SUCCESS;
}

rac_result_t dummy_embeddings_create(const char*, const char*, void** out_impl) {
    if (!out_impl)
        return RAC_ERROR_NULL_POINTER;
    auto* impl = new DummyEmbeddings();
    impl->output_dimension = g_dummy_embedding_output_dimension;
    impl->reported_dimension = g_dummy_embedding_reported_dimension;
    *out_impl = impl;
    return RAC_SUCCESS;
}

rac_result_t dummy_embeddings_initialize(void*, const char*) {
    return RAC_SUCCESS;
}

rac_result_t dummy_embeddings_embed(void* impl, const char* text,
                                    const rac_embeddings_options_t* options,
                                    rac_embeddings_result_t* out_result) {
    auto* embeddings = static_cast<DummyEmbeddings*>(impl);
    g_dummy_embed_input_type = options != nullptr ? options->input_type : -1;
    embeddings->embed_count += 1;
    if (g_dummy_embeddings_block.load(std::memory_order_acquire)) {
        g_dummy_embeddings_started.store(true, std::memory_order_release);
        while (!g_dummy_embeddings_release.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (g_dummy_embeddings_fail_count.load(std::memory_order_acquire) > 0) {
        g_dummy_embeddings_fail_count.fetch_sub(1, std::memory_order_acq_rel);
        return RAC_ERROR_PROCESSING_FAILED;
    }
    if (text && g_dummy_capture_rag_text.load(std::memory_order_acquire)) {
        g_dummy_embeddings_last_texts.emplace_back(text);
    }
    const char* texts[] = {text};
    return fill_embeddings(texts, 1, embeddings->output_dimension, out_result);
}

rac_result_t dummy_embeddings_embed_batch(void* impl, const char* const* texts, size_t count,
                                          const rac_embeddings_options_t* options,
                                          rac_embeddings_result_t* out_result) {
    auto* embeddings = static_cast<DummyEmbeddings*>(impl);
    g_dummy_embed_batch_input_type = options != nullptr ? options->input_type : -1;
    embeddings->embed_count += static_cast<int>(count);
    if (g_dummy_embeddings_block_batch.exchange(false, std::memory_order_acq_rel)) {
        g_dummy_embeddings_started.store(true, std::memory_order_release);
        while (!g_dummy_embeddings_release.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (g_dummy_embeddings_throw_once.exchange(false, std::memory_order_acq_rel)) {
        throw std::runtime_error("simulated embedding exception");
    }
    if (g_dummy_embeddings_fail_count.load(std::memory_order_acquire) > 0) {
        g_dummy_embeddings_fail_count.fetch_sub(1, std::memory_order_acq_rel);
        return RAC_ERROR_PROCESSING_FAILED;
    }
    if (g_dummy_capture_rag_text.load(std::memory_order_acquire)) {
        for (size_t i = 0; i < count; ++i) {
            if (texts && texts[i]) {
                g_dummy_embeddings_last_texts.emplace_back(texts[i]);
            }
        }
    }
    return fill_embeddings(texts, count, embeddings->output_dimension, out_result);
}

rac_result_t dummy_embeddings_get_info(void* impl, rac_embeddings_info_t* out_info) {
    if (!impl || !out_info)
        return RAC_ERROR_NULL_POINTER;
    auto* embeddings = static_cast<DummyEmbeddings*>(impl);
    *out_info = rac_embeddings_info_t{};
    out_info->is_ready = RAC_TRUE;
    out_info->dimension = embeddings->reported_dimension;
    return RAC_SUCCESS;
}

void dummy_embeddings_destroy(void* impl) {
    delete static_cast<DummyEmbeddings*>(impl);
}

rac_result_t dummy_diffusion_generate(void*, const rac_diffusion_options_t* options,
                                      rac_diffusion_result_t* out_result) {
    if (!options || !out_result)
        return RAC_ERROR_NULL_POINTER;
    out_result->image_size = 4;
    out_result->image_data = static_cast<uint8_t*>(rac_alloc(out_result->image_size));
    if (!out_result->image_data)
        return RAC_ERROR_OUT_OF_MEMORY;
    out_result->image_data[0] = 1;
    out_result->image_data[1] = 2;
    out_result->image_data[2] = 3;
    out_result->image_data[3] = 4;
    out_result->width = options->width;
    out_result->height = options->height;
    out_result->seed_used = options->seed;
    out_result->generation_time_ms = 9;
    out_result->safety_flagged = RAC_FALSE;
    return RAC_SUCCESS;
}

rac_result_t dummy_diffusion_progress(void* impl, const rac_diffusion_options_t* options,
                                      rac_diffusion_progress_callback_fn callback, void* user_data,
                                      rac_diffusion_result_t* out_result) {
    if (callback) {
        rac_diffusion_progress_t progress = {};
        progress.progress = 0.5f;
        progress.current_step = 1;
        progress.total_steps = 2;
        progress.stage = "Denoising";
        if (callback(&progress, user_data) != RAC_TRUE)
            return RAC_ERROR_CANCELLED;
    }
    return dummy_diffusion_generate(impl, options, out_result);
}

rac_result_t dummy_diffusion_cancel(void* impl) {
    static_cast<DummyDiffusion*>(impl)->cancel_count += 1;
    return RAC_SUCCESS;
}

rac_result_t dummy_llm_create(const char*, const char*, void** out_impl) {
    if (!out_impl)
        return RAC_ERROR_NULL_POINTER;
    *out_impl = new DummyLlm();
    return RAC_SUCCESS;
}

rac_result_t dummy_llm_initialize(void*, const char*) {
    return RAC_SUCCESS;
}

rac_result_t dummy_llm_generate(void*, const char* prompt, const rac_llm_options_t* options,
                                rac_llm_result_t* out_result) {
    ++g_dummy_llm_generate_calls;
    if (g_dummy_capture_rag_text.load(std::memory_order_acquire)) {
        g_dummy_llm_generate_last_prompt = prompt ? prompt : "";
    }
    if (options) {
        g_dummy_llm_generate_last_num_stop_sequences = options->num_stop_sequences;
        g_dummy_llm_generate_last_repetition_penalty = options->repetition_penalty;
        g_dummy_llm_generate_last_frequency_penalty = options->frequency_penalty;
        g_dummy_llm_generate_last_presence_penalty = options->presence_penalty;
        g_dummy_llm_generate_last_min_p = options->min_p;
        g_dummy_llm_generate_last_seed = options->seed;
    }
    out_result->text = rac_strdup("mock answer");
    out_result->completion_tokens = 2;
    out_result->total_tokens = 2;
    return out_result->text ? RAC_SUCCESS : RAC_ERROR_OUT_OF_MEMORY;
}

rac_result_t dummy_llm_stream(void* impl, const char* prompt, const rac_llm_options_t* options,
                              rac_llm_stream_callback_fn callback, void* user_data) {
    if (!callback)
        return RAC_ERROR_NULL_POINTER;
    if (g_dummy_capture_rag_text.load(std::memory_order_acquire)) {
        g_dummy_llm_stream_last_prompt = prompt ? prompt : "";
    }
    auto* llm = static_cast<DummyLlm*>(impl);
    llm->cancel_requested.store(false, std::memory_order_release);
    if (options) {
        g_dummy_llm_last_temperature = options->temperature;
        g_dummy_llm_last_max_tokens = options->max_tokens;
        g_dummy_llm_last_top_k = options->top_k;
        g_dummy_llm_last_top_p = options->top_p;
        g_dummy_llm_last_repetition_penalty = options->repetition_penalty;
        g_dummy_llm_last_frequency_penalty = options->frequency_penalty;
        g_dummy_llm_last_presence_penalty = options->presence_penalty;
        g_dummy_llm_last_min_p = options->min_p;
        g_dummy_llm_last_seed = options->seed;
        // Copy the strings: the pointers are only valid for the duration of the call.
        g_dummy_llm_last_stop_sequences.clear();
        for (size_t i = 0; i < options->num_stop_sequences; ++i) {
            g_dummy_llm_last_stop_sequences.emplace_back(options->stop_sequences[i]);
        }
        g_dummy_llm_last_disable_thinking = options->disable_thinking;
    }
    if (g_dummy_llm_block_stream.load(std::memory_order_acquire)) {
        g_dummy_llm_stream_started.store(true, std::memory_order_release);
        while (!llm->cancel_requested.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (g_dummy_llm_callback_after_cancel.load(std::memory_order_acquire)) {
            (void)callback("provider-late-token", RAC_FALSE, nullptr, /*tokens_in_delta*/ 1, user_data);
        }
        return static_cast<rac_result_t>(
            g_dummy_llm_post_cancel_result.load(std::memory_order_acquire));
    }
    if (!g_dummy_llm_stream_chunks.empty()) {
        for (const auto& chunk : g_dummy_llm_stream_chunks) {
            if (callback(chunk.c_str(), RAC_FALSE, nullptr, /*tokens_in_delta*/ 1, user_data) !=
                RAC_TRUE) {
                return static_cast<rac_result_t>(
                    g_dummy_llm_consumer_stop_result.load(std::memory_order_acquire));
            }
        }
        (void)callback("", RAC_TRUE, "stop", /*tokens_in_delta*/ 0, user_data);
        return RAC_SUCCESS;
    }
    if (!g_dummy_llm_stream_response.empty()) {
        if (callback(g_dummy_llm_stream_response.c_str(), RAC_FALSE, nullptr, /*tokens_in_delta*/ 1, user_data) ==
            RAC_TRUE) {
            return RAC_SUCCESS;
        }
        if (g_dummy_llm_callback_after_consumer_stop.load(std::memory_order_acquire)) {
            (void)callback("provider-late-token", RAC_FALSE, nullptr, /*tokens_in_delta*/ 1, user_data);
        }
        return static_cast<rac_result_t>(
            g_dummy_llm_consumer_stop_result.load(std::memory_order_acquire));
    }
    if (callback("mock ", RAC_FALSE, nullptr, /*tokens_in_delta*/ 1, user_data) != RAC_TRUE)
        return RAC_ERROR_CANCELLED;
    if (callback("answer", RAC_FALSE, nullptr, /*tokens_in_delta*/ 1, user_data) != RAC_TRUE)
        return RAC_ERROR_CANCELLED;
    return RAC_SUCCESS;
}

rac_result_t dummy_llm_cancel(void* impl) {
    static_cast<DummyLlm*>(impl)->cancel_requested.store(true, std::memory_order_release);
    if (g_dummy_llm_block_cancel.load(std::memory_order_acquire)) {
        g_dummy_llm_cancel_started.store(true, std::memory_order_release);
        while (!g_dummy_llm_cancel_release.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    return RAC_SUCCESS;
}

rac_result_t dummy_lora_load(void* impl, const char*, float) {
    static_cast<DummyLlm*>(impl)->load_lora_count += 1;
    return RAC_SUCCESS;
}

rac_result_t dummy_lora_remove(void* impl, const char*) {
    static_cast<DummyLlm*>(impl)->remove_lora_count += 1;
    return RAC_SUCCESS;
}

rac_result_t dummy_lora_clear(void* impl) {
    static_cast<DummyLlm*>(impl)->clear_lora_count += 1;
    return RAC_SUCCESS;
}

void dummy_llm_destroy(void* impl) {
    g_dummy_llm_destroy_count.fetch_add(1, std::memory_order_acq_rel);
    delete static_cast<DummyLlm*>(impl);
}

rac_vlm_service_ops_t make_vlm_ops() {
    rac_vlm_service_ops_t ops{};
    ops.initialize = dummy_vlm_initialize;
    ops.process = dummy_vlm_process;
    ops.process_stream = dummy_vlm_stream;
    ops.cancel = dummy_vlm_cancel;
    ops.destroy = dummy_vlm_destroy;
    ops.create = dummy_vlm_create;
    return ops;
}

rac_embeddings_service_ops_t make_embedding_ops() {
    rac_embeddings_service_ops_t ops{};
    ops.initialize = dummy_embeddings_initialize;
    ops.embed = dummy_embeddings_embed;
    ops.embed_batch = dummy_embeddings_embed_batch;
    ops.get_info = dummy_embeddings_get_info;
    ops.destroy = dummy_embeddings_destroy;
    ops.create = dummy_embeddings_create;
    return ops;
}

rac_llm_service_ops_t make_llm_ops(bool supports_lora) {
    rac_llm_service_ops_t ops{};
    ops.initialize = dummy_llm_initialize;
    ops.generate = dummy_llm_generate;
    ops.generate_stream = dummy_llm_stream;
    ops.cancel = dummy_llm_cancel;
    ops.destroy = dummy_llm_destroy;
    ops.create = dummy_llm_create;
    if (supports_lora) {
        ops.load_lora = dummy_lora_load;
        ops.remove_lora = dummy_lora_remove;
        ops.clear_lora = dummy_lora_clear;
    }
    return ops;
}

rac_engine_vtable_t make_vtable(const char* name, const rac_llm_service_ops_t* llm_ops,
                                const rac_embeddings_service_ops_t* embedding_ops,
                                const rac_vlm_service_ops_t* vlm_ops) {
    rac_engine_vtable_t v{};
    v.metadata.abi_version = RAC_PLUGIN_API_VERSION;
    v.metadata.name = name;
    v.metadata.display_name = name;
    v.metadata.engine_version = "0.0.0";
    v.metadata.priority = 10000;
    v.llm_ops = llm_ops;
    v.embedding_ops = embedding_ops;
    v.vlm_ops = vlm_ops;
    return v;
}

int test_missing_component_and_parse_error() {
    runanywhere::v1::EmbeddingsRequest request;
    request.add_texts("hello");
    std::vector<uint8_t> request_bytes;
    CHECK(serialize(request, &request_bytes), "embeddings request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_embeddings_embed_batch_proto(nullptr, request_bytes.data(), request_bytes.size(), &out);
    CHECK(rc == RAC_ERROR_COMPONENT_NOT_READY,
          "missing embeddings component returns component-not-ready");
    CHECK(out.status == RAC_ERROR_COMPONENT_NOT_READY,
          "missing embeddings component marks buffer error");
    rac_proto_buffer_free(&out);

    return 0;
}

struct StreamCapture {
    std::vector<std::vector<uint8_t>> events;
};

rac_bool_t vlm_stream_capture(const uint8_t* bytes, size_t size, void* user_data) {
    auto* capture = static_cast<StreamCapture*>(user_data);
    capture->events.emplace_back(bytes, bytes + size);
    return RAC_TRUE;
}

int test_vlm_process_stream_events() {
    rac_sdk_event_clear_queue();

    // VLMImage.format was deleted -- the format is now inferred from which
    // `oneof source` field is set (file_path here), not a separate enum.
    // VLMGenerationOptions was deleted entirely: sampling knobs move onto
    // LLMGenerationOptions, and prompt is now VLMGenerationRequest.prompt
    // directly rather than living on the options message.
    runanywhere::v1::VLMImage image;
    image.set_file_path("/tmp/test-image.png");
    runanywhere::v1::LLMGenerationOptions options;
    options.set_max_output_tokens(16);
    rac_proto_buffer_t out;
    rac_result_t rc = RAC_SUCCESS;

    // Typed stream ABI (rac_vlm_stream_proto) uses the lifecycle-owned VLM,
    // so register a llamacpp-named mock plugin + multimodal model and load
    // it through rac_model_lifecycle_load_proto — exercising the proto path
    // exactly the way the v2 SDK bridges call it.
    rac_sdk_event_clear_queue();
    auto stream_root = temp_root("vlm-stream");
    auto stream_model_path = stream_root / "model.gguf";
    write_file(stream_model_path, "GGUFmodel");

    rac_vlm_service_ops_t stream_ops = make_vlm_ops();
    rac_engine_vtable_t stream_vtable = make_vtable("llamacpp", nullptr, nullptr, &stream_ops);
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&stream_vtable) == RAC_SUCCESS, "VLM stream test plugin registers");

    rac_model_registry_handle_t stream_registry = nullptr;
    CHECK(rac_model_registry_create(&stream_registry) == RAC_SUCCESS && stream_registry != nullptr,
          "VLM stream test model registry creates");
    runanywhere::v1::ModelInfo stream_model;
    stream_model.set_id("mock-vlm-stream");
    stream_model.set_name("Mock VLM Stream");
    stream_model.set_category(runanywhere::v1::MODEL_CATEGORY_MULTIMODAL);
    stream_model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    stream_model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    stream_model.set_local_path(stream_model_path.string());
    stream_model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    stream_model.set_is_available(true);
    std::vector<uint8_t> stream_model_bytes;
    CHECK(serialize(stream_model, &stream_model_bytes), "VLM stream ModelInfo serializes");
    CHECK(rac_model_registry_register_proto(stream_registry, stream_model_bytes.data(),
                                            stream_model_bytes.size()) == RAC_SUCCESS,
          "VLM stream model registers");

    runanywhere::v1::ModelLoadRequest stream_load;
    stream_load.set_model_id("mock-vlm-stream");
    std::vector<uint8_t> stream_load_bytes;
    CHECK(serialize(stream_load, &stream_load_bytes), "VLM stream ModelLoadRequest serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_load_proto(stream_registry, stream_load_bytes.data(),
                                        stream_load_bytes.size(), &out);
    runanywhere::v1::ModelLoadResult stream_load_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &stream_load_result) &&
              stream_load_result.has_error() == false,
          "VLM stream lifecycle load succeeds");
    rac_proto_buffer_free(&out);

    runanywhere::v1::VLMGenerationRequest stream_request;
    stream_request.set_request_id("vlm-stream-test");
    // prompt now lives directly on VLMGenerationRequest, not on the options
    // message (VLMGenerationOptions, which carried it, was deleted).
    stream_request.set_prompt("describe");
    *stream_request.add_images() = image;
    *stream_request.mutable_options() = options;
    std::vector<uint8_t> stream_request_bytes;
    CHECK(serialize(stream_request, &stream_request_bytes), "VLMGenerationRequest serializes");

    rac_sdk_event_clear_queue();
    rac_proto_buffer_init(&out);
    rc = rac_vlm_generate_proto(stream_request_bytes.data(), stream_request_bytes.size(), &out);
    runanywhere::v1::VLMResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result), "VLM generate returns VLMResult");
    CHECK(result.text() == "vlm:describe", "VLM generate preserves prompt path");
    CHECK(result.image_tokens() == 256, "VLM generate preserves image token count");
    // time_to_first_token_ms was deleted from VLMResult; TokenUsage.ttft_ms
    // (usage=15) is the one canonical spelling now.
    CHECK(result.usage().ttft_ms() == 4, "VLM generate preserves time to first token");
    CHECK(result.image_encode_time_ms() == 6, "VLM generate preserves image encode time");
    CHECK(poll_capability(runanywhere::v1::CAPABILITY_OPERATION_EVENT_KIND_VLM_STARTED),
          "VLM generate emits started capability event");
    CHECK(poll_capability(runanywhere::v1::CAPABILITY_OPERATION_EVENT_KIND_VLM_COMPLETED),
          "VLM generate emits completed capability event");
    rac_proto_buffer_free(&out);

    StreamCapture capture;
    rc = rac_vlm_stream_proto(stream_request_bytes.data(), stream_request_bytes.size(),
                              vlm_stream_capture, &capture);
    CHECK(rc == RAC_SUCCESS, "VLM typed stream succeeds");
    // STARTED, "hello", " vision", terminal COMPLETED.
    CHECK(capture.events.size() == 4, "VLM typed stream delivers started/token/terminal events");
    runanywhere::v1::VLMStreamEvent started_event;
    CHECK(started_event.ParseFromArray(capture.events[0].data(),
                                       static_cast<int>(capture.events[0].size())) &&
              started_event.kind() == runanywhere::v1::VLM_STREAM_EVENT_KIND_STARTED,
          "VLM typed stream opens with STARTED");
    runanywhere::v1::VLMStreamEvent token_event;
    CHECK(token_event.ParseFromArray(capture.events[1].data(),
                                     static_cast<int>(capture.events[1].size())) &&
              token_event.kind() == runanywhere::v1::VLM_STREAM_EVENT_KIND_TOKEN &&
              token_event.token() == "hello",
          "VLM typed stream delivers token deltas");
    // is_final/tokens_per_second were both deleted from VLMStreamEvent: kind
    // (COMPLETED/ERROR) is the sole terminal discriminator now, and rate
    // comes from result.usage().decode_tokens_per_second() on the terminal
    // event instead of a second copy on the event itself.
    runanywhere::v1::VLMStreamEvent terminal_event;
    CHECK(terminal_event.ParseFromArray(capture.events.back().data(),
                                        static_cast<int>(capture.events.back().size())) &&
              terminal_event.kind() == runanywhere::v1::VLM_STREAM_EVENT_KIND_COMPLETED &&
              terminal_event.result().text() == "hello vision",
          "VLM typed stream terminal COMPLETED carries the aggregate result");

    rac_proto_buffer_init(&out);
    rc = rac_vlm_cancel_lifecycle_proto(&out);
    runanywhere::v1::SDKEvent cancel_event;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &cancel_event),
          "VLM lifecycle cancel returns SDKEvent");
    CHECK(cancel_event.has_cancellation() && cancel_event.cancellation().kind() ==
                                                 runanywhere::v1::CANCELLATION_EVENT_KIND_COMPLETED,
          "VLM lifecycle cancel returns completed cancellation event");
    rac_proto_buffer_free(&out);

    // Unload + teardown so later tests don't observe a lifecycle VLM.
    runanywhere::v1::ModelUnloadRequest stream_unload;
    stream_unload.set_model_id("mock-vlm-stream");
    stream_unload.set_category(runanywhere::v1::MODEL_CATEGORY_MULTIMODAL);
    std::vector<uint8_t> stream_unload_bytes;
    CHECK(serialize(stream_unload, &stream_unload_bytes), "VLM stream unload serializes");
    rac_proto_buffer_init(&out);
    (void)rac_model_lifecycle_unload_proto(stream_unload_bytes.data(), stream_unload_bytes.size(),
                                           &out);
    rac_proto_buffer_free(&out);
    (void)rac_plugin_unregister("llamacpp");
    rac_model_registry_destroy(stream_registry);

    return 0;
}

// Stand up a lifecycle-loaded mock VLM under the given stream op and hand back
// the registry so the caller can tear it down. Everything here mirrors the
// setup in test_vlm_process_stream_events; only the stream op varies.
rac_model_registry_handle_t load_mock_vlm(const char* model_id, rac_vlm_service_ops_t* ops,
                                          rac_engine_vtable_t* vtable) {
    auto root = temp_root(model_id);
    auto model_path = root / "model.gguf";
    write_file(model_path, "GGUFmodel");

    *vtable = make_vtable("llamacpp", nullptr, nullptr, ops);
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(vtable) == RAC_SUCCESS, "decode-rate test plugin registers");

    rac_model_registry_handle_t registry = nullptr;
    CHECK(rac_model_registry_create(&registry) == RAC_SUCCESS && registry != nullptr,
          "decode-rate test registry creates");

    runanywhere::v1::ModelInfo model;
    model.set_id(model_id);
    model.set_name(model_id);
    model.set_category(runanywhere::v1::MODEL_CATEGORY_MULTIMODAL);
    model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    model.set_local_path(model_path.string());
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    model.set_is_available(true);
    std::vector<uint8_t> model_bytes;
    CHECK(serialize(model, &model_bytes), "decode-rate ModelInfo serializes");
    CHECK(rac_model_registry_register_proto(registry, model_bytes.data(), model_bytes.size()) ==
              RAC_SUCCESS,
          "decode-rate model registers");

    runanywhere::v1::ModelLoadRequest load;
    load.set_model_id(model_id);
    std::vector<uint8_t> load_bytes;
    CHECK(serialize(load, &load_bytes), "decode-rate ModelLoadRequest serializes");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    runanywhere::v1::ModelLoadResult load_result;
    CHECK(rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out) ==
                  RAC_SUCCESS &&
              parse_buffer(out, &load_result) && !load_result.has_error(),
          "decode-rate lifecycle load succeeds");
    rac_proto_buffer_free(&out);
    return registry;
}

void unload_mock_vlm(const char* model_id, rac_model_registry_handle_t registry) {
    runanywhere::v1::ModelUnloadRequest unload;
    unload.set_model_id(model_id);
    unload.set_category(runanywhere::v1::MODEL_CATEGORY_MULTIMODAL);
    std::vector<uint8_t> unload_bytes;
    CHECK(serialize(unload, &unload_bytes), "decode-rate unload serializes");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    (void)rac_model_lifecycle_unload_proto(unload_bytes.data(), unload_bytes.size(), &out);
    rac_proto_buffer_free(&out);
    (void)rac_plugin_unregister("llamacpp");
    rac_model_registry_destroy(registry);
}

std::vector<uint8_t> vlm_stream_request_bytes(const char* request_id) {
    runanywhere::v1::VLMImage image;
    image.set_file_path("/tmp/test-image.png");
    runanywhere::v1::LLMGenerationOptions options;
    options.set_max_output_tokens(16);

    runanywhere::v1::VLMGenerationRequest request;
    request.set_request_id(request_id);
    request.set_prompt("describe");
    *request.add_images() = image;
    *request.mutable_options() = options;
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "decode-rate VLMGenerationRequest serializes");
    return bytes;
}

// The streaming path used to rate throughput over the whole request span, so
// the image encode sat in the denominator of a field named
// decode_tokens_per_second. It also never recorded a first-token time, so
// usage.ttft_ms was 0 for every streamed VLM generation.
int test_vlm_stream_decode_rate_excludes_prefill() {
    rac_sdk_event_clear_queue();

    rac_vlm_service_ops_t ops = make_vlm_ops();
    ops.process_stream = slow_prefill_vlm_stream;
    rac_engine_vtable_t vtable{};
    auto registry = load_mock_vlm("mock-vlm-decode-rate", &ops, &vtable);

    const auto request_bytes = vlm_stream_request_bytes("vlm-decode-rate");
    StreamCapture capture;
    CHECK(rac_vlm_stream_proto(request_bytes.data(), request_bytes.size(), vlm_stream_capture,
                               &capture) == RAC_SUCCESS,
          "decode-rate stream succeeds");

    runanywhere::v1::VLMStreamEvent terminal;
    CHECK(!capture.events.empty() &&
              terminal.ParseFromArray(capture.events.back().data(),
                                      static_cast<int>(capture.events.back().size())) &&
              terminal.kind() == runanywhere::v1::VLM_STREAM_EVENT_KIND_COMPLETED,
          "decode-rate stream ends with COMPLETED");

    const auto& usage = terminal.result().usage();
    const int64_t total_ms = terminal.result().total_time_ms();
    CHECK(usage.total_tokens() == kDecodeTokens, "decode-rate stream counts every token");
    CHECK(usage.ttft_ms() >= kPrefillMs, "decode-rate stream publishes a real ttft_ms");
    CHECK(usage.ttft_ms() < total_ms, "ttft_ms stays inside the request span");

    // Both numbers come off the same result, so the expected rate is exact
    // rather than a tolerance on wall-clock: the assertion pins the formula,
    // not the machine it ran on.
    const double decode_window_s = static_cast<double>(total_ms - usage.ttft_ms()) / 1000.0;
    const double expected_rate = static_cast<double>(kDecodeTokens) / decode_window_s;
    CHECK(std::fabs(usage.decode_tokens_per_second() - expected_rate) < expected_rate * 1e-6,
          "decode_tokens_per_second is rated over the decode window");

    // And it is genuinely a different number from what the old arithmetic gave,
    // so the assertion above cannot pass on a tree that still divides by the
    // whole span. Strictly greater, not a multiple of it: the two rates differ
    // by exactly the ttft pinned above, which makes this hold for any prefill a
    // runner actually produces. A multiple would encode how loaded the machine
    // was. On the old code ttft is 0, the window collapses to the span, and the
    // two rates are equal, so this still fails there.
    const double whole_span_rate =
        static_cast<double>(kDecodeTokens) / (static_cast<double>(total_ms) / 1000.0);
    CHECK(usage.decode_tokens_per_second() > whole_span_rate,
          "the decode-window rate is above the whole-span rate");

    unload_mock_vlm("mock-vlm-decode-rate", registry);
    return 0;
}

// A stream that produces no token has no decode window to rate over. The
// fallback must leave it reporting exactly what it did before rather than
// dividing by a window it never measured.
int test_vlm_stream_without_tokens_falls_back() {
    rac_sdk_event_clear_queue();

    rac_vlm_service_ops_t ops = make_vlm_ops();
    ops.process_stream = silent_vlm_stream;
    rac_engine_vtable_t vtable{};
    auto registry = load_mock_vlm("mock-vlm-silent", &ops, &vtable);

    const auto request_bytes = vlm_stream_request_bytes("vlm-silent");
    StreamCapture capture;
    CHECK(rac_vlm_stream_proto(request_bytes.data(), request_bytes.size(), vlm_stream_capture,
                               &capture) == RAC_SUCCESS,
          "tokenless stream succeeds");

    runanywhere::v1::VLMStreamEvent terminal;
    CHECK(!capture.events.empty() &&
              terminal.ParseFromArray(capture.events.back().data(),
                                      static_cast<int>(capture.events.back().size())) &&
              terminal.kind() == runanywhere::v1::VLM_STREAM_EVENT_KIND_COMPLETED,
          "tokenless stream ends with COMPLETED");

    const auto& usage = terminal.result().usage();
    CHECK(usage.total_tokens() == 0, "tokenless stream reports no tokens");
    CHECK(usage.ttft_ms() == 0, "tokenless stream leaves ttft_ms unset");
    CHECK(usage.decode_tokens_per_second() == 0.0, "tokenless stream reports no decode rate");

    unload_mock_vlm("mock-vlm-silent", registry);
    return 0;
}

// Single-shot VLM results cross the same proto string boundary as streamed
// tokens: an invalid byte has to become U+FFFD and an unfinished last
// character has to be dropped instead of failing the caller's decode.
rac_result_t invalid_utf8_vlm_process(void* impl, const rac_vlm_image_t* image, const char* prompt,
                                      const rac_vlm_options_t* options,
                                      rac_vlm_result_t* out_result) {
    if (!impl || !image || !prompt || !options || !out_result)
        return RAC_ERROR_NULL_POINTER;
    static_cast<DummyVlm*>(impl)->last_temperature = options->temperature;
    const std::string text = "a\xFF" "b\xF0\x9F";
    out_result->text = rac_strdup(text.c_str());
    out_result->prompt_tokens = 2;
    out_result->image_tokens = 256;
    out_result->completion_tokens = 3;
    out_result->total_tokens = 5;
    return out_result->text ? RAC_SUCCESS : RAC_ERROR_OUT_OF_MEMORY;
}

int test_vlm_generate_repairs_invalid_utf8() {
    rac_sdk_event_clear_queue();

    rac_vlm_service_ops_t ops = make_vlm_ops();
    ops.process = invalid_utf8_vlm_process;
    rac_engine_vtable_t vtable{};
    auto registry = load_mock_vlm("mock-vlm-single-utf8", &ops, &vtable);

    const auto request_bytes = vlm_stream_request_bytes("vlm-single-utf8");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc =
        rac_vlm_generate_proto(request_bytes.data(), request_bytes.size(), &out);
    runanywhere::v1::VLMResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "single-shot VLM result with invalid UTF-8 parses");
    CHECK(result.text() == "a\xEF\xBF\xBD" "b",
          "single-shot VLM result replaces invalid byte and drops unfinished tail");
    rac_proto_buffer_free(&out);

    unload_mock_vlm("mock-vlm-single-utf8", registry);
    return 0;
}

// VLM token events land in proto string fields, so an invalid byte has to be
// replaced and a split character rejoined before delivery. The final result
// carries the same repaired text; the dangling tail at the end is dropped.
int test_vlm_stream_chunks_are_valid_utf8() {
    rac_sdk_event_clear_queue();

    rac_vlm_service_ops_t ops = make_vlm_ops();
    ops.process_stream = split_utf8_vlm_stream;
    rac_engine_vtable_t vtable{};
    auto registry = load_mock_vlm("mock-vlm-utf8", &ops, &vtable);

    const auto request_bytes = vlm_stream_request_bytes("vlm-utf8");
    StreamCapture capture;
    CHECK(rac_vlm_stream_proto(request_bytes.data(), request_bytes.size(), vlm_stream_capture,
                               &capture) == RAC_SUCCESS,
          "UTF-8 stream succeeds");

    std::vector<std::string> tokens;
    int completed = 0;
    for (const auto& event_bytes : capture.events) {
        runanywhere::v1::VLMStreamEvent event;
        CHECK(event.ParseFromArray(event_bytes.data(), static_cast<int>(event_bytes.size())),
              "UTF-8 stream event parses");
        if (!event.token().empty()) {
            tokens.push_back(event.token());
        }
        if (event.kind() == runanywhere::v1::VLM_STREAM_EVENT_KIND_COMPLETED) {
            ++completed;
            CHECK(event.result().text() == "\xE4\xBD\xA0 a\xEF\xBF\xBD" "b",
                  "UTF-8 stream result holds the repaired text");
            CHECK(event.result().usage().output_tokens() == 3,
                  "UTF-8 stream counts the held chunk");
        }
    }
    CHECK(completed == 1, "UTF-8 stream sends exactly one completed event");
    CHECK((tokens == std::vector<std::string>{"\xE4\xBD\xA0 a\xEF\xBF\xBD", "b"}),
          "split character is rejoined, invalid byte replaced, dangling tail dropped");

    unload_mock_vlm("mock-vlm-utf8", registry);

    rac_vlm_service_ops_t lead_ops = make_vlm_ops();
    lead_ops.process_stream = invalid_lead_vlm_stream;
    rac_engine_vtable_t lead_vtable{};
    auto lead_registry = load_mock_vlm("mock-vlm-utf8-lead", &lead_ops, &lead_vtable);
    const auto lead_request = vlm_stream_request_bytes("vlm-utf8-lead");
    StreamCapture lead_capture;
    CHECK(rac_vlm_stream_proto(lead_request.data(), lead_request.size(), vlm_stream_capture,
                               &lead_capture) == RAC_SUCCESS,
          "invalid lead stream succeeds");

    std::vector<std::string> lead_tokens;
    int lead_completed = 0;
    for (const auto& event_bytes : lead_capture.events) {
        runanywhere::v1::VLMStreamEvent event;
        CHECK(event.ParseFromArray(event_bytes.data(), static_cast<int>(event_bytes.size())),
              "invalid lead stream event parses");
        if (!event.token().empty()) {
            lead_tokens.push_back(event.token());
        }
        if (event.kind() == runanywhere::v1::VLM_STREAM_EVENT_KIND_COMPLETED) {
            ++lead_completed;
            CHECK(event.result().text() == "ok\xEF\xBF\xBD\xEF\xBF\xBD",
                  "invalid lead bytes become U+FFFD in the result");
            CHECK(event.result().usage().output_tokens() == 2,
                  "invalid lead stream counts both chunks");
        }
    }
    CHECK(lead_completed == 1, "invalid lead stream sends exactly one completed event");
    CHECK((lead_tokens == std::vector<std::string>{"ok\xEF\xBF\xBD", "\xEF\xBF\xBD"}),
          "trailing invalid lead bytes are replaced, not dropped");

    unload_mock_vlm("mock-vlm-utf8-lead", lead_registry);
    return 0;
}

struct LegacyStreamCapture {
    std::vector<std::string> token_chunks;
    std::string result_text;
    bool completed{false};
};

rac_bool_t legacy_vlm_token_capture(const char* token, void* user_data) {
    static_cast<LegacyStreamCapture*>(user_data)->token_chunks.emplace_back(token);
    return RAC_TRUE;
}

void legacy_vlm_complete_capture(const rac_vlm_result_t* result, void* user_data) {
    auto* capture = static_cast<LegacyStreamCapture*>(user_data);
    capture->result_text = result && result->text ? result->text : "";
    capture->completed = true;
}

void legacy_vlm_error_capture(rac_result_t, const char*, void*) {}

// The handle-based component stream has its own token and complete callbacks;
// it has to repair invalid bytes the same way before the caller or the result
// sees them.
int test_vlm_component_stream_chunks_are_valid_utf8() {
    auto root = temp_root("vlm-utf8-component");
    auto model_path = root / "model.gguf";
    write_file(model_path, "GGUFmodel");

    rac_vlm_service_ops_t ops = make_vlm_ops();
    ops.process_stream = split_utf8_vlm_stream;
    ops.get_info = dummy_vlm_get_info;
    rac_engine_vtable_t vtable = make_vtable("llamacpp", nullptr, nullptr, &ops);
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&vtable) == RAC_SUCCESS, "component stream plugin registers");

    rac_model_info_t model{};
    model.id = const_cast<char*>("advanced.vlm.utf8");
    model.name = const_cast<char*>("Advanced VLM UTF-8");
    model.category = RAC_MODEL_CATEGORY_MULTIMODAL;
    model.format = RAC_MODEL_FORMAT_GGUF;
    model.framework = RAC_FRAMEWORK_LLAMACPP;
    std::string root_string = root.string();
    model.local_path = const_cast<char*>(root_string.c_str());
    CHECK(rac_register_model(&model) == RAC_SUCCESS, "component stream model registers globally");

    rac_handle_t component = nullptr;
    CHECK(rac_vlm_component_create(&component) == RAC_SUCCESS && component != nullptr,
          "component creates");
    const std::string model_path_string = model_path.string();
    CHECK(rac_vlm_component_load_model(component, model_path_string.c_str(), nullptr,
                                       "advanced.vlm.utf8", "Advanced VLM UTF-8") == RAC_SUCCESS,
          "component model loads");

    rac_vlm_image_t image{};
    image.format = RAC_VLM_IMAGE_FORMAT_FILE_PATH;
    image.file_path = "/tmp/test-image.png";
    LegacyStreamCapture capture;
    CHECK(rac_vlm_component_process_stream(component, &image, "describe", nullptr,
                                           legacy_vlm_token_capture, legacy_vlm_complete_capture,
                                           legacy_vlm_error_capture, &capture) == RAC_SUCCESS,
          "component stream succeeds");
    CHECK(capture.completed, "component stream completes");
    CHECK((capture.token_chunks == std::vector<std::string>{"\xE4\xBD\xA0 a\xEF\xBF\xBD", "b"}),
          "component stream rejoins the split character and replaces the invalid byte");
    CHECK(capture.result_text == "\xE4\xBD\xA0 a\xEF\xBF\xBD" "b",
          "component stream result holds the repaired text");

    // Same component, backend ending on invalid lead bytes: they have to be
    // replaced rather than dropped at the end of the stream.
    CHECK(rac_vlm_component_unload(component) == RAC_SUCCESS, "component unloads");
    ops.process_stream = invalid_lead_vlm_stream;
    rac_engine_vtable_t lead_vtable = make_vtable("llamacpp", nullptr, nullptr, &ops);
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&lead_vtable) == RAC_SUCCESS, "invalid lead plugin registers");
    CHECK(rac_vlm_component_load_model(component, model_path_string.c_str(), nullptr,
                                       "advanced.vlm.utf8", "Advanced VLM UTF-8") == RAC_SUCCESS,
          "component model reloads with invalid lead stream");
    LegacyStreamCapture lead_capture;
    CHECK(rac_vlm_component_process_stream(component, &image, "describe", nullptr,
                                           legacy_vlm_token_capture, legacy_vlm_complete_capture,
                                           legacy_vlm_error_capture, &lead_capture) == RAC_SUCCESS,
          "component invalid lead stream succeeds");
    CHECK(lead_capture.completed, "component invalid lead stream completes");
    CHECK((lead_capture.token_chunks ==
           std::vector<std::string>{"ok\xEF\xBF\xBD", "\xEF\xBF\xBD"}),
          "component stream replaces trailing invalid lead bytes");
    CHECK(lead_capture.result_text == "ok\xEF\xBF\xBD\xEF\xBF\xBD",
          "component stream result keeps both replaced lead bytes");

    rac_vlm_component_destroy(component);
    (void)rac_plugin_unregister("llamacpp");
    return 0;
}

// Options the last capture_vlm_process call received.
rac_vlm_options_t g_last_vlm_process_options{};
bool g_vlm_process_got_options = false;

rac_result_t capture_vlm_process(void* impl, const rac_vlm_image_t* image, const char* prompt,
                                 const rac_vlm_options_t* options, rac_vlm_result_t* out_result) {
    g_vlm_process_got_options = options != nullptr;
    if (options != nullptr) {
        g_last_vlm_process_options = *options;
    }
    return dummy_vlm_process(impl, image, prompt, options, out_result);
}

int test_vlm_component_null_options_use_defaults() {
    auto root = temp_root("vlm-null-options");
    auto model_path = root / "model.gguf";
    write_file(model_path, "GGUFmodel");

    rac_vlm_service_ops_t ops = make_vlm_ops();
    ops.process = capture_vlm_process;
    rac_engine_vtable_t vtable = make_vtable("llamacpp", nullptr, nullptr, &ops);
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&vtable) == RAC_SUCCESS, "null-options plugin registers");

    rac_model_info_t model{};
    model.id = const_cast<char*>("advanced.vlm.null-options");
    model.name = const_cast<char*>("Advanced VLM NULL options");
    model.category = RAC_MODEL_CATEGORY_MULTIMODAL;
    model.format = RAC_MODEL_FORMAT_GGUF;
    model.framework = RAC_FRAMEWORK_LLAMACPP;
    std::string root_string = root.string();
    model.local_path = const_cast<char*>(root_string.c_str());
    CHECK(rac_register_model(&model) == RAC_SUCCESS, "null-options model registers globally");

    rac_handle_t component = nullptr;
    CHECK(rac_vlm_component_create(&component) == RAC_SUCCESS && component != nullptr,
          "null-options component creates");
    const std::string model_path_string = model_path.string();
    CHECK(rac_vlm_component_load_model(component, model_path_string.c_str(), nullptr,
                                       "advanced.vlm.null-options",
                                       "Advanced VLM NULL options") == RAC_SUCCESS,
          "null-options component model loads");

    rac_vlm_image_t image{};
    image.format = RAC_VLM_IMAGE_FORMAT_FILE_PATH;
    image.file_path = "/tmp/test-image.png";
    rac_vlm_result_t result{};
    g_vlm_process_got_options = false;
    CHECK(rac_vlm_component_process(component, &image, "describe", nullptr, &result) ==
              RAC_SUCCESS,
          "process with NULL options succeeds");
    CHECK(g_vlm_process_got_options, "process with NULL options passes the component defaults");

    const rac_vlm_options_t& got = g_last_vlm_process_options;
    const rac_vlm_options_t& want = RAC_VLM_OPTIONS_DEFAULT;
    CHECK(got.top_k == want.top_k, "NULL options use the default top_k");
    CHECK(got.seed == want.seed, "NULL options use the default seed");
    CHECK(got.repetition_penalty == want.repetition_penalty,
          "NULL options use the default repetition_penalty");
    CHECK(got.min_p == want.min_p, "NULL options use the default min_p");
    CHECK(got.model_family == want.model_family, "NULL options use the default model_family");
    CHECK(got.custom_chat_template == nullptr && got.image_marker_override == nullptr,
          "NULL options carry no chat template or image marker");
    CHECK(got.emit_image_embeddings == RAC_FALSE, "NULL options do not emit image embeddings");
    CHECK(got.max_tokens == 2048 && got.temperature == 0.7f && got.top_p == 0.9f,
          "NULL options keep the component's own sampling defaults");
    CHECK(got.stop_sequences == nullptr && got.num_stop_sequences == 0 &&
              got.streaming_enabled == RAC_TRUE && got.system_prompt == nullptr &&
              got.max_image_size == 0 && got.n_threads == 0 && got.use_gpu == RAC_TRUE,
          "NULL options keep the fields the component already set");

    rac_vlm_result_free(&result);
    rac_vlm_component_destroy(component);
    (void)rac_plugin_unregister("llamacpp");
    return 0;
}

int test_vlm_companion_resolution() {
    auto root = temp_root("vlm");
    auto model_path = root / "model.gguf";
    auto mmproj_path = root / "mmproj-model.gguf";
    write_file(model_path, "GGUFmodel");
    write_file(mmproj_path, "GGUFmmproj");

    // After the LLM/VLM plugin unification, llama.cpp publishes ONE vtable
    // named "llamacpp" with both llm_ops and vlm_ops slots filled. The VLM
    // service pins to "llamacpp" for RAC_FRAMEWORK_LLAMACPP, so the test
    // mock must register under the same name to be discoverable by the
    // pinned route.
    rac_vlm_service_ops_t vlm_ops = make_vlm_ops();
    rac_engine_vtable_t vlm_vtable = make_vtable("llamacpp", nullptr, nullptr, &vlm_ops);
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&vlm_vtable) == RAC_SUCCESS, "VLM companion test plugin registers");

    rac_model_info_t model{};
    model.id = const_cast<char*>("advanced.vlm");
    model.name = const_cast<char*>("Advanced VLM");
    model.category = RAC_MODEL_CATEGORY_MULTIMODAL;
    model.format = RAC_MODEL_FORMAT_GGUF;
    model.framework = RAC_FRAMEWORK_LLAMACPP;
    std::string root_string = root.string();
    model.local_path = const_cast<char*>(root_string.c_str());
    CHECK(rac_register_model(&model) == RAC_SUCCESS, "VLM model registers globally");

    rac_handle_t handle = nullptr;
    g_last_vlm_create_model.clear();
    g_last_vlm_create_config.clear();
    CHECK(rac_vlm_create("advanced.vlm", &handle) == RAC_SUCCESS && handle != nullptr,
          "VLM create succeeds through plugin route");
    CHECK(g_last_vlm_create_model == model_path.string(),
          "VLM create passes resolved primary model path");
    CHECK(g_last_vlm_create_config.find(mmproj_path.string()) != std::string::npos,
          "VLM create passes resolved mmproj_path in config_json");
    rac_vlm_destroy(handle);
    (void)rac_plugin_unregister("llamacpp");
    return 0;
}

int test_embeddings_mocked_result() {
    rac_sdk_event_clear_queue();
    DummyEmbeddings impl;
    rac_embeddings_service_ops_t ops = make_embedding_ops();
    rac_embeddings_service_t service{&ops, &impl, "mock-embeddings"};

    runanywhere::v1::EmbeddingsRequest request;
    request.add_texts("alpha");
    request.add_texts("beta");
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "EmbeddingsRequest serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_embeddings_embed_batch_proto(&service, bytes.data(), bytes.size(), &out);
    runanywhere::v1::EmbeddingsResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "embeddings proto returns EmbeddingsResult");
    CHECK(result.vectors_size() == 2, "embeddings result has one vector per text");
    CHECK(result.dimension() == 3, "embeddings result carries dimension");
    // EmbeddingVector.text was deleted outright (dead surface, no consumer);
    // vectors[i] corresponds to texts[i] by position, not by echoed text.
    CHECK(result.vectors(0).input_index() == 0, "embeddings result preserves positional ordering");
    CHECK(result.vectors(0).values_size() == 3 && result.vectors(0).values(0) == 1.0f,
          "embeddings result carries mocked values");
    CHECK(poll_capability(runanywhere::v1::CAPABILITY_OPERATION_EVENT_KIND_EMBEDDINGS_STARTED),
          "embeddings emits started capability event");
    CHECK(poll_capability(runanywhere::v1::CAPABILITY_OPERATION_EVENT_KIND_EMBEDDINGS_COMPLETED),
          "embeddings emits completed capability event");
    rac_proto_buffer_free(&out);
    return 0;
}

int test_embeddings_options_mapping() {
    runanywhere::v1::EmbeddingsOptions options;
    options.set_normalize(true);
    options.set_pooling(runanywhere::v1::EMBEDDINGS_POOLING_STRATEGY_CLS);
    options.set_n_threads(6);
    options.set_truncate(false);
    options.set_batch_size(32);

    rac_embeddings_options_t raw = RAC_EMBEDDINGS_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_embeddings_options_from_proto(options, &raw) == RAC_SUCCESS,
          "EmbeddingsOptions maps to the C ABI");
    CHECK(raw.normalize == RAC_EMBEDDINGS_NORMALIZE_L2,
          "normalize_mode maps exactly");
    CHECK(raw.pooling == RAC_EMBEDDINGS_POOLING_CLS, "embedding pooling maps exactly");
    CHECK(raw.n_threads == 6, "embedding thread override maps exactly");
    CHECK(raw.truncate == 0, "explicit truncate=false maps exactly");
    CHECK(raw.batch_size == 32, "embedding batch size maps exactly");

    // normalize is `optional` with rac_default "true": "Unset = true. false
    // returns the raw pooled vector" (embeddings_options.proto). Explicit false
    // is the only way to ask for the raw vector, so it has to survive the hop.
    runanywhere::v1::EmbeddingsOptions no_normalize;
    no_normalize.set_normalize(false);
    raw = RAC_EMBEDDINGS_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_embeddings_options_from_proto(no_normalize, &raw) == RAC_SUCCESS,
          "EmbeddingsOptions with normalize=false maps");
    CHECK(raw.normalize == RAC_EMBEDDINGS_NORMALIZE_NONE,
          "an explicit normalize=false reaches the C ABI as NONE");

    runanywhere::v1::EmbeddingsOptions yes_normalize;
    yes_normalize.set_normalize(true);
    raw = RAC_EMBEDDINGS_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_embeddings_options_from_proto(yes_normalize, &raw) == RAC_SUCCESS,
          "EmbeddingsOptions with normalize=true maps");
    CHECK(raw.normalize == RAC_EMBEDDINGS_NORMALIZE_L2,
          "an explicit normalize=true stays L2");

    runanywhere::v1::EmbeddingsOptions defaults;
    raw = RAC_EMBEDDINGS_OPTIONS_DEFAULT;
    CHECK(rac::foundation::rac_embeddings_options_from_proto(defaults, &raw) == RAC_SUCCESS,
          "default EmbeddingsOptions maps");
    CHECK(raw.normalize == RAC_EMBEDDINGS_NORMALIZE_L2 && raw.pooling == -1 && raw.n_threads == 0 &&
              raw.truncate == -1 && raw.batch_size == 0,
          "unset exact overrides retain backend defaults");

    options.set_n_threads(-1);
    CHECK(rac::foundation::rac_embeddings_options_from_proto(options, &raw) ==
              RAC_ERROR_DECODING_ERROR,
          "negative embedding thread override is rejected as a decoding error");
    CHECK(rac::foundation::rac_embeddings_options_from_proto(options, nullptr) ==
              RAC_ERROR_NULL_POINTER,
          "null embeddings options destination is rejected");
    return 0;
}

int test_embeddings_vector_mapping() {
    runanywhere::v1::EmbeddingVector proto;
    proto.add_values(1.5f);
    CHECK(!rac::foundation::rac_embedding_vector_from_proto(proto, nullptr),
          "null destination rejected for embedding vector adapter");

    runanywhere::v1::EmbeddingVector empty_proto;
    rac_embedding_vector_t empty_vec{};
    empty_vec.dimension = 42;
    CHECK(rac::foundation::rac_embedding_vector_from_proto(empty_proto, &empty_vec),
          "empty embedding vector maps successfully");
    CHECK(empty_vec.dimension == 0 && empty_vec.data == nullptr,
          "empty embedding vector sets zero dimension and null data");

    runanywhere::v1::EmbeddingVector non_empty_proto;
    non_empty_proto.add_values(0.5f);
    non_empty_proto.add_values(-1.25f);
    non_empty_proto.add_values(2.0f);
    rac_embedding_vector_t vec{};
    CHECK(rac::foundation::rac_embedding_vector_from_proto(non_empty_proto, &vec),
          "non-empty embedding vector maps successfully");
    CHECK(vec.dimension == 3 && vec.data != nullptr,
          "non-empty embedding vector preserves dimension and allocates data");
    if (vec.data) {
        CHECK(vec.data[0] == 0.5f && vec.data[1] == -1.25f && vec.data[2] == 2.0f,
              "embedding vector values match proto");
        rac_free(vec.data);
    }
    return 0;
}

struct ProgressCapture {
    std::vector<std::vector<uint8_t>> progress;
};

rac_bool_t diffusion_progress_capture(const uint8_t* bytes, size_t size, void* user_data) {
    auto* capture = static_cast<ProgressCapture*>(user_data);
    capture->progress.emplace_back(bytes, bytes + size);
    return RAC_TRUE;
}

int test_diffusion_progress_cancel_and_unsupported() {
    DummyDiffusion impl;
    rac_diffusion_service_ops_t ops{};
    ops.generate = dummy_diffusion_generate;
    ops.generate_with_progress = dummy_diffusion_progress;
    ops.cancel = dummy_diffusion_cancel;
    rac_diffusion_service_t service{&ops, &impl, "mock-diffusion"};

    runanywhere::v1::DiffusionGenerationOptions options;
    options.set_prompt("a test image");
    options.set_width(32);
    options.set_height(32);
    options.set_steps(2);
    options.set_seed(123);
    std::vector<uint8_t> bytes;
    CHECK(serialize(options, &bytes), "DiffusionGenerationOptions serializes");

    ProgressCapture capture;
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_diffusion_generate_with_progress_proto(
        &service, bytes.data(), bytes.size(), diffusion_progress_capture, &capture, &out);
    runanywhere::v1::DiffusionResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "diffusion progress proto returns DiffusionResult");
    // DiffusionResult.image_data was replaced by a repeated `images` field
    // (one DiffusionImage per requested image; commons emits exactly one
    // until the C ABI grows a list), with its own `data` per entry.
    CHECK(result.images_size() == 1 && result.images(0).data().size() == 4,
          "diffusion result carries image bytes");
    CHECK(capture.progress.size() == 1, "diffusion progress callback receives event");
    runanywhere::v1::DiffusionProgress progress;
    CHECK(progress.ParseFromArray(capture.progress[0].data(),
                                  static_cast<int>(capture.progress[0].size())) &&
              progress.current_step() == 1,
          "diffusion progress bytes decode");
    rac_proto_buffer_free(&out);

    CHECK(rac_diffusion_cancel_proto(&service) == RAC_SUCCESS, "diffusion cancel proto succeeds");
    CHECK(impl.cancel_count == 1, "diffusion cancel dispatches backend cancel");

    rac_diffusion_service_ops_t unsupported_ops{};
    rac_diffusion_service_t unsupported_service{&unsupported_ops, &impl, "unsupported"};
    rac_proto_buffer_init(&out);
    rc = rac_diffusion_generate_proto(&unsupported_service, bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_ERROR_NOT_SUPPORTED, "unsupported diffusion backend returns typed C ABI error");
    CHECK(out.status == RAC_ERROR_NOT_SUPPORTED,
          "unsupported diffusion backend marks proto buffer error");
    rac_proto_buffer_free(&out);
    return 0;
}

int test_rag_ingest_query_mocked_path() {
    g_dummy_embedding_output_dimension = 3;
    g_dummy_embedding_reported_dimension = 0;
    rac_embeddings_service_ops_t embedding_ops = make_embedding_ops();
    rac_llm_service_ops_t llm_ops = make_llm_ops(/*supports_lora=*/true);
    rac_engine_vtable_t onnx = make_vtable("onnx", nullptr, &embedding_ops, nullptr);
    rac_engine_vtable_t llamacpp = make_vtable("llamacpp", &llm_ops, nullptr, nullptr);
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&onnx) == RAC_SUCCESS, "RAG embeddings plugin registers");
    CHECK(rac_plugin_register(&llamacpp) == RAC_SUCCESS, "RAG LLM plugin registers");

    // RAGConfiguration carries model ids. Register mock embedding / LLM
    // models in the global model registry so the commons RAG session create
    // ABI can resolve the ids to filesystem paths.
    auto root = temp_root("rag");
    auto embedding_path = root / "mock-embeddings.onnx";
    auto llm_path = root / "mock-llm.gguf";
    write_file(embedding_path, "ONNXembed");
    write_file(llm_path, "GGUFllm");

    std::string embedding_path_str = embedding_path.string();
    std::string llm_path_str = llm_path.string();

    rac_model_info_t embedding_model{};
    embedding_model.id = const_cast<char*>("rag.embedding.mock");
    embedding_model.name = const_cast<char*>("RAG Mock Embedding");
    embedding_model.category = RAC_MODEL_CATEGORY_EMBEDDING;
    embedding_model.format = RAC_MODEL_FORMAT_ONNX;
    embedding_model.framework = RAC_FRAMEWORK_ONNX;
    embedding_model.local_path = const_cast<char*>(embedding_path_str.c_str());
    CHECK(rac_register_model(&embedding_model) == RAC_SUCCESS,
          "RAG embedding model registers globally");

    rac_model_info_t llm_model{};
    llm_model.id = const_cast<char*>("rag.llm.mock");
    llm_model.name = const_cast<char*>("RAG Mock LLM");
    llm_model.category = RAC_MODEL_CATEGORY_LANGUAGE;
    llm_model.format = RAC_MODEL_FORMAT_GGUF;
    llm_model.framework = RAC_FRAMEWORK_LLAMACPP;
    llm_model.local_path = const_cast<char*>(llm_path_str.c_str());
    CHECK(rac_register_model(&llm_model) == RAC_SUCCESS, "RAG LLM model registers globally");

    runanywhere::v1::RAGConfiguration config;
    config.set_embedding_model_id("rag.embedding.mock");
    config.set_llm_model_id("rag.llm.mock");
    config.set_embedding_dimension(3);
    config.set_top_k(1);
    config.set_score_threshold(0.0f);
    config.set_chunk_size(256);
    config.set_chunk_overlap(0);
    std::vector<uint8_t> config_bytes;
    CHECK(serialize(config, &config_bytes), "RAGConfiguration serializes");

    rac_handle_t session = nullptr;
    CHECK(rac_rag_session_create_proto(config_bytes.data(), config_bytes.size(), &session) ==
                  RAC_SUCCESS &&
              session != nullptr,
          "RAG session creates from proto");

    runanywhere::v1::RAGDocument document;
    document.set_id("doc-1");
    document.set_text("RunAnywhere centralizes RAG ingestion and querying in C++.");
    (*document.mutable_metadata())["section"] = "unit-test";
    std::vector<uint8_t> document_bytes;
    CHECK(serialize(document, &document_bytes), "RAGDocument serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    // Drain any preexisting events so we can assert canonical
    // ingest/query lifecycle events without false positives from earlier
    // test sequences.
    rac_sdk_event_clear_queue();
    rac_result_t rc =
        rac_rag_ingest_proto(session, document_bytes.data(), document_bytes.size(), &out);
    runanywhere::v1::RAGStatistics stats;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &stats), "RAG ingest returns statistics");
    CHECK(stats.indexed_chunks() >= 1, "RAG ingest indexes chunks");
    CHECK(g_dummy_embed_batch_input_type == RAC_EMBEDDINGS_INPUT_TYPE_DOCUMENT,
          "RAG embeds chunks as documents");
    rac_proto_buffer_free(&out);
    // Bespoke RAG ingestion publishes the canonical SDKEvent
    // capability lifecycle (matches what an L5 solution composing
    // embed -> retrieve would emit on its event stream).
    CHECK(poll_capability(runanywhere::v1::CAPABILITY_OPERATION_EVENT_KIND_RAG_INGESTION_STARTED),
          "RAG ingest publishes RAG_INGESTION_STARTED");
    CHECK(poll_capability(runanywhere::v1::CAPABILITY_OPERATION_EVENT_KIND_RAG_INGESTION_COMPLETED),
          "RAG ingest publishes RAG_INGESTION_COMPLETED");

    // RAGQueryOptions.question was renamed to `query` (matching
    // RAGSearchRequest and RAGRetrievalOptions naming).
    runanywhere::v1::RAGQueryOptions query;
    query.set_query("Where does RAG live?");
    query.mutable_generation()->set_max_output_tokens(32);
    query.mutable_generation()->set_temperature(0.0f);
    query.mutable_generation()->mutable_reasoning()->set_mode(runanywhere::v1::REASONING_MODE_OFF);
    std::vector<uint8_t> query_bytes;
    CHECK(serialize(query, &query_bytes), "RAGQueryOptions serializes");
    rac_proto_buffer_init(&out);
    rac_sdk_event_clear_queue();
    rc = rac_rag_query_proto(session, query_bytes.data(), query_bytes.size(), &out);
    runanywhere::v1::RAGResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result), "RAG query returns RAGResult");
    CHECK(result.answer() == "mock answer", "RAG query uses mocked LLM path");
    CHECK(g_dummy_embed_input_type == RAC_EMBEDDINGS_INPUT_TYPE_QUERY,
          "RAG embeds the question as a query");
    CHECK(g_dummy_llm_last_max_tokens == 32, "RAG query preserves bounded token budget");
    CHECK(g_dummy_llm_last_temperature == 0.0f, "RAG query preserves greedy temperature");
    CHECK(g_dummy_llm_last_disable_thinking == RAC_TRUE, "RAG query forwards thinking suppression");
    CHECK(result.retrieved_chunks_size() >= 1, "RAG query returns retrieved chunks");
    rac_proto_buffer_free(&out);
    // Bespoke RAG query path emits the canonical query lifecycle
    // events (equivalent to an L5 retrieve -> generate solution).
    CHECK(poll_capability(runanywhere::v1::CAPABILITY_OPERATION_EVENT_KIND_RAG_QUERY_STARTED),
          "RAG query publishes RAG_QUERY_STARTED");
    CHECK(poll_capability(runanywhere::v1::CAPABILITY_OPERATION_EVENT_KIND_RAG_QUERY_COMPLETED),
          "RAG query publishes RAG_QUERY_COMPLETED");

    // temperature and top_k are `optional` in llm_options.proto, so a
    // generation submessage that sets neither must leave the
    // RAC_LLM_OPTIONS_DEFAULT values in place rather than collapse to the
    // proto3 zero -- 0.0f and 0 are both legal explicit settings here
    // (greedy sampling / top-k disabled), so neither can act as a sentinel.
    runanywhere::v1::RAGQueryOptions unset_sampling_query;
    unset_sampling_query.set_query("Where does RAG live?");
    unset_sampling_query.mutable_generation()->set_max_output_tokens(32);
    std::vector<uint8_t> unset_sampling_bytes;
    CHECK(serialize(unset_sampling_query, &unset_sampling_bytes),
          "RAGQueryOptions with no sampling knobs serializes");
    g_dummy_llm_last_temperature = -1.0f;
    g_dummy_llm_last_top_k = -1;
    rac_proto_buffer_init(&out);
    rc = rac_rag_query_proto(session, unset_sampling_bytes.data(), unset_sampling_bytes.size(),
                             &out);
    CHECK(rc == RAC_SUCCESS, "RAG query with no sampling knobs succeeds");
    CHECK(g_dummy_llm_last_temperature == RAC_LLM_OPTIONS_DEFAULT.temperature,
          "RAG query keeps the default temperature when the field is unset");
    CHECK(g_dummy_llm_last_top_k == RAC_LLM_OPTIONS_DEFAULT.top_k,
          "RAG query keeps the default top_k when the field is unset");
    rac_proto_buffer_free(&out);
    rac_sdk_event_clear_queue();

    // The other half of the same contract: 0 is a legal explicit top_k
    // (top-k filtering disabled), so it has to survive rather than be read as
    // "unset". This is what stops the bug from being "fixed" with a
    // value-based sentinel such as `gen.top_k() > 0 ? gen.top_k() : default`,
    // which would satisfy the unset case above while silently discarding a
    // caller's explicit 0.
    runanywhere::v1::RAGQueryOptions explicit_zero_query;
    explicit_zero_query.set_query("Where does RAG live?");
    explicit_zero_query.mutable_generation()->set_max_output_tokens(32);
    explicit_zero_query.mutable_generation()->set_top_k(0);
    std::vector<uint8_t> explicit_zero_bytes;
    CHECK(serialize(explicit_zero_query, &explicit_zero_bytes),
          "RAGQueryOptions with an explicit top_k of 0 serializes");
    g_dummy_llm_last_top_k = -1;
    rac_proto_buffer_init(&out);
    rc = rac_rag_query_proto(session, explicit_zero_bytes.data(), explicit_zero_bytes.size(), &out);
    CHECK(rc == RAC_SUCCESS, "RAG query with an explicit top_k of 0 succeeds");
    CHECK(g_dummy_llm_last_top_k == 0, "RAG query honours an explicit top_k of 0");
    rac_proto_buffer_free(&out);
    rac_sdk_event_clear_queue();

    // The rest of the generation knobs are `optional` in llm_options.proto too,
    // so the same contract holds for each of them: ABSENT keeps the default
    // (RAG's own 512 tokens and top_p 0.9 where it has them) and any value the
    // caller sets, including 0, is honoured verbatim.
    //
    // Runs one RAG query over `target` and drops the result; the mocked LLM
    // records the options it was called with in the g_dummy_llm_* globals.
    auto run_query = [](rac_handle_t target, const runanywhere::v1::RAGQueryOptions& options) {
        std::vector<uint8_t> bytes;
        if (!serialize(options, &bytes))
            return RAC_ERROR_INVALID_ARGUMENT;
        rac_proto_buffer_t buffer;
        rac_proto_buffer_init(&buffer);
        const rac_result_t status =
            rac_rag_query_proto(target, bytes.data(), bytes.size(), &buffer);
        rac_proto_buffer_free(&buffer);
        rac_sdk_event_clear_queue();
        return status;
    };
    auto reset_answer_captures = [] {
        g_dummy_llm_last_max_tokens = -1;
        g_dummy_llm_last_top_p = -1.0f;
        g_dummy_llm_last_repetition_penalty = -1.0f;
        g_dummy_llm_last_frequency_penalty = -1.0f;
        g_dummy_llm_last_presence_penalty = -1.0f;
        g_dummy_llm_last_min_p = -1.0f;
        g_dummy_llm_last_seed = -1;
        g_dummy_llm_last_stop_sequences.assign(1, "not-captured");
    };

    // A generation submessage that sets only a temperature makes the message
    // present while leaving every other knob absent.
    runanywhere::v1::RAGQueryOptions unset_knobs;
    unset_knobs.set_query("Where does RAG live?");
    unset_knobs.mutable_generation()->set_temperature(0.2f);
    reset_answer_captures();
    CHECK(run_query(session, unset_knobs) == RAC_SUCCESS,
          "RAG query with only a temperature succeeds");
    CHECK(g_dummy_llm_last_max_tokens == 512,
          "RAG query falls back to 512 tokens when max_output_tokens is unset");
    CHECK(g_dummy_llm_last_top_p == 0.9f, "RAG query falls back to top_p 0.9 when it is unset");
    CHECK(g_dummy_llm_last_repetition_penalty == RAC_LLM_OPTIONS_DEFAULT.repetition_penalty,
          "RAG query keeps the default repeat_penalty when it is unset");
    CHECK(g_dummy_llm_last_frequency_penalty == RAC_LLM_OPTIONS_DEFAULT.frequency_penalty,
          "RAG query keeps the default frequency_penalty when it is unset");
    CHECK(g_dummy_llm_last_presence_penalty == RAC_LLM_OPTIONS_DEFAULT.presence_penalty,
          "RAG query keeps the default presence_penalty when it is unset");
    CHECK(g_dummy_llm_last_min_p == RAC_LLM_OPTIONS_DEFAULT.min_p,
          "RAG query keeps the default min_p when it is unset");
    CHECK(g_dummy_llm_last_seed == RAC_LLM_OPTIONS_DEFAULT.seed,
          "RAG query keeps the default seed when it is unset");
    CHECK(g_dummy_llm_last_stop_sequences.empty(), "RAG query invents no stop sequences");

    // 0 is a legal explicit top_p, so a value-based sentinel (`> 0`) that
    // rewrote it to the RAG default would satisfy the unset case above while
    // discarding the caller's request. max_output_tokens and repeat_penalty
    // have no usable zero, so 0 keeps the default there (idl/llm_options.proto).
    runanywhere::v1::RAGQueryOptions explicit_zero_knobs;
    explicit_zero_knobs.set_query("Where does RAG live?");
    explicit_zero_knobs.mutable_generation()->set_max_output_tokens(0);
    explicit_zero_knobs.mutable_generation()->set_top_p(0.0f);
    explicit_zero_knobs.mutable_generation()->set_repeat_penalty(0.0f);
    reset_answer_captures();
    CHECK(run_query(session, explicit_zero_knobs) == RAC_SUCCESS,
          "RAG query with explicit zero knobs succeeds");
    CHECK(g_dummy_llm_last_max_tokens == 512,
          "RAG query keeps the 512-token default for max_output_tokens 0");
    CHECK(g_dummy_llm_last_top_p == 0.0f, "RAG query honours an explicit top_p of 0");
    CHECK(g_dummy_llm_last_repetition_penalty == RAC_LLM_OPTIONS_DEFAULT.repetition_penalty,
          "RAG query keeps the default repeat_penalty for 0");

    // Knobs that had no route into the RAG answer call now reach it.
    runanywhere::v1::RAGQueryOptions forwarded_knobs;
    forwarded_knobs.set_query("Where does RAG live?");
    forwarded_knobs.mutable_generation()->set_repeat_penalty(1.3f);
    forwarded_knobs.mutable_generation()->set_frequency_penalty(0.4f);
    forwarded_knobs.mutable_generation()->set_presence_penalty(0.2f);
    forwarded_knobs.mutable_generation()->set_min_p(0.1f);
    forwarded_knobs.mutable_generation()->set_seed(1234);
    forwarded_knobs.mutable_generation()->add_stop_sequences("END");
    forwarded_knobs.mutable_generation()->add_stop_sequences("###");
    reset_answer_captures();
    CHECK(run_query(session, forwarded_knobs) == RAC_SUCCESS,
          "RAG query with extra knobs succeeds");
    CHECK(g_dummy_llm_last_repetition_penalty == 1.3f, "RAG query forwards repeat_penalty");
    CHECK(g_dummy_llm_last_frequency_penalty == 0.4f, "RAG query forwards frequency_penalty");
    CHECK(g_dummy_llm_last_presence_penalty == 0.2f, "RAG query forwards presence_penalty");
    CHECK(g_dummy_llm_last_min_p == 0.1f, "RAG query forwards min_p");
    CHECK(g_dummy_llm_last_seed == 1234, "RAG query forwards seed");
    CHECK((g_dummy_llm_last_stop_sequences == std::vector<std::string>{"END", "###"}),
          "RAG query forwards stop_sequences in order");

    // An empty stop string matches at offset 0 on an engine that does a plain
    // substring search, so it would end the answer on the first token. The
    // other proto adapters drop empty elements; the RAG path has to as well.
    runanywhere::v1::RAGQueryOptions empty_stop_knobs;
    empty_stop_knobs.set_query("Where does RAG live?");
    empty_stop_knobs.mutable_generation()->add_stop_sequences("");
    empty_stop_knobs.mutable_generation()->add_stop_sequences("END");
    empty_stop_knobs.mutable_generation()->add_stop_sequences("");
    reset_answer_captures();
    CHECK(run_query(session, empty_stop_knobs) == RAC_SUCCESS,
          "RAG query with empty stop sequences succeeds");
    CHECK((g_dummy_llm_last_stop_sequences == std::vector<std::string>{"END"}),
          "RAG query drops empty stop sequences and keeps the rest");
    runanywhere::v1::RAGQueryOptions only_empty_stop_knobs;
    only_empty_stop_knobs.set_query("Where does RAG live?");
    only_empty_stop_knobs.mutable_generation()->add_stop_sequences("");
    reset_answer_captures();
    CHECK(run_query(session, only_empty_stop_knobs) == RAC_SUCCESS,
          "RAG query with only an empty stop sequence succeeds");
    CHECK(g_dummy_llm_last_stop_sequences.empty(),
          "RAG query passes no stop sequences when every one is empty");

    // top_p is a probability mass, so an out-of-range value stays in [0, 1].
    runanywhere::v1::RAGQueryOptions high_top_p_knobs;
    high_top_p_knobs.set_query("Where does RAG live?");
    high_top_p_knobs.mutable_generation()->set_top_p(1.5f);
    reset_answer_captures();
    CHECK(run_query(session, high_top_p_knobs) == RAC_SUCCESS,
          "RAG query with a high top_p succeeds");
    CHECK(g_dummy_llm_last_top_p == 1.0f, "RAG query clamps a top_p above 1 to 1");
    runanywhere::v1::RAGQueryOptions negative_top_p_knobs;
    negative_top_p_knobs.set_query("Where does RAG live?");
    negative_top_p_knobs.mutable_generation()->set_top_p(-0.5f);
    reset_answer_captures();
    CHECK(run_query(session, negative_top_p_knobs) == RAC_SUCCESS,
          "RAG query with a negative top_p succeeds");
    CHECK(g_dummy_llm_last_top_p == 0.0f, "RAG query clamps a negative top_p to 0");

    // std::clamp returns NaN unchanged, so a non-finite top_p is rejected up
    // front instead of reaching the engine outside the [0, 1] guarantee.
    for (const float non_finite : {std::numeric_limits<float>::quiet_NaN(),
                                   std::numeric_limits<float>::infinity()}) {
        runanywhere::v1::RAGQueryOptions non_finite_top_p_knobs;
        non_finite_top_p_knobs.set_query("Where does RAG live?");
        non_finite_top_p_knobs.mutable_generation()->set_top_p(non_finite);
        reset_answer_captures();
        CHECK(run_query(session, non_finite_top_p_knobs) == RAC_ERROR_INVALID_ARGUMENT,
              "RAG query rejects a non-finite top_p");
        CHECK(g_dummy_llm_last_top_p == -1.0f,
              "RAG query never calls the engine with a non-finite top_p");
    }

    // The reranker's relevance scorer is an internal call that reuses the
    // query's options. It has to keep scoring with its own settings: a stop
    // sequence the caller set for the answer can cut the "<index>: <score>"
    // lines short, and a penalty skews the digits.
    runanywhere::v1::RAGConfiguration rerank_config = config;
    rerank_config.set_top_k(2);
    rerank_config.set_rerank_results(true);
    std::vector<uint8_t> rerank_config_bytes;
    CHECK(serialize(rerank_config, &rerank_config_bytes), "reranking RAGConfiguration serializes");
    rac_handle_t rerank_session = nullptr;
    CHECK(rac_rag_session_create_proto(rerank_config_bytes.data(), rerank_config_bytes.size(),
                                       &rerank_session) == RAC_SUCCESS &&
              rerank_session != nullptr,
          "reranking RAG session creates from proto");
    for (const char* doc_id : {"rerank-doc-1", "rerank-doc-2"}) {
        runanywhere::v1::RAGDocument rerank_document;
        rerank_document.set_id(doc_id);
        rerank_document.set_text(std::string("Document ") + doc_id + " describes RAG in C++.");
        std::vector<uint8_t> rerank_document_bytes;
        CHECK(serialize(rerank_document, &rerank_document_bytes),
              "reranking RAGDocument serializes");
        rac_proto_buffer_init(&out);
        CHECK(rac_rag_ingest_proto(rerank_session, rerank_document_bytes.data(),
                                   rerank_document_bytes.size(), &out) == RAC_SUCCESS,
              "reranking RAG session ingests a document");
        rac_proto_buffer_free(&out);
    }
    rac_sdk_event_clear_queue();

    runanywhere::v1::RAGQueryOptions rerank_query;
    rerank_query.set_query("Where does RAG live?");
    rerank_query.mutable_generation()->set_repeat_penalty(1.3f);
    rerank_query.mutable_generation()->set_frequency_penalty(0.4f);
    rerank_query.mutable_generation()->set_presence_penalty(0.2f);
    rerank_query.mutable_generation()->set_min_p(0.1f);
    rerank_query.mutable_generation()->set_seed(99);
    rerank_query.mutable_generation()->add_stop_sequences("END");
    g_dummy_llm_generate_calls = 0;
    g_dummy_llm_generate_last_num_stop_sequences = 99;
    g_dummy_llm_generate_last_repetition_penalty = -1.0f;
    g_dummy_llm_generate_last_frequency_penalty = -1.0f;
    g_dummy_llm_generate_last_presence_penalty = -1.0f;
    g_dummy_llm_generate_last_min_p = -1.0f;
    g_dummy_llm_generate_last_seed = -1;
    reset_answer_captures();
    CHECK(run_query(rerank_session, rerank_query) == RAC_SUCCESS, "reranking RAG query succeeds");
    CHECK(g_dummy_llm_generate_calls >= 1,
          "the reranker scores the retrieved chunks through the LLM");
    CHECK(g_dummy_llm_generate_last_num_stop_sequences == 0,
          "the reranker's scorer does not inherit the answer's stop sequences");
    CHECK(g_dummy_llm_generate_last_repetition_penalty ==
              RAC_LLM_OPTIONS_DEFAULT.repetition_penalty,
          "the reranker's scorer does not inherit the answer's repeat_penalty");
    CHECK(g_dummy_llm_generate_last_frequency_penalty == RAC_LLM_OPTIONS_DEFAULT.frequency_penalty,
          "the reranker's scorer does not inherit the answer's frequency_penalty");
    CHECK(g_dummy_llm_generate_last_presence_penalty == RAC_LLM_OPTIONS_DEFAULT.presence_penalty,
          "the reranker's scorer does not inherit the answer's presence_penalty");
    CHECK(g_dummy_llm_generate_last_min_p == RAC_LLM_OPTIONS_DEFAULT.min_p,
          "the reranker's scorer does not inherit the answer's min_p");
    CHECK(g_dummy_llm_generate_last_seed == RAC_LLM_OPTIONS_DEFAULT.seed,
          "the reranker's scorer does not inherit the answer's seed");
    CHECK((g_dummy_llm_last_stop_sequences == std::vector<std::string>{"END"}),
          "the answer call still receives the caller's stop sequences");
    CHECK(g_dummy_llm_last_seed == 99, "the answer call still receives the caller's seed");
    rac_rag_session_destroy_proto(rerank_session);

    // A token-limited thinking phase may omit its closing tag. The RAG result
    // must keep that private content out of answer while retaining typed
    // thinking_content for non-UI consumers.
    g_dummy_llm_stream_response = "Visible answer. <think>unfinished private reasoning";
    rac_proto_buffer_init(&out);
    rc = rac_rag_query_proto(session, query_bytes.data(), query_bytes.size(), &out);
    result.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "RAG truncated-thinking query returns RAGResult");
    CHECK(result.answer() == "Visible answer.", "RAG answer strips an unclosed thinking block");
    CHECK(result.thinking_content() == "unfinished private reasoning",
          "RAG result retains typed truncated thinking");
    rac_proto_buffer_free(&out);
    g_dummy_llm_stream_response.clear();

    // A RAGTokenSink returning false is itself a cancellation request. Backend
    // providers do not agree on which status to return after their callback
    // asks them to stop, so exercise both success and generic failure through
    // the real RAGBackend/provider path and require the portable result.
    rac_handle_t sink_embed_handle = nullptr;
    rac_handle_t sink_llm_handle = nullptr;
    runanywhere::v1::EmbeddingsCreateRequest embed_create_request;
    embed_create_request.set_model_id(embedding_path_str);
    std::vector<uint8_t> embed_create_bytes;
    CHECK(serialize(embed_create_request, &embed_create_bytes),
          "RAG sink-cancel embeddings request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_embeddings_create_proto(embed_create_bytes.data(), embed_create_bytes.size(), &out);
    runanywhere::v1::EmbeddingsCreateResult embed_create_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &embed_create_result) &&
              embed_create_result.error().c_abi_code() == 0 && embed_create_result.handle() != 0,
          "RAG sink-cancel embeddings service creates");
    sink_embed_handle = reinterpret_cast<rac_handle_t>(embed_create_result.handle());
    rac_proto_buffer_free(&out);
    CHECK(rac_llm_create(llm_path_str.c_str(), &sink_llm_handle) == RAC_SUCCESS &&
              sink_llm_handle != nullptr,
          "RAG sink-cancel LLM service creates");
    if (sink_embed_handle != nullptr && sink_llm_handle != nullptr) {
        runanywhere::rag::RAGBackendConfig sink_config;
        sink_config.embedding_dimension = 3;
        sink_config.top_k = 1;
        sink_config.similarity_threshold = 0.0f;
        sink_config.chunk_size = 256;
        sink_config.chunk_overlap = 0;
        runanywhere::rag::RAGBackend sink_backend(sink_config, sink_llm_handle, sink_embed_handle,
                                                  /*owns_services=*/true);
        sink_embed_handle = nullptr;
        sink_llm_handle = nullptr;
        CHECK(sink_backend.add_document(
                  "A consumer may stop streamed RAG generation after any delivered token."),
              "RAG sink-cancel corpus indexes");
        g_dummy_llm_stream_response = "first-token";
        g_dummy_llm_callback_after_consumer_stop.store(true, std::memory_order_release);
        for (const rac_result_t provider_rc : {RAC_SUCCESS, RAC_ERROR_INFERENCE_FAILED}) {
            g_dummy_llm_consumer_stop_result.store(provider_rc, std::memory_order_release);
            int sink_calls = 0;
            rac_llm_result_t sink_result{};
            nlohmann::json sink_metadata;
            const rac_result_t sink_rc =
                sink_backend.query("When may a consumer stop?", nullptr, &sink_result,
                                   sink_metadata, [&sink_calls](const std::string&) {
                                       ++sink_calls;
                                       return false;
                                   });
            CHECK(sink_calls == 1,
                  "RAG token sink is not re-entered by a provider after consumer stop");
            CHECK(sink_rc == RAC_ERROR_CANCELLED,
                  provider_rc == RAC_SUCCESS
                      ? "RAG maps provider success after sink stop to cancelled"
                      : "RAG maps provider failure after sink stop to cancelled");
            rac_llm_result_free(&sink_result);
        }
        g_dummy_llm_stream_response.clear();
        g_dummy_llm_callback_after_consumer_stop.store(false, std::memory_order_release);
        g_dummy_llm_consumer_stop_result.store(RAC_ERROR_CANCELLED, std::memory_order_release);
    } else {
        if (sink_embed_handle != nullptr)
            rac_embeddings_destroy(sink_embed_handle);
        if (sink_llm_handle != nullptr)
            rac_llm_destroy(sink_llm_handle);
    }

    // Cancellation is delivered concurrently to the session-owned LLM rather
    // than waiting for the blocking query call to return naturally.
    g_dummy_llm_stream_started.store(false, std::memory_order_release);
    g_dummy_llm_block_stream.store(true, std::memory_order_release);
    std::atomic<rac_result_t> blocked_query_rc{RAC_SUCCESS};
    std::thread blocked_query([&] {
        rac_proto_buffer_t blocked_out;
        rac_proto_buffer_init(&blocked_out);
        blocked_query_rc.store(
            rac_rag_query_proto(session, query_bytes.data(), query_bytes.size(), &blocked_out),
            std::memory_order_release);
        rac_proto_buffer_free(&blocked_out);
    });
    for (int i = 0; i < 1000 && !g_dummy_llm_stream_started.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(g_dummy_llm_stream_started.load(std::memory_order_acquire),
          "RAG blocking generation starts");
    CHECK(rac_rag_cancel_proto(session) == RAC_SUCCESS, "RAG cancel reaches the session-owned LLM");
    blocked_query.join();
    CHECK(blocked_query_rc.load(std::memory_order_acquire) == RAC_ERROR_CANCELLED,
          "RAG blocking query returns cancelled");
    g_dummy_llm_block_stream.store(false, std::memory_order_release);

    // Providers disagree on callback-stop status: some return success and
    // others return a generic inference failure. Once the request cancel latch
    // is set, both must normalize to RAC_ERROR_CANCELLED rather than exposing
    // a partial answer or provider-specific error.
    g_dummy_llm_callback_after_cancel.store(true, std::memory_order_release);
    for (const rac_result_t provider_rc : {RAC_SUCCESS, RAC_ERROR_INFERENCE_FAILED}) {
        g_dummy_llm_post_cancel_result.store(provider_rc, std::memory_order_release);
        g_dummy_llm_stream_started.store(false, std::memory_order_release);
        g_dummy_llm_block_stream.store(true, std::memory_order_release);
        std::atomic<rac_result_t> normalized_query_rc{RAC_SUCCESS};
        std::thread normalized_query([&] {
            rac_proto_buffer_t normalized_out;
            rac_proto_buffer_init(&normalized_out);
            normalized_query_rc.store(rac_rag_query_proto(session, query_bytes.data(),
                                                          query_bytes.size(), &normalized_out),
                                      std::memory_order_release);
            rac_proto_buffer_free(&normalized_out);
        });
        for (int i = 0; i < 1000 && !g_dummy_llm_stream_started.load(std::memory_order_acquire);
             ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(g_dummy_llm_stream_started.load(std::memory_order_acquire),
              "RAG provider-specific cancellation test reaches generation");
        CHECK(rac_rag_cancel_proto(session) == RAC_SUCCESS,
              "RAG provider-specific cancellation is accepted");
        normalized_query.join();
        CHECK(normalized_query_rc.load(std::memory_order_acquire) == RAC_ERROR_CANCELLED,
              provider_rc == RAC_SUCCESS
                  ? "RAG maps provider success after callback stop to cancelled"
                  : "RAG maps provider inference failure after callback stop to cancelled");
        g_dummy_llm_block_stream.store(false, std::memory_order_release);
    }
    g_dummy_llm_callback_after_cancel.store(false, std::memory_order_release);
    g_dummy_llm_post_cancel_result.store(RAC_ERROR_CANCELLED, std::memory_order_release);

    // Cancel before the query reaches generation. The request-owned token is
    // already published while embedding is blocked, so query entry cannot
    // erase the cancel; retiring this request must also leave the next query
    // clean.
    g_dummy_embeddings_started.store(false, std::memory_order_release);
    g_dummy_embeddings_release.store(false, std::memory_order_release);
    g_dummy_embeddings_block.store(true, std::memory_order_release);
    std::atomic<rac_result_t> early_cancel_rc{RAC_SUCCESS};
    std::thread early_query([&] {
        rac_proto_buffer_t early_out;
        rac_proto_buffer_init(&early_out);
        early_cancel_rc.store(
            rac_rag_query_proto(session, query_bytes.data(), query_bytes.size(), &early_out),
            std::memory_order_release);
        rac_proto_buffer_free(&early_out);
    });
    for (int i = 0; i < 1000 && !g_dummy_embeddings_started.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(g_dummy_embeddings_started.load(std::memory_order_acquire),
          "RAG early-cancel query reaches embedding");
    CHECK(rac_rag_cancel_proto(session) == RAC_SUCCESS,
          "RAG cancel is accepted before generation entry");
    g_dummy_embeddings_release.store(true, std::memory_order_release);
    early_query.join();
    CHECK(early_cancel_rc.load(std::memory_order_acquire) == RAC_ERROR_CANCELLED,
          "RAG cancel before generation entry is preserved");
    g_dummy_embeddings_block.store(false, std::memory_order_release);

    rac_proto_buffer_init(&out);
    rc = rac_rag_query_proto(session, query_bytes.data(), query_bytes.size(), &out);
    result.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "RAG independent query succeeds after early cancellation");
    CHECK(result.answer() == "mock answer",
          "RAG independent query does not inherit stale cancellation");
    rac_proto_buffer_free(&out);

    rac_proto_buffer_init(&out);
    CHECK(rac_rag_clear_proto(session, &out) == RAC_SUCCESS, "RAG clear succeeds");
    rac_proto_buffer_free(&out);

    rac_proto_buffer_init(&out);
    CHECK(rac_rag_ingest_proto(session, document_bytes.data(), document_bytes.size(), &out) ==
              RAC_SUCCESS,
          "RAG destroy-race corpus re-ingests after clear");
    rac_proto_buffer_free(&out);

    // Destroy removes admission before cancellation and retains the backend
    // until a concurrently admitted query/cancel pair drains. Block the first
    // provider cancel while it owns RAGBackend's request-state mutex, then
    // destroy from another thread. This deterministically exercises all three
    // shared owners and verifies that stale-handle operations fail closed.
    const int destroys_before_race = g_dummy_llm_destroy_count.load(std::memory_order_acquire);
    g_dummy_llm_stream_started.store(false, std::memory_order_release);
    g_dummy_llm_block_stream.store(true, std::memory_order_release);
    g_dummy_llm_cancel_started.store(false, std::memory_order_release);
    g_dummy_llm_cancel_release.store(false, std::memory_order_release);
    g_dummy_llm_block_cancel.store(true, std::memory_order_release);

    std::atomic<rac_result_t> destroy_race_query_rc{RAC_SUCCESS};
    std::thread destroy_race_query([&] {
        rac_proto_buffer_t query_out;
        rac_proto_buffer_init(&query_out);
        destroy_race_query_rc.store(
            rac_rag_query_proto(session, query_bytes.data(), query_bytes.size(), &query_out),
            std::memory_order_release);
        rac_proto_buffer_free(&query_out);
    });
    for (int i = 0; i < 1000 && !g_dummy_llm_stream_started.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(g_dummy_llm_stream_started.load(std::memory_order_acquire),
          "RAG destroy-race query reaches blocking generation");

    std::atomic<rac_result_t> destroy_race_cancel_rc{RAC_ERROR_INTERNAL};
    std::thread destroy_race_cancel([&] {
        destroy_race_cancel_rc.store(rac_rag_cancel_proto(session), std::memory_order_release);
    });
    for (int i = 0; i < 1000 && !g_dummy_llm_cancel_started.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(g_dummy_llm_cancel_started.load(std::memory_order_acquire),
          "RAG destroy-race cancel enters the provider");

    std::atomic<bool> destroy_race_returned{false};
    std::thread destroy_race_destroy([&] {
        rac_rag_session_destroy_proto(session);
        destroy_race_returned.store(true, std::memory_order_release);
    });

    bool admission_closed = false;
    for (int i = 0; i < 1000 && !admission_closed; ++i) {
        rac_proto_buffer_t stale_stats;
        rac_proto_buffer_init(&stale_stats);
        const rac_result_t stale_rc = rac_rag_stats_proto(session, &stale_stats);
        admission_closed = stale_rc == RAC_ERROR_COMPONENT_NOT_READY;
        rac_proto_buffer_free(&stale_stats);
        if (!admission_closed) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    CHECK(admission_closed, "RAG destroy closes stale-handle admission before drain");
    CHECK(!destroy_race_returned.load(std::memory_order_acquire),
          "RAG backend remains alive while admitted cancel is blocked");
    CHECK(g_dummy_llm_destroy_count.load(std::memory_order_acquire) == destroys_before_race,
          "RAG destroy defers service release until shared owners drain");

    g_dummy_llm_cancel_release.store(true, std::memory_order_release);
    destroy_race_cancel.join();
    destroy_race_query.join();
    destroy_race_destroy.join();
    CHECK(destroy_race_cancel_rc.load(std::memory_order_acquire) == RAC_SUCCESS,
          "RAG admitted cancel completes safely across destroy");
    CHECK(destroy_race_query_rc.load(std::memory_order_acquire) == RAC_ERROR_CANCELLED,
          "RAG admitted query returns cancelled across destroy");
    CHECK(destroy_race_returned.load(std::memory_order_acquire),
          "RAG destroy returns after cancellation pulse completes");
    CHECK(g_dummy_llm_destroy_count.load(std::memory_order_acquire) == destroys_before_race + 1,
          "RAG services release exactly once after shared owners drain");
    CHECK(rac_rag_cancel_proto(session) == RAC_ERROR_COMPONENT_NOT_READY,
          "RAG stale handle cannot cancel a destroyed session");

    g_dummy_llm_block_cancel.store(false, std::memory_order_release);
    g_dummy_llm_block_stream.store(false, std::memory_order_release);
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("llamacpp");
    return 0;
}

#if defined(RAC_TEST_HAVE_SOLUTIONS)
class RetrieveCaptureNode final : public rac::solutions::OperatorNode {
   public:
    RetrieveCaptureNode(std::string name, std::shared_ptr<std::string> last)
        : PipelineNode(std::move(name)), last_(std::move(last)) {}

   protected:
    void process(rac::solutions::Item item, OutputEdge& /*out*/) override {
        *last_ = item.text();
    }

   private:
    std::shared_ptr<std::string> last_;
};

// Runs query -> retrieve -> capture once against `session` and returns what
// the retrieve operator emitted (empty when it failed).
std::string run_retrieve_operator(rac_handle_t session, const std::string& query) {
    auto captured = std::make_shared<std::string>();
    auto& registry = rac::solutions::OperatorRegistry::instance();
    rac::solutions::OperatorPortSchema capture_ports;
    capture_ports.input_ports = {"in"};
    capture_ports.input_port_types.emplace("in", rac::solutions::kPayloadTextUtf8);
    registry.unregister_factory("test_retrieve_capture");
    registry.register_factory(
        "test_retrieve_capture",
        [captured](const runanywhere::v1::OperatorSpec& spec) {
            return std::make_shared<RetrieveCaptureNode>(spec.name(), captured);
        },
        capture_ports);

    runanywhere::v1::PipelineSpec spec;
    spec.set_name("retrieve_operator");
    auto* src = spec.add_operators();
    src->set_name("query");
    src->set_type("source");
    auto* retrieve = spec.add_operators();
    retrieve->set_name("retrieve");
    retrieve->set_type("retrieve");
    (*retrieve->mutable_params())["k"] = "2";
    auto* sink = spec.add_operators();
    sink->set_name("capture");
    sink->set_type("test_retrieve_capture");
    auto* e1 = spec.add_edges();
    e1->set_from("query.out");
    e1->set_to("retrieve.in");
    auto* e2 = spec.add_edges();
    e2->set_from("retrieve.results");
    e2->set_to("capture.in");

    rac::solutions::SolutionRunner runner(spec);
    CHECK(runner.attach_rag_session(session) == RAC_SUCCESS, "retrieve operator session attaches");
    CHECK(runner.start() == RAC_SUCCESS, "retrieve operator pipeline starts");
    CHECK(runner.feed(rac::solutions::Item::text(query)) == RAC_SUCCESS,
          "retrieve operator takes the query");
    runner.close_input();
    runner.wait();
    if (captured->empty()) {
        const char* details = rac_error_get_details();
        std::fprintf(stderr, "  retrieve operator error: %s\n", details ? details : "(none)");
    }
    registry.unregister_factory("test_retrieve_capture");
    return *captured;
}

int test_retrieve_operator_searches_without_generating() {
    g_dummy_embedding_output_dimension = 3;
    g_dummy_embedding_reported_dimension = 0;

    rac_embeddings_service_ops_t embedding_ops = make_embedding_ops();
    rac_llm_service_ops_t llm_ops = make_llm_ops(/*supports_lora=*/true);
    rac_engine_vtable_t onnx = make_vtable("onnx", nullptr, &embedding_ops, nullptr);
    rac_engine_vtable_t llamacpp = make_vtable("llamacpp", &llm_ops, nullptr, nullptr);
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&onnx) == RAC_SUCCESS, "retrieve-op embeddings plugin registers");
    CHECK(rac_plugin_register(&llamacpp) == RAC_SUCCESS, "retrieve-op LLM plugin registers");

    auto root = temp_root("rag-retrieve-op");
    auto embedding_path = root / "mock-embeddings.onnx";
    auto llm_path = root / "mock-llm.gguf";
    write_file(embedding_path, "ONNXembed");
    write_file(llm_path, "GGUFllm");
    std::string embedding_path_str = embedding_path.string();
    std::string llm_path_str = llm_path.string();

    rac_model_info_t embedding_model{};
    embedding_model.id = const_cast<char*>("rag.embedding.retrieve-op");
    embedding_model.name = const_cast<char*>("RAG Retrieve Operator Embedding");
    embedding_model.category = RAC_MODEL_CATEGORY_EMBEDDING;
    embedding_model.format = RAC_MODEL_FORMAT_ONNX;
    embedding_model.framework = RAC_FRAMEWORK_ONNX;
    embedding_model.local_path = const_cast<char*>(embedding_path_str.c_str());
    CHECK(rac_register_model(&embedding_model) == RAC_SUCCESS,
          "retrieve-op embedding model registers");

    rac_model_info_t llm_model{};
    llm_model.id = const_cast<char*>("rag.llm.retrieve-op");
    llm_model.name = const_cast<char*>("RAG Retrieve Operator LLM");
    llm_model.category = RAC_MODEL_CATEGORY_LANGUAGE;
    llm_model.format = RAC_MODEL_FORMAT_GGUF;
    llm_model.framework = RAC_FRAMEWORK_LLAMACPP;
    llm_model.local_path = const_cast<char*>(llm_path_str.c_str());
    CHECK(rac_register_model(&llm_model) == RAC_SUCCESS, "retrieve-op LLM model registers");

    auto& registry = rac::solutions::OperatorRegistry::instance();
    (void)rac::solutions::register_engine_backed_operators(registry);

    const std::string query_text = "retrieval for the solutions pipeline";
    const auto ingest = [](rac_handle_t session, const char* id, const char* text) {
        runanywhere::v1::RAGDocument doc;
        doc.set_id(id);
        doc.set_text(text);
        std::vector<uint8_t> bytes;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const bool ok = serialize(doc, &bytes) &&
                        rac_rag_ingest_proto(session, bytes.data(), bytes.size(), &out) ==
                            RAC_SUCCESS;
        rac_proto_buffer_free(&out);
        return ok;
    };
    const char* alpha = "Alpha passage about retrieval for the solutions pipeline.";
    const char* beta = "Beta passage about retrieval for the solutions pipeline.";

    // Session with an LLM and a context budget (20 tokens, about 80 characters)
    // that holds one passage but not two. The session top_k is 1, so the
    // tight-budget and embed-only runs below, which copy this config, get both
    // passages back only if the operator passes its k=2 through.
    runanywhere::v1::RAGConfiguration full_config;
    full_config.set_embedding_model_id("rag.embedding.retrieve-op");
    full_config.set_llm_model_id("rag.llm.retrieve-op");
    full_config.set_embedding_dimension(3);
    full_config.set_top_k(1);
    full_config.set_score_threshold(0.0f);
    full_config.set_chunk_size(256);
    full_config.set_chunk_overlap(0);
    full_config.set_max_context_tokens(20);
    std::vector<uint8_t> full_bytes;
    CHECK(serialize(full_config, &full_bytes), "retrieve-op RAGConfiguration serializes");
    rac_handle_t full_session = nullptr;
    CHECK(rac_rag_session_create_proto(full_bytes.data(), full_bytes.size(), &full_session) ==
                  RAC_SUCCESS &&
              full_session != nullptr,
          "retrieve-op RAG session creates");
    CHECK(ingest(full_session, "docs/alpha", alpha) && ingest(full_session, "docs/beta", beta),
          "retrieve-op session ingests both passages");

    runanywhere::v1::RAGQueryOptions query;
    query.set_query(query_text);
    query.mutable_retrieval()->set_top_k(2);
    std::vector<uint8_t> query_bytes;
    CHECK(serialize(query, &query_bytes), "retrieve-op RAGQueryOptions serializes");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    runanywhere::v1::RAGResult query_result;
    CHECK(rac_rag_query_proto(full_session, query_bytes.data(), query_bytes.size(), &out) ==
                  RAC_SUCCESS &&
              parse_buffer(out, &query_result),
          "retrieve-op reference query succeeds");
    rac_proto_buffer_free(&out);
    CHECK(query_result.retrieved_chunks_size() == 2 && !query_result.context_used().empty() &&
              query_result.context_used().find('\n') == std::string::npos,
          "the reference query's context holds one of its two passages");

    g_dummy_llm_last_max_tokens = -1;
    g_dummy_llm_generate_calls = 0;
    const std::string full_context = run_retrieve_operator(full_session, query_text);
    CHECK(full_context == query_result.context_used(),
          "retrieve emits the context a query builds, within its budget");
    CHECK(g_dummy_llm_last_max_tokens == -1 && g_dummy_llm_generate_calls == 0,
          "retrieve does not generate an answer");
    rac_rag_session_destroy_proto(full_session);

    // A 5-token budget (about 20 characters) is under either passage, so a
    // query's context is empty and the operator joins every passage instead.
    runanywhere::v1::RAGConfiguration tight_config = full_config;
    tight_config.set_max_context_tokens(5);
    std::vector<uint8_t> tight_bytes;
    CHECK(serialize(tight_config, &tight_bytes), "retrieve-op tight RAGConfiguration serializes");
    rac_handle_t tight_session = nullptr;
    CHECK(rac_rag_session_create_proto(tight_bytes.data(), tight_bytes.size(), &tight_session) ==
                  RAC_SUCCESS &&
              tight_session != nullptr,
          "retrieve-op tight-budget RAG session creates");
    CHECK(ingest(tight_session, "docs/alpha", alpha) && ingest(tight_session, "docs/beta", beta),
          "retrieve-op tight-budget session ingests both passages");
    rac_proto_buffer_init(&out);
    runanywhere::v1::RAGResult tight_result;
    CHECK(rac_rag_query_proto(tight_session, query_bytes.data(), query_bytes.size(), &out) ==
                  RAC_SUCCESS &&
              parse_buffer(out, &tight_result) && tight_result.retrieved_chunks_size() == 2 &&
              tight_result.context_used().empty(),
          "the tight-budget reference query has no context");
    rac_proto_buffer_free(&out);
    g_dummy_llm_last_max_tokens = -1;
    g_dummy_llm_generate_calls = 0;
    const std::string tight_context = run_retrieve_operator(tight_session, query_text);
    CHECK(tight_result.retrieved_chunks_size() == 2 &&
              tight_context == tight_result.retrieved_chunks(0).text() + "\n" +
                                   tight_result.retrieved_chunks(1).text(),
          "retrieve joins every passage when the first is over the budget");
    CHECK(g_dummy_llm_last_max_tokens == -1 && g_dummy_llm_generate_calls == 0,
          "tight-budget retrieve does not generate an answer");
    rac_rag_session_destroy_proto(tight_session);

    // Embed-only session: nothing to generate with, so retrieval has to work
    // on its own.
    runanywhere::v1::RAGConfiguration embed_only_config = full_config;
    embed_only_config.clear_llm_model_id();
    embed_only_config.clear_max_context_tokens();
    std::vector<uint8_t> embed_only_bytes;
    CHECK(serialize(embed_only_config, &embed_only_bytes),
          "retrieve-op embed-only RAGConfiguration serializes");
    rac_handle_t embed_session = nullptr;
    CHECK(rac_rag_session_create_proto(embed_only_bytes.data(), embed_only_bytes.size(),
                                       &embed_session) == RAC_SUCCESS &&
              embed_session != nullptr,
          "retrieve-op embed-only RAG session creates");
    CHECK(ingest(embed_session, "docs/alpha", alpha) && ingest(embed_session, "docs/beta", beta),
          "retrieve-op embed-only session ingests both passages");

    runanywhere::v1::RAGSearchRequest search;
    search.set_query(query_text);
    search.mutable_retrieval()->set_top_k(2);
    std::vector<uint8_t> search_bytes;
    CHECK(serialize(search, &search_bytes), "retrieve-op RAGSearchRequest serializes");
    rac_proto_buffer_init(&out);
    runanywhere::v1::RAGSearchResponse search_result;
    CHECK(rac_rag_search_proto(embed_session, search_bytes.data(), search_bytes.size(), &out) ==
                  RAC_SUCCESS &&
              parse_buffer(out, &search_result) && search_result.chunks_size() == 2,
          "retrieve-op reference search returns both passages");
    rac_proto_buffer_free(&out);

    const std::string embed_context = run_retrieve_operator(embed_session, query_text);
    CHECK(search_result.chunks_size() == 2 &&
              embed_context ==
                  search_result.chunks(0).text() + "\n\n" + search_result.chunks(1).text(),
          "retrieve works on an embed-only session and joins passages with a blank line");
    rac_rag_session_destroy_proto(embed_session);

    registry.unregister_factory("retrieve");
    rac::solutions::register_builtin_operators(registry);
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("llamacpp");
    return 0;
}
#endif  // RAC_TEST_HAVE_SOLUTIONS

// Providers such as QHexRT cannot report their output dimension until the
// first inference. An unset RAGConfiguration.embedding_dimension must bind the
// vector index to that real output, regardless of whether it is the common
// 384-d path or a 768-d encoder such as EmbeddingGemma.
int test_rag_auto_embedding_dimension(size_t output_dimension, size_t reported_dimension,
                                      const char* suffix) {
    g_dummy_embedding_output_dimension = output_dimension;
    g_dummy_embedding_reported_dimension = reported_dimension;

    rac_embeddings_service_ops_t embedding_ops = make_embedding_ops();
    rac_engine_vtable_t onnx = make_vtable("onnx", nullptr, &embedding_ops, nullptr);
    (void)rac_plugin_unregister("onnx");
    CHECK(rac_plugin_register(&onnx) == RAC_SUCCESS,
          (std::string("RAG auto-dimension plugin registers (") + suffix + ")").c_str());

    const std::string root_name = std::string("rag-auto-") + suffix;
    auto root = temp_root(root_name.c_str());
    auto embedding_path = root / "mock-embeddings.onnx";
    write_file(embedding_path, "ONNXembed");

    const std::string model_id = std::string("rag.embedding.auto.") + suffix;
    const std::string model_name = std::string("RAG Auto Embedding ") + suffix;
    std::string embedding_path_str = embedding_path.string();
    rac_model_info_t embedding_model{};
    embedding_model.id = const_cast<char*>(model_id.c_str());
    embedding_model.name = const_cast<char*>(model_name.c_str());
    embedding_model.category = RAC_MODEL_CATEGORY_EMBEDDING;
    embedding_model.format = RAC_MODEL_FORMAT_ONNX;
    embedding_model.framework = RAC_FRAMEWORK_ONNX;
    embedding_model.local_path = const_cast<char*>(embedding_path_str.c_str());
    CHECK(rac_register_model(&embedding_model) == RAC_SUCCESS,
          (std::string("RAG auto-dimension model registers (") + suffix + ")").c_str());

    runanywhere::v1::RAGConfiguration config;
    config.set_embedding_model_id(model_id);
    config.set_top_k(1);
    config.set_score_threshold(0.0f);
    config.set_chunk_size(256);
    config.set_chunk_overlap(0);
    CHECK(!config.has_embedding_dimension(),
          (std::string("RAG dimension remains unset (") + suffix + ")").c_str());
    std::vector<uint8_t> config_bytes;
    CHECK(serialize(config, &config_bytes),
          (std::string("auto-dimension RAGConfiguration serializes (") + suffix + ")").c_str());

    rac_handle_t session = nullptr;
    const rac_result_t create_rc =
        rac_rag_session_create_proto(config_bytes.data(), config_bytes.size(), &session);
    CHECK(create_rc == RAC_SUCCESS && session != nullptr,
          (std::string("auto-dimension RAG session creates (") + suffix + ")").c_str());
    if (create_rc != RAC_SUCCESS || !session) {
        (void)rac_plugin_unregister("onnx");
        return 0;
    }

    runanywhere::v1::RAGDocument document;
    document.set_id(std::string("doc-") + suffix);
    document.set_text("The selected embedding provider determines this RAG index dimension.");
    std::vector<uint8_t> document_bytes;
    CHECK(serialize(document, &document_bytes),
          (std::string("auto-dimension RAGDocument serializes (") + suffix + ")").c_str());

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t ingest_rc =
        rac_rag_ingest_proto(session, document_bytes.data(), document_bytes.size(), &out);
    runanywhere::v1::RAGStatistics stats;
    CHECK(ingest_rc == RAC_SUCCESS && parse_buffer(out, &stats),
          (std::string("RAG ingest accepts actual embedding dimension (") + suffix + ")").c_str());
    CHECK(stats.indexed_chunks() >= 1,
          (std::string("RAG indexes auto-dimension vector (") + suffix + ")").c_str());
    rac_proto_buffer_free(&out);

    rac_rag_session_destroy_proto(session);
    (void)rac_plugin_unregister("onnx");
    return 0;
}

int test_rag_reported_embedding_dimension_mismatch_fails() {
    g_dummy_embedding_output_dimension = 768;
    g_dummy_embedding_reported_dimension = 768;

    rac_embeddings_service_ops_t embedding_ops = make_embedding_ops();
    rac_engine_vtable_t onnx = make_vtable("onnx", nullptr, &embedding_ops, nullptr);
    (void)rac_plugin_unregister("onnx");
    CHECK(rac_plugin_register(&onnx) == RAC_SUCCESS, "RAG mismatch embeddings plugin registers");

    auto root = temp_root("rag-dimension-mismatch");
    auto embedding_path = root / "mock-embeddings.onnx";
    write_file(embedding_path, "ONNXembed");
    std::string embedding_path_str = embedding_path.string();
    rac_model_info_t embedding_model{};
    embedding_model.id = const_cast<char*>("rag.embedding.dimension-mismatch");
    embedding_model.name = const_cast<char*>("RAG Dimension Mismatch");
    embedding_model.category = RAC_MODEL_CATEGORY_EMBEDDING;
    embedding_model.format = RAC_MODEL_FORMAT_ONNX;
    embedding_model.framework = RAC_FRAMEWORK_ONNX;
    embedding_model.local_path = const_cast<char*>(embedding_path_str.c_str());
    CHECK(rac_register_model(&embedding_model) == RAC_SUCCESS,
          "RAG mismatch embedding model registers");

    runanywhere::v1::RAGConfiguration config;
    config.set_embedding_model_id("rag.embedding.dimension-mismatch");
    config.set_embedding_dimension(384);
    std::vector<uint8_t> bytes;
    CHECK(serialize(config, &bytes), "mismatched RAGConfiguration serializes");

    rac_handle_t session = nullptr;
    const rac_result_t rc = rac_rag_session_create_proto(bytes.data(), bytes.size(), &session);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT,
          "reported embedding dimension mismatch returns INVALID_ARGUMENT");
    CHECK(session == nullptr, "dimension mismatch does not create a RAG session");

    (void)rac_plugin_unregister("onnx");
    return 0;
}

// RAGConfiguration.embedding_model_id that references an unknown model
// must fail with RAC_ERROR_MODEL_NOT_FOUND (commons resolves ids through the
// global registry; unknown ids must not silently fall through).
int test_rag_unknown_embedding_model_id_fails() {
    runanywhere::v1::RAGConfiguration config;
    config.set_embedding_model_id("rag.embedding.does-not-exist");
    config.set_embedding_dimension(3);
    config.set_top_k(1);
    config.set_chunk_size(64);
    config.set_chunk_overlap(0);
    std::vector<uint8_t> bytes;
    CHECK(serialize(config, &bytes), "unknown-id RAGConfiguration serializes");

    rac_handle_t session = nullptr;
    rac_result_t rc = rac_rag_session_create_proto(bytes.data(), bytes.size(), &session);
    CHECK(rc == RAC_ERROR_MODEL_NOT_FOUND,
          "RAG session create with unknown embedding id returns RAC_ERROR_MODEL_NOT_FOUND");
    CHECK(session == nullptr, "session handle is null on model-not-found failure");
    return 0;
}

// RAGConfiguration.embedding_model_id is required. Omitting it must
// fail with RAC_ERROR_INVALID_ARGUMENT (before any registry lookup).
int test_rag_missing_embedding_model_id_fails() {
    runanywhere::v1::RAGConfiguration config;
    config.set_embedding_dimension(3);
    config.set_top_k(1);
    std::vector<uint8_t> bytes;
    CHECK(serialize(config, &bytes), "empty-id RAGConfiguration serializes");

    rac_handle_t session = nullptr;
    rac_result_t rc = rac_rag_session_create_proto(bytes.data(), bytes.size(), &session);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT,
          "RAG session create without embedding_model_id returns INVALID_ARGUMENT");
    CHECK(session == nullptr, "session handle is null on missing-id failure");
    return 0;
}

int test_rag_dedup_reservation_lifecycle() {
    g_dummy_embedding_output_dimension = 3;
    g_dummy_embedding_reported_dimension = 0;

    rac_embeddings_service_ops_t embedding_ops = make_embedding_ops();
    rac_engine_vtable_t onnx = make_vtable("onnx", nullptr, &embedding_ops, nullptr);
    (void)rac_plugin_unregister("onnx");
    CHECK(rac_plugin_register(&onnx) == RAC_SUCCESS,
          "register onnx plugin for dedup reservation lifecycle test");

    auto root = temp_root("rag-dedup-reservation");
    auto embedding_path = root / "mock-embeddings.onnx";
    write_file(embedding_path, "ONNXembed");
    std::string embedding_path_str = embedding_path.string();

    rac_model_info_t embedding_model{};
    embedding_model.id = const_cast<char*>("rag.embedding.dedup-reservation");
    embedding_model.name = const_cast<char*>("RAG Dedup Reservation Embedding");
    embedding_model.category = RAC_MODEL_CATEGORY_EMBEDDING;
    embedding_model.format = RAC_MODEL_FORMAT_ONNX;
    embedding_model.framework = RAC_FRAMEWORK_ONNX;
    embedding_model.local_path = const_cast<char*>(embedding_path_str.c_str());
    CHECK(rac_register_model(&embedding_model) == RAC_SUCCESS,
          "RAG dedup reservation embedding model registers");

    runanywhere::v1::RAGConfiguration config;
    config.set_embedding_model_id("rag.embedding.dedup-reservation");
    config.set_embedding_dimension(3);
    config.set_top_k(4);
    config.set_score_threshold(0.0f);
    config.set_chunk_size(256);
    config.set_chunk_overlap(0);
    std::vector<uint8_t> config_bytes;
    CHECK(serialize(config, &config_bytes), "dedup reservation RAGConfiguration serializes");

    rac_handle_t session = nullptr;
    CHECK(rac_rag_session_create_proto(config_bytes.data(), config_bytes.size(), &session) ==
                  RAC_SUCCESS &&
              session != nullptr,
          "dedup reservation RAG session creates");

    auto ingest_doc = [&](const std::string& id, const std::string& text,
                          runanywhere::v1::RAGStatistics* out_stats) -> rac_result_t {
        runanywhere::v1::RAGDocument doc;
        doc.set_id(id);
        doc.set_text(text);
        std::vector<uint8_t> doc_bytes;
        serialize(doc, &doc_bytes);
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_rag_ingest_proto(session, doc_bytes.data(), doc_bytes.size(), &out);
        if (rc == RAC_SUCCESS && out_stats != nullptr) {
            parse_buffer(out, out_stats);
        }
        rac_proto_buffer_free(&out);
        return rc;
    };

    // Case 1: Matching ingest waits on a pending first ingest, does not report
    // premature success when the first fails, and retries to index the text.
    const std::string retry_text = "Retryable document for pending reservation test.";
    g_dummy_embeddings_started.store(false, std::memory_order_release);
    g_dummy_embeddings_release.store(false, std::memory_order_release);
    g_dummy_embeddings_block_batch.store(true, std::memory_order_release);
    g_dummy_embeddings_fail_count.store(2, std::memory_order_release);

    std::atomic<rac_result_t> first_rc{RAC_SUCCESS};
    std::thread first_ingest(
        [&] { first_rc.store(ingest_doc("retry-1", retry_text, nullptr), std::memory_order_release); });
    for (int i = 0; i < 1000 && !g_dummy_embeddings_started.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(g_dummy_embeddings_started.load(std::memory_order_acquire),
          "dedup reservation first ingest enters embedding");

    std::atomic<bool> second_done{false};
    std::atomic<rac_result_t> second_rc{RAC_ERROR_INTERNAL};
    runanywhere::v1::RAGStatistics second_stats;
    std::thread second_ingest([&] {
        second_rc.store(ingest_doc("retry-2", retry_text, &second_stats),
                        std::memory_order_release);
        second_done.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(!second_done.load(std::memory_order_acquire),
          "dedup reservation matching ingest waits while first is pending");

    g_dummy_embeddings_release.store(true, std::memory_order_release);
    first_ingest.join();
    second_ingest.join();
    g_dummy_embeddings_fail_count.store(0, std::memory_order_release);
    g_dummy_embeddings_block_batch.store(false, std::memory_order_release);

    CHECK(first_rc.load(std::memory_order_acquire) != RAC_SUCCESS,
          "dedup reservation first ingest fails as injected");
    CHECK(second_rc.load(std::memory_order_acquire) == RAC_SUCCESS,
          "dedup reservation waiting ingest retries and succeeds");
    CHECK(second_stats.indexed_chunks() > 0,
          "dedup reservation retried ingest actually indexes chunks");

    // Case 2: Exception during embedding releases the pending reservation so a
    // subsequent ingest of the same text succeeds instead of being skipped.
    const std::string throw_text = "Document that triggers an embedding exception once.";
    const int64_t chunks_before_throw = second_stats.indexed_chunks();
    g_dummy_embeddings_throw_once.store(true, std::memory_order_release);
    CHECK(ingest_doc("throw-1", throw_text, nullptr) == RAC_ERROR_PROCESSING_FAILED,
          "dedup reservation surfaces embedding exception");
    runanywhere::v1::RAGStatistics after_throw_retry;
    CHECK(ingest_doc("throw-2", throw_text, &after_throw_retry) == RAC_SUCCESS,
          "dedup reservation retry after exception succeeds");
    CHECK(after_throw_retry.indexed_chunks() > chunks_before_throw,
          "dedup reservation retry after exception indexes chunks");

    // Case 3: An ingest started before clear() cannot commit stale chunks or
    // remove a newer reservation created for the same content hash after clear().
    const std::string clear_text = "Document cleared while first ingest is in flight.";
    g_dummy_embeddings_started.store(false, std::memory_order_release);
    g_dummy_embeddings_release.store(false, std::memory_order_release);
    g_dummy_embeddings_block_batch.store(true, std::memory_order_release);

    std::atomic<rac_result_t> stale_rc{RAC_SUCCESS};
    std::thread stale_ingest([&] {
        stale_rc.store(ingest_doc("stale-1", clear_text, nullptr), std::memory_order_release);
    });
    for (int i = 0; i < 1000 && !g_dummy_embeddings_started.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(g_dummy_embeddings_started.load(std::memory_order_acquire),
          "dedup reservation pre-clear ingest enters embedding");

    rac_proto_buffer_t clear_out;
    rac_proto_buffer_init(&clear_out);
    CHECK(rac_rag_clear_proto(session, &clear_out) == RAC_SUCCESS,
          "dedup reservation clear succeeds while ingest is pending");
    rac_proto_buffer_free(&clear_out);

    runanywhere::v1::RAGStatistics post_clear_stats;
    CHECK(ingest_doc("fresh-2", clear_text, &post_clear_stats) == RAC_SUCCESS &&
              post_clear_stats.indexed_chunks() > 0,
          "dedup reservation post-clear ingest commits new entry");

    g_dummy_embeddings_release.store(true, std::memory_order_release);
    stale_ingest.join();
    g_dummy_embeddings_block_batch.store(false, std::memory_order_release);

    CHECK(stale_rc.load(std::memory_order_acquire) != RAC_SUCCESS,
          "dedup reservation pre-clear ingest aborts without committing stale chunks");

    runanywhere::v1::RAGStatistics dedup_after_stale;
    CHECK(ingest_doc("fresh-3", clear_text, &dedup_after_stale) == RAC_SUCCESS &&
              dedup_after_stale.indexed_chunks() == post_clear_stats.indexed_chunks(),
          "dedup reservation pre-clear abort preserves post-clear committed entry");

    rac_rag_session_destroy_proto(session);
    (void)rac_plugin_unregister("onnx");
    return 0;
}

int test_rag_dedup_preserves_document_scopes() {
    g_dummy_embedding_output_dimension = 3;
    g_dummy_embedding_reported_dimension = 0;

    rac_embeddings_service_ops_t embedding_ops = make_embedding_ops();
    rac_engine_vtable_t onnx = make_vtable("onnx", nullptr, &embedding_ops, nullptr);
    (void)rac_plugin_unregister("onnx");
    CHECK(rac_plugin_register(&onnx) == RAC_SUCCESS, "register onnx plugin for dedup scope test");

    auto root = temp_root("rag-dedup-scope");
    auto embedding_path = root / "mock-embeddings.onnx";
    write_file(embedding_path, "ONNXembed");
    std::string embedding_path_str = embedding_path.string();

    rac_model_info_t embedding_model{};
    embedding_model.id = const_cast<char*>("rag.embedding.dedup");
    embedding_model.name = const_cast<char*>("RAG Dedup Embedding");
    embedding_model.category = RAC_MODEL_CATEGORY_EMBEDDING;
    embedding_model.format = RAC_MODEL_FORMAT_ONNX;
    embedding_model.framework = RAC_FRAMEWORK_ONNX;
    embedding_model.local_path = const_cast<char*>(embedding_path_str.c_str());
    CHECK(rac_register_model(&embedding_model) == RAC_SUCCESS,
          "RAG dedup embedding model registers");

    runanywhere::v1::RAGConfiguration config;
    config.set_embedding_model_id("rag.embedding.dedup");
    config.set_embedding_dimension(3);
    config.set_top_k(4);
    config.set_score_threshold(0.0f);
    config.set_chunk_size(256);
    config.set_chunk_overlap(0);
    std::vector<uint8_t> config_bytes;
    CHECK(serialize(config, &config_bytes), "dedup scope RAGConfiguration serializes");

    rac_handle_t session = nullptr;
    CHECK(rac_rag_session_create_proto(config_bytes.data(), config_bytes.size(), &session) ==
                  RAC_SUCCESS &&
              session != nullptr,
          "dedup scope RAG session creates");

    const std::string shared_text = "Shared passage about content-addressed deduplication.";

    auto ingest_doc = [&](const std::string& id, const std::string& text,
                          const std::string& label, runanywhere::v1::RAGStatistics* out_stats) {
        runanywhere::v1::RAGDocument doc;
        doc.set_id(id);
        doc.set_text(text);
        (*doc.mutable_metadata())["label"] = label;
        std::vector<uint8_t> doc_bytes;
        CHECK(serialize(doc, &doc_bytes), "dedup scope doc serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_rag_ingest_proto(session, doc_bytes.data(), doc_bytes.size(), &out);
        CHECK(rc == RAC_SUCCESS && parse_buffer(out, out_stats), "dedup scope ingest succeeds");
        rac_proto_buffer_free(&out);
    };

    const bool prev_capture_rag_text = g_dummy_capture_rag_text.load(std::memory_order_acquire);
    g_dummy_capture_rag_text.store(true, std::memory_order_release);

    g_dummy_embeddings_last_texts.clear();
    runanywhere::v1::RAGStatistics stats_first;
    ingest_doc("scope-a/doc-1", shared_text, "first", &stats_first);
    CHECK(stats_first.indexed_chunks() > 0, "dedup scope first ingest indexes chunks");
    CHECK(!g_dummy_embeddings_last_texts.empty(), "dedup scope first ingest embeds text");

    // Same normalized content under a distinct caller-owned document ID must
    // reuse existing embeddings while becoming retrievable under its own scope.
    g_dummy_embeddings_last_texts.clear();
    runanywhere::v1::RAGStatistics stats_second;
    ingest_doc("scope-b/doc-2", "  " + shared_text + "  ", "second", &stats_second);
    CHECK(stats_second.indexed_chunks() == stats_first.indexed_chunks(),
          "dedup scope second ingest adds no duplicate chunks");
    CHECK(g_dummy_embeddings_last_texts.empty(), "dedup scope second ingest does not re-embed");

    g_dummy_capture_rag_text.store(prev_capture_rag_text, std::memory_order_release);

    auto search_scoped = [&](const std::string& prefix,
                             runanywhere::v1::RAGSearchResponse* out_resp) {
        runanywhere::v1::RAGSearchRequest req;
        req.set_query("content-addressed deduplication");
        req.mutable_retrieval()->set_top_k(4);
        req.mutable_retrieval()->set_score_threshold(0.0f);
        req.mutable_retrieval()->set_scope_prefix(prefix);
        std::vector<uint8_t> req_bytes;
        CHECK(serialize(req, &req_bytes), "dedup scope search request serializes");
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_rag_search_proto(session, req_bytes.data(), req_bytes.size(), &out);
        CHECK(rc == RAC_SUCCESS && parse_buffer(out, out_resp),
              "dedup scope search returns response");
        rac_proto_buffer_free(&out);
    };

    runanywhere::v1::RAGSearchResponse resp_a;
    search_scoped("scope-a/", &resp_a);
    CHECK(resp_a.chunks_size() == 1 &&
              resp_a.chunks(0).text().find("content-addressed") != std::string::npos,
          "dedup scope search finds shared chunk under first document scope");

    runanywhere::v1::RAGSearchResponse resp_b;
    search_scoped("scope-b/", &resp_b);
    CHECK(resp_b.chunks_size() == 1 &&
              resp_b.chunks(0).text().find("content-addressed") != std::string::npos,
          "dedup scope search finds shared chunk under second document scope");
    CHECK(resp_b.chunks_size() == 1 && resp_b.chunks(0).source_document() == "scope-b/doc-2",
          "dedup scope search reports second document_id for alias scope");
    CHECK(resp_b.chunks_size() == 1 && resp_b.chunks(0).metadata().count("label") > 0 &&
              resp_b.chunks(0).metadata().at("label") == "second",
          "dedup scope search overlays second document metadata for alias scope");

    runanywhere::v1::RAGSearchResponse resp_c;
    search_scoped("scope-c/", &resp_c);
    CHECK(resp_c.chunks_size() == 0, "dedup scope search excludes unrelated scope prefix");

    rac_rag_session_destroy_proto(session);
    (void)rac_plugin_unregister("onnx");
    return 0;
}

// Retrieval-only rag.search must return chunks without invoking the session LLM,
// support embed-only sessions, honor top_k / threshold / scope, and surface
// structured errors for empty indexes and multi-query without an LLM.
int test_rag_nul_byte_sanitization() {
    g_dummy_embedding_output_dimension = 3;
    g_dummy_embedding_reported_dimension = 0;

    rac_embeddings_service_ops_t embedding_ops = make_embedding_ops();
    rac_llm_service_ops_t llm_ops = make_llm_ops(/*supports_lora=*/true);
    rac_engine_vtable_t onnx = make_vtable("onnx", nullptr, &embedding_ops, nullptr);
    rac_engine_vtable_t llamacpp = make_vtable("llamacpp", &llm_ops, nullptr, nullptr);
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&onnx) == RAC_SUCCESS, "RAG NUL test embeddings plugin registers");
    CHECK(rac_plugin_register(&llamacpp) == RAC_SUCCESS, "RAG NUL test LLM plugin registers");

    auto root = temp_root("rag-nul");
    auto embedding_path = root / "mock-embeddings.onnx";
    auto llm_path = root / "mock-llm.gguf";
    write_file(embedding_path, "ONNXembed");
    write_file(llm_path, "GGUFllm");
    std::string embedding_path_str = embedding_path.string();
    std::string llm_path_str = llm_path.string();

    rac_model_info_t embedding_model{};
    embedding_model.id = const_cast<char*>("rag.embedding.nul");
    embedding_model.name = const_cast<char*>("RAG NUL Test Embedding");
    embedding_model.category = RAC_MODEL_CATEGORY_EMBEDDING;
    embedding_model.format = RAC_MODEL_FORMAT_ONNX;
    embedding_model.framework = RAC_FRAMEWORK_ONNX;
    embedding_model.local_path = const_cast<char*>(embedding_path_str.c_str());
    CHECK(rac_register_model(&embedding_model) == RAC_SUCCESS,
          "RAG NUL test embedding model registers");

    rac_model_info_t llm_model{};
    llm_model.id = const_cast<char*>("rag.llm.nul");
    llm_model.name = const_cast<char*>("RAG NUL Test LLM");
    llm_model.category = RAC_MODEL_CATEGORY_LANGUAGE;
    llm_model.format = RAC_MODEL_FORMAT_GGUF;
    llm_model.framework = RAC_FRAMEWORK_LLAMACPP;
    llm_model.local_path = const_cast<char*>(llm_path_str.c_str());
    CHECK(rac_register_model(&llm_model) == RAC_SUCCESS, "RAG NUL test LLM model registers");

    runanywhere::v1::RAGConfiguration config;
    config.set_embedding_model_id("rag.embedding.nul");
    config.set_llm_model_id("rag.llm.nul");
    config.set_embedding_dimension(3);
    config.set_top_k(2);
    config.set_score_threshold(0.0f);
    config.set_chunk_size(256);
    config.set_chunk_overlap(0);
    config.set_rerank_results(true);
    std::vector<uint8_t> config_bytes;
    CHECK(serialize(config, &config_bytes), "RAG NUL test config serializes");

    rac_handle_t session = nullptr;
    CHECK(rac_rag_session_create_proto(config_bytes.data(), config_bytes.size(), &session) ==
                  RAC_SUCCESS &&
              session != nullptr,
          "RAG NUL test session creates");

    const std::string doc_with_nul = std::string("BeforeNulMarker") + '\0' + "AfterNulDocMarker";
    const std::string expected_doc = "BeforeNulMarker AfterNulDocMarker";

    g_dummy_embeddings_last_texts.clear();
    g_dummy_capture_rag_text.store(true, std::memory_order_release);
    rac_proto_buffer_t out;
    auto ingest_doc = [&](const char* id, const std::string& text) {
        runanywhere::v1::RAGDocument doc;
        doc.set_id(id);
        doc.set_text(text);
        std::vector<uint8_t> doc_bytes;
        if (!serialize(doc, &doc_bytes))
            return RAC_ERROR_INVALID_ARGUMENT;
        rac_proto_buffer_init(&out);
        const rac_result_t status =
            rac_rag_ingest_proto(session, doc_bytes.data(), doc_bytes.size(), &out);
        rac_proto_buffer_free(&out);
        return status;
    };

    CHECK(ingest_doc("nul-doc-1", doc_with_nul) == RAC_SUCCESS,
          "RAG ingest succeeds with embedded NUL byte");
    CHECK(ingest_doc("nul-doc-2", "Secondary passage for reranking.") == RAC_SUCCESS,
          "RAG ingest succeeds for second rerank passage");
    rac_sdk_event_clear_queue();

    bool embedded_doc_has_sanitized_text = false;
    for (const auto& text : g_dummy_embeddings_last_texts) {
        if (text.find(expected_doc) != std::string::npos) {
            embedded_doc_has_sanitized_text = true;
            break;
        }
    }
    CHECK(embedded_doc_has_sanitized_text,
          "embedded document preserves text after NUL with space replacement");

    const std::string query_with_nul = std::string("QueryBeforeNul") + '\0' + "QueryAfterNul";
    const std::string expected_query = "QueryBeforeNul QueryAfterNul";

    g_dummy_embeddings_last_texts.clear();
    g_dummy_llm_generate_last_prompt.clear();
    g_dummy_llm_stream_last_prompt.clear();
    g_dummy_llm_generate_calls = 0;

    runanywhere::v1::RAGQueryOptions query;
    query.set_query(query_with_nul);
    std::vector<uint8_t> query_bytes;
    CHECK(serialize(query, &query_bytes), "RAG NUL query serializes");
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_rag_query_proto(session, query_bytes.data(), query_bytes.size(), &out);
    runanywhere::v1::RAGResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "RAG query succeeds with embedded NUL byte");
    rac_proto_buffer_free(&out);
    rac_sdk_event_clear_queue();

    bool embedded_query_has_sanitized_text = false;
    for (const auto& text : g_dummy_embeddings_last_texts) {
        if (text.find(expected_query) != std::string::npos) {
            embedded_query_has_sanitized_text = true;
            break;
        }
    }
    CHECK(embedded_query_has_sanitized_text,
          "embedded query preserves text after NUL with space replacement");
    CHECK(g_dummy_llm_generate_calls >= 1, "reranker scorer runs for NUL test query");
    CHECK(g_dummy_llm_generate_last_prompt.find(expected_doc) != std::string::npos,
          "rerank prompt preserves document text after NUL");
    CHECK(g_dummy_llm_generate_last_prompt.find(expected_query) != std::string::npos,
          "rerank prompt preserves query text after NUL");
    CHECK(g_dummy_llm_stream_last_prompt.find(expected_doc) != std::string::npos,
          "answer prompt preserves document text after NUL");
    CHECK(g_dummy_llm_stream_last_prompt.find(expected_query) != std::string::npos,
          "answer prompt preserves query text after NUL");

    bool chunk_has_sanitized_text = false;
    for (int i = 0; i < result.retrieved_chunks_size(); ++i) {
        const std::string& text = result.retrieved_chunks(i).text();
        if (text.find(expected_doc) != std::string::npos && text.find('\0') == std::string::npos) {
            chunk_has_sanitized_text = true;
            break;
        }
    }
    CHECK(chunk_has_sanitized_text,
          "retrieved chunk preserves document text after NUL without NUL byte");

    const std::string search_with_nul = std::string("SearchBeforeNul") + '\0' + "SearchAfterNul";
    const std::string expected_search = "SearchBeforeNul SearchAfterNul";
    g_dummy_embeddings_last_texts.clear();
    g_dummy_llm_generate_last_prompt.clear();
    g_dummy_llm_generate_calls = 0;

    runanywhere::v1::RAGSearchRequest search_req;
    search_req.set_query(search_with_nul);
    std::vector<uint8_t> search_bytes;
    CHECK(serialize(search_req, &search_bytes), "RAG NUL search request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_rag_search_proto(session, search_bytes.data(), search_bytes.size(), &out);
    runanywhere::v1::RAGSearchResponse search_res;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &search_res),
          "RAG search succeeds with embedded NUL byte");
    rac_proto_buffer_free(&out);
    rac_sdk_event_clear_queue();

    bool embedded_search_has_sanitized_text = false;
    for (const auto& text : g_dummy_embeddings_last_texts) {
        if (text.find(expected_search) != std::string::npos) {
            embedded_search_has_sanitized_text = true;
            break;
        }
    }
    CHECK(embedded_search_has_sanitized_text,
          "embedded search query preserves text after NUL with space replacement");
    CHECK(g_dummy_llm_generate_last_prompt.find(expected_doc) != std::string::npos,
          "search rerank prompt preserves document text after NUL");
    CHECK(g_dummy_llm_generate_last_prompt.find(expected_search) != std::string::npos,
          "search rerank prompt preserves query text after NUL");

    g_dummy_capture_rag_text.store(false, std::memory_order_release);
    rac_rag_session_destroy_proto(session);
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("llamacpp");
    return 0;
}

struct RagStreamCapture {
    std::vector<std::vector<uint8_t>> events;
};

rac_bool_t rag_stream_capture(const uint8_t* bytes, size_t size, void* user_data) {
    auto* capture = static_cast<RagStreamCapture*>(user_data);
    capture->events.emplace_back(bytes, bytes + size);
    return RAC_TRUE;
}

struct RagStreamOutcome {
    rac_result_t rc{RAC_SUCCESS};
    bool events_parse{true};
    int completed{0};
    std::vector<std::string> tokens;
    std::string completed_answer;
};

RagStreamOutcome run_rag_stream_query(rac_handle_t session, const std::vector<uint8_t>& query_bytes,
                                      const std::vector<std::string>& chunks) {
    g_dummy_llm_stream_chunks = chunks;
    RagStreamCapture capture;
    RagStreamOutcome outcome;
    outcome.rc = rac_rag_query_stream_proto(session, query_bytes.data(), query_bytes.size(),
                                            rag_stream_capture, &capture);
    for (const auto& event_bytes : capture.events) {
        runanywhere::v1::RAGStreamEvent event;
        if (!event.ParseFromArray(event_bytes.data(), static_cast<int>(event_bytes.size()))) {
            outcome.events_parse = false;
            continue;
        }
        if (event.kind() == runanywhere::v1::RAG_STREAM_EVENT_KIND_TOKEN) {
            outcome.tokens.push_back(event.token());
        } else if (event.kind() == runanywhere::v1::RAG_STREAM_EVENT_KIND_COMPLETED) {
            ++outcome.completed;
            outcome.completed_answer = event.result().answer();
        }
    }
    return outcome;
}

// RAG stream events and the final RAGResult carry proto string fields, so the
// answer chunks have to be valid UTF-8 before they leave the pipeline. A
// character split across chunks is rejoined, an invalid byte is replaced and
// an unfinished last character is dropped; the streamed tokens joined together
// equal the final answer.
int test_rag_stream_chunks_are_valid_utf8() {
    g_dummy_embedding_output_dimension = 3;
    g_dummy_embedding_reported_dimension = 0;

    rac_embeddings_service_ops_t embedding_ops = make_embedding_ops();
    rac_llm_service_ops_t llm_ops = make_llm_ops(/*supports_lora=*/false);
    rac_engine_vtable_t onnx = make_vtable("onnx", nullptr, &embedding_ops, nullptr);
    rac_engine_vtable_t llamacpp = make_vtable("llamacpp", &llm_ops, nullptr, nullptr);
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&onnx) == RAC_SUCCESS, "RAG UTF-8 embeddings plugin registers");
    CHECK(rac_plugin_register(&llamacpp) == RAC_SUCCESS, "RAG UTF-8 LLM plugin registers");

    auto root = temp_root("rag-utf8");
    auto embedding_path = root / "mock-embeddings.onnx";
    auto llm_path = root / "mock-llm.gguf";
    write_file(embedding_path, "ONNXembed");
    write_file(llm_path, "GGUFllm");
    std::string embedding_path_str = embedding_path.string();
    std::string llm_path_str = llm_path.string();

    rac_model_info_t embedding_model{};
    embedding_model.id = const_cast<char*>("rag.embedding.utf8");
    embedding_model.name = const_cast<char*>("RAG UTF-8 Embedding");
    embedding_model.category = RAC_MODEL_CATEGORY_EMBEDDING;
    embedding_model.format = RAC_MODEL_FORMAT_ONNX;
    embedding_model.framework = RAC_FRAMEWORK_ONNX;
    embedding_model.local_path = const_cast<char*>(embedding_path_str.c_str());
    CHECK(rac_register_model(&embedding_model) == RAC_SUCCESS,
          "RAG UTF-8 embedding model registers");

    rac_model_info_t llm_model{};
    llm_model.id = const_cast<char*>("rag.llm.utf8");
    llm_model.name = const_cast<char*>("RAG UTF-8 LLM");
    llm_model.category = RAC_MODEL_CATEGORY_LANGUAGE;
    llm_model.format = RAC_MODEL_FORMAT_GGUF;
    llm_model.framework = RAC_FRAMEWORK_LLAMACPP;
    llm_model.local_path = const_cast<char*>(llm_path_str.c_str());
    CHECK(rac_register_model(&llm_model) == RAC_SUCCESS, "RAG UTF-8 LLM model registers");

    runanywhere::v1::RAGConfiguration config;
    config.set_embedding_model_id("rag.embedding.utf8");
    config.set_llm_model_id("rag.llm.utf8");
    config.set_embedding_dimension(3);
    config.set_top_k(1);
    config.set_score_threshold(0.0f);
    config.set_chunk_size(256);
    config.set_chunk_overlap(0);
    std::vector<uint8_t> config_bytes;
    CHECK(serialize(config, &config_bytes), "RAG UTF-8 config serializes");

    rac_handle_t session = nullptr;
    CHECK(rac_rag_session_create_proto(config_bytes.data(), config_bytes.size(), &session) ==
                  RAC_SUCCESS &&
              session != nullptr,
          "RAG UTF-8 session creates");

    runanywhere::v1::RAGDocument document;
    document.set_id("utf8-doc");
    document.set_text("RunAnywhere streams RAG answers through the LLM pipeline.");
    std::vector<uint8_t> document_bytes;
    CHECK(serialize(document, &document_bytes), "RAG UTF-8 document serializes");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t ingest_rc =
        rac_rag_ingest_proto(session, document_bytes.data(), document_bytes.size(), &out);
    rac_proto_buffer_free(&out);
    rac_sdk_event_clear_queue();
    CHECK(ingest_rc == RAC_SUCCESS, "RAG UTF-8 document ingests");

    runanywhere::v1::RAGQueryOptions query;
    query.set_query("How does RAG stream answers?");
    query.mutable_generation()->set_max_output_tokens(32);
    std::vector<uint8_t> query_bytes;
    CHECK(serialize(query, &query_bytes), "RAG UTF-8 query serializes");

    // Split 3-byte character, invalid byte and unfinished last character.
    const std::vector<std::string> split_chunks = {"\xE4\xBD", "\xA0 a\xFF", "b\xF0\x9F"};
    const std::string split_answer =
        "\xE4\xBD\xA0 a\xEF\xBF\xBD"
        "b";
    const RagStreamOutcome streamed = run_rag_stream_query(session, query_bytes, split_chunks);
    CHECK(streamed.rc == RAC_SUCCESS, "RAG UTF-8 stream succeeds");
    CHECK(streamed.events_parse, "every RAGStreamEvent parses");
    CHECK(streamed.completed == 1, "RAG UTF-8 stream sends one COMPLETED event");
    CHECK(streamed.completed_answer == split_answer,
          "RAG stream COMPLETED result holds the repaired answer");
    CHECK((streamed.tokens == std::vector<std::string>{"\xE4\xBD\xA0 a\xEF\xBF\xBD", "b"}),
          "RAG stream rejoins the split character and replaces the invalid byte");
    std::string joined;
    for (const auto& token : streamed.tokens) {
        joined += token;
    }
    CHECK(joined == split_answer, "streamed tokens joined equal the final answer");
    rac_sdk_event_clear_queue();

    // The unary query runs the same trampoline and must produce the same text.
    g_dummy_llm_stream_chunks = split_chunks;
    rac_proto_buffer_init(&out);
    const rac_result_t rc =
        rac_rag_query_proto(session, query_bytes.data(), query_bytes.size(), &out);
    runanywhere::v1::RAGResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "RAG UTF-8 unary query returns a parsable RAGResult");
    CHECK(result.answer() == split_answer, "RAG UTF-8 unary query answer holds the repaired text");
    rac_proto_buffer_free(&out);
    rac_sdk_event_clear_queue();

    // Trailing lead bytes that cannot start a valid character are replaced,
    // not held and dropped.
    const std::vector<std::string> lead_chunks = {"ok\xC0", "\xF5"};
    const RagStreamOutcome lead_streamed = run_rag_stream_query(session, query_bytes, lead_chunks);
    CHECK(lead_streamed.rc == RAC_SUCCESS, "RAG invalid-lead stream succeeds");
    CHECK(lead_streamed.events_parse, "every invalid-lead RAGStreamEvent parses");
    CHECK(lead_streamed.completed == 1, "RAG invalid-lead stream sends one COMPLETED event");
    CHECK(lead_streamed.completed_answer == "ok\xEF\xBF\xBD\xEF\xBF\xBD",
          "RAG invalid-lead stream result keeps both replaced bytes");
    CHECK((lead_streamed.tokens == std::vector<std::string>{"ok\xEF\xBF\xBD", "\xEF\xBF\xBD"}),
          "RAG stream replaces trailing invalid lead bytes instead of dropping them");

    g_dummy_llm_stream_chunks.clear();
    rac_rag_session_destroy_proto(session);
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("llamacpp");
    return 0;
}

int test_rag_search_retrieval_only() {
    g_dummy_embedding_output_dimension = 3;
    g_dummy_embedding_reported_dimension = 0;
    g_dummy_llm_last_max_tokens = -1;
    g_dummy_llm_last_temperature = -1.0f;

    rac_embeddings_service_ops_t embedding_ops = make_embedding_ops();
    rac_llm_service_ops_t llm_ops = make_llm_ops(/*supports_lora=*/true);
    rac_engine_vtable_t onnx = make_vtable("onnx", nullptr, &embedding_ops, nullptr);
    rac_engine_vtable_t llamacpp = make_vtable("llamacpp", &llm_ops, nullptr, nullptr);
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&onnx) == RAC_SUCCESS, "RAG search embeddings plugin registers");
    CHECK(rac_plugin_register(&llamacpp) == RAC_SUCCESS, "RAG search LLM plugin registers");

    auto root = temp_root("rag-search");
    auto embedding_path = root / "mock-embeddings.onnx";
    auto llm_path = root / "mock-llm.gguf";
    write_file(embedding_path, "ONNXembed");
    write_file(llm_path, "GGUFllm");
    std::string embedding_path_str = embedding_path.string();
    std::string llm_path_str = llm_path.string();

    rac_model_info_t embedding_model{};
    embedding_model.id = const_cast<char*>("rag.embedding.search");
    embedding_model.name = const_cast<char*>("RAG Search Embedding");
    embedding_model.category = RAC_MODEL_CATEGORY_EMBEDDING;
    embedding_model.format = RAC_MODEL_FORMAT_ONNX;
    embedding_model.framework = RAC_FRAMEWORK_ONNX;
    embedding_model.local_path = const_cast<char*>(embedding_path_str.c_str());
    CHECK(rac_register_model(&embedding_model) == RAC_SUCCESS,
          "RAG search embedding model registers");

    rac_model_info_t llm_model{};
    llm_model.id = const_cast<char*>("rag.llm.search");
    llm_model.name = const_cast<char*>("RAG Search LLM");
    llm_model.category = RAC_MODEL_CATEGORY_LANGUAGE;
    llm_model.format = RAC_MODEL_FORMAT_GGUF;
    llm_model.framework = RAC_FRAMEWORK_LLAMACPP;
    llm_model.local_path = const_cast<char*>(llm_path_str.c_str());
    CHECK(rac_register_model(&llm_model) == RAC_SUCCESS, "RAG search LLM model registers");

    // Embed-only session: search must work without an LLM.
    runanywhere::v1::RAGConfiguration embed_only_config;
    embed_only_config.set_embedding_model_id("rag.embedding.search");
    embed_only_config.set_embedding_dimension(3);
    embed_only_config.set_top_k(3);
    embed_only_config.set_score_threshold(0.0f);
    embed_only_config.set_chunk_size(256);
    embed_only_config.set_chunk_overlap(0);
    std::vector<uint8_t> embed_only_bytes;
    CHECK(serialize(embed_only_config, &embed_only_bytes), "embed-only RAGConfiguration serializes");

    rac_handle_t embed_session = nullptr;
    CHECK(rac_rag_session_create_proto(embed_only_bytes.data(), embed_only_bytes.size(),
                                       &embed_session) == RAC_SUCCESS &&
              embed_session != nullptr,
          "embed-only RAG session creates");

    // RAGSearchRequest.question was renamed to `query`, matching
    // RAGQueryOptions/RAGRetrievalOptions naming.
    runanywhere::v1::RAGSearchRequest empty_index_req;
    empty_index_req.set_query("anything");
    std::vector<uint8_t> empty_index_bytes;
    CHECK(serialize(empty_index_req, &empty_index_bytes), "empty-index RAGSearchRequest serializes");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_rag_search_proto(embed_session, empty_index_bytes.data(), empty_index_bytes.size(), &out);
    runanywhere::v1::RAGSearchResponse empty_index_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &empty_index_result),
          "search on empty index returns RAGSearchResponse");
    CHECK(empty_index_result.chunks_size() == 0, "empty index search returns zero chunks");
    rac_proto_buffer_free(&out);

    runanywhere::v1::RAGSearchRequest empty_q;
    std::vector<uint8_t> empty_q_bytes;
    CHECK(serialize(empty_q, &empty_q_bytes), "empty-question RAGSearchRequest serializes");
    rac_proto_buffer_init(&out);
    rc = rac_rag_search_proto(embed_session, empty_q_bytes.data(), empty_q_bytes.size(), &out);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "empty search question returns INVALID_ARGUMENT");
    rac_proto_buffer_free(&out);

    runanywhere::v1::RAGDocument doc_a;
    doc_a.set_id("docs/alpha");
    doc_a.set_text("Alpha document about retrieval-only RAG search.");
    (*doc_a.mutable_metadata())["document_id"] = "docs/alpha";
    std::vector<uint8_t> doc_a_bytes;
    CHECK(serialize(doc_a, &doc_a_bytes), "search doc A serializes");
    rac_proto_buffer_init(&out);
    CHECK(rac_rag_ingest_proto(embed_session, doc_a_bytes.data(), doc_a_bytes.size(), &out) ==
              RAC_SUCCESS,
          "embed-only ingest A succeeds");
    rac_proto_buffer_free(&out);

    runanywhere::v1::RAGDocument doc_b;
    doc_b.set_id("other/beta");
    doc_b.set_text("Beta document outside the docs/ scope prefix.");
    (*doc_b.mutable_metadata())["document_id"] = "other/beta";
    std::vector<uint8_t> doc_b_bytes;
    CHECK(serialize(doc_b, &doc_b_bytes), "search doc B serializes");
    rac_proto_buffer_init(&out);
    CHECK(rac_rag_ingest_proto(embed_session, doc_b_bytes.data(), doc_b_bytes.size(), &out) ==
              RAC_SUCCESS,
          "embed-only ingest B succeeds");
    rac_proto_buffer_free(&out);

    // enable_multi_query / multi_query_count moved onto the shared
    // RAGRetrievalOptions message (RAGSearchRequest.retrieval).
    runanywhere::v1::RAGSearchRequest multi_q;
    multi_q.set_query("retrieval-only");
    multi_q.mutable_retrieval()->set_enable_multi_query(true);
    std::vector<uint8_t> multi_q_bytes;
    CHECK(serialize(multi_q, &multi_q_bytes), "multi-query RAGSearchRequest serializes");
    rac_proto_buffer_init(&out);
    rc = rac_rag_search_proto(embed_session, multi_q_bytes.data(), multi_q_bytes.size(), &out);
    CHECK(rc == RAC_ERROR_INVALID_STATE,
          "multi-query search without session LLM returns INVALID_STATE");
    rac_proto_buffer_free(&out);

    // The flat retrieval_top_k/score_threshold/scope_prefix fields moved onto
    // the shared RAGRetrievalOptions message.
    runanywhere::v1::RAGSearchRequest search_req;
    search_req.set_query("retrieval-only RAG search");
    search_req.mutable_retrieval()->set_top_k(1);
    search_req.mutable_retrieval()->set_score_threshold(0.0f);
    search_req.mutable_retrieval()->set_scope_prefix("docs/");
    std::vector<uint8_t> search_bytes;
    CHECK(serialize(search_req, &search_bytes), "RAGSearchRequest serializes");
    rac_proto_buffer_init(&out);
    rac_sdk_event_clear_queue();
    g_dummy_llm_last_max_tokens = -1;
    rc = rac_rag_search_proto(embed_session, search_bytes.data(), search_bytes.size(), &out);
    runanywhere::v1::RAGSearchResponse search_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &search_result),
          "embed-only search returns RAGSearchResponse");
    CHECK(search_result.chunks_size() == 1, "search respects retrieval_top_k=1");
    CHECK(search_result.chunks(0).text().find("Alpha") != std::string::npos,
          "scope_prefix keeps docs/ chunks");
    CHECK(!search_result.request_id().empty(), "search response includes request_id");
    CHECK(g_dummy_llm_last_max_tokens == -1, "embed-only search never invokes the LLM");
    rac_proto_buffer_free(&out);
    CHECK(poll_capability(runanywhere::v1::CAPABILITY_OPERATION_EVENT_KIND_RAG_QUERY_STARTED),
          "rag.search publishes query-started telemetry");
    CHECK(poll_capability(runanywhere::v1::CAPABILITY_OPERATION_EVENT_KIND_RAG_QUERY_COMPLETED),
          "rag.search publishes query-completed telemetry");

    rac_rag_session_destroy_proto(embed_session);

    // Session with LLM: search still must not generate.
    runanywhere::v1::RAGConfiguration full_config;
    full_config.set_embedding_model_id("rag.embedding.search");
    full_config.set_llm_model_id("rag.llm.search");
    full_config.set_embedding_dimension(3);
    full_config.set_top_k(2);
    full_config.set_score_threshold(0.0f);
    full_config.set_chunk_size(256);
    full_config.set_chunk_overlap(0);
    std::vector<uint8_t> full_bytes;
    CHECK(serialize(full_config, &full_bytes), "full RAGConfiguration serializes");
    rac_handle_t full_session = nullptr;
    CHECK(rac_rag_session_create_proto(full_bytes.data(), full_bytes.size(), &full_session) ==
                  RAC_SUCCESS &&
              full_session != nullptr,
          "full RAG session creates");

    rac_proto_buffer_init(&out);
    CHECK(rac_rag_ingest_proto(full_session, doc_a_bytes.data(), doc_a_bytes.size(), &out) ==
              RAC_SUCCESS,
          "full-session ingest succeeds");
    rac_proto_buffer_free(&out);

    runanywhere::v1::RAGSearchRequest full_search;
    full_search.set_query("Where does RAG live?");
    full_search.mutable_retrieval()->set_top_k(1);
    std::vector<uint8_t> full_search_bytes;
    CHECK(serialize(full_search, &full_search_bytes), "full-session RAGSearchRequest serializes");
    rac_proto_buffer_init(&out);
    g_dummy_llm_last_max_tokens = -1;
    g_dummy_llm_last_temperature = -1.0f;
    rc = rac_rag_search_proto(full_session, full_search_bytes.data(), full_search_bytes.size(), &out);
    search_result.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &search_result),
          "full-session search returns RAGSearchResponse");
    CHECK(search_result.chunks_size() >= 1, "full-session search returns chunks");
    CHECK(g_dummy_llm_last_max_tokens == -1, "search does not invoke LLM generation");
    CHECK(g_dummy_llm_last_temperature < 0.0f, "search does not touch LLM sampling options");
    rac_proto_buffer_free(&out);

    // Query path still generates (regression guard).
    runanywhere::v1::RAGQueryOptions query;
    query.set_query("Where does RAG live?");
    query.mutable_generation()->set_max_output_tokens(16);
    query.mutable_generation()->set_temperature(0.0f);
    std::vector<uint8_t> query_bytes;
    CHECK(serialize(query, &query_bytes), "RAGQueryOptions serializes after search");
    rac_proto_buffer_init(&out);
    rc = rac_rag_query_proto(full_session, query_bytes.data(), query_bytes.size(), &out);
    runanywhere::v1::RAGResult query_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &query_result),
          "rag.query still returns RAGResult after search landing");
    CHECK(query_result.answer() == "mock answer", "rag.query still invokes the LLM");
    rac_proto_buffer_free(&out);

    // VECTOR_STORE_PGVECTOR rejection check at session create and search
    runanywhere::v1::RAGConfiguration pgvector_config = full_config;
    pgvector_config.set_vector_store(runanywhere::v1::VECTOR_STORE_PGVECTOR);
    std::vector<uint8_t> pgv_bytes;
    CHECK(serialize(pgvector_config, &pgv_bytes), "pgvector RAGConfiguration serializes");
    rac_handle_t pgv_session = nullptr;
    rc = rac_rag_session_create_proto(pgv_bytes.data(), pgv_bytes.size(), &pgv_session);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "VECTOR_STORE_PGVECTOR is rejected at session creation");

    runanywhere::v1::RAGSearchRequest pgv_search;
    pgv_search.set_query("Where does RAG live?");
    pgv_search.mutable_retrieval()->set_vector_store(runanywhere::v1::VECTOR_STORE_PGVECTOR);
    std::vector<uint8_t> pgv_search_bytes;
    CHECK(serialize(pgv_search, &pgv_search_bytes), "pgvector search request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_rag_search_proto(full_session, pgv_search_bytes.data(), pgv_search_bytes.size(), &out);
    CHECK(rc == RAC_ERROR_NOT_SUPPORTED, "VECTOR_STORE_PGVECTOR is rejected in rag.search");
    rac_proto_buffer_free(&out);

    // proto3 keeps unknown enum numbers; they must be rejected, not run against USearch.
    runanywhere::v1::RAGSearchRequest unknown_store_search = pgv_search;
    unknown_store_search.mutable_retrieval()->set_vector_store(
        static_cast<runanywhere::v1::VectorStore>(42));
    std::vector<uint8_t> unknown_store_bytes;
    CHECK(serialize(unknown_store_search, &unknown_store_bytes),
          "unknown vector_store search request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_rag_search_proto(full_session, unknown_store_bytes.data(), unknown_store_bytes.size(),
                              &out);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "unknown vector_store value is rejected in rag.search");
    rac_proto_buffer_free(&out);

    // BM25 and RRF retrieval tuning options are accepted on RAGSearchRequest
    runanywhere::v1::RAGSearchRequest tuned_search;
    tuned_search.set_query("Where does RAG live?");
    tuned_search.mutable_retrieval()->set_vector_store(runanywhere::v1::VECTOR_STORE_USEARCH);
    tuned_search.mutable_retrieval()->set_bm25_k1(1.5f);
    tuned_search.mutable_retrieval()->set_bm25_b(0.8f);
    tuned_search.mutable_retrieval()->set_rrf_k(30);
    std::vector<uint8_t> tuned_search_bytes;
    CHECK(serialize(tuned_search, &tuned_search_bytes), "tuned RAGSearchRequest serializes");
    rac_proto_buffer_init(&out);
    rc = rac_rag_search_proto(full_session, tuned_search_bytes.data(), tuned_search_bytes.size(), &out);
    CHECK(rc == RAC_SUCCESS, "rag.search with custom BM25/RRF params succeeds");
    rac_proto_buffer_free(&out);

    // The knobs must measurably change retrieval, not only be accepted. Two more chunks that
    // match the query term: "tune/long" repeats it in a long chunk, "tune/short" is the bare
    // term. Turning off BM25 length normalization (bm25_b = 0) moves the long chunk to the top
    // of the BM25 ranking, and a small rrf_k reshapes every fused score.
    for (const auto& [doc_id, doc_text] : std::vector<std::pair<std::string, std::string>>{
             {"tune/long",
              "RAG RAG one two three four five six seven eight nine ten eleven twelve thirteen "
              "fourteen fifteen sixteen seventeen eighteen"},
             {"tune/short", "RAG"}}) {
        runanywhere::v1::RAGDocument tuning_doc;
        tuning_doc.set_id(doc_id);
        tuning_doc.set_text(doc_text);
        std::vector<uint8_t> tuning_doc_bytes;
        CHECK(serialize(tuning_doc, &tuning_doc_bytes), "tuning corpus document serializes");
        rac_proto_buffer_init(&out);
        CHECK(rac_rag_ingest_proto(full_session, tuning_doc_bytes.data(), tuning_doc_bytes.size(),
                                   &out) == RAC_SUCCESS,
              "tuning corpus document ingests");
        rac_proto_buffer_free(&out);
    }
    const auto fused_scores = [&](const runanywhere::v1::RAGRetrievalOptions& retrieval) {
        runanywhere::v1::RAGSearchRequest request;
        request.set_query("Where does RAG live?");
        *request.mutable_retrieval() = retrieval;
        request.mutable_retrieval()->set_top_k(4);
        std::map<std::string, float> scores;
        std::vector<uint8_t> request_bytes;
        if (!serialize(request, &request_bytes))
            return scores;
        rac_proto_buffer_t response_buffer;
        rac_proto_buffer_init(&response_buffer);
        runanywhere::v1::RAGSearchResponse response;
        if (rac_rag_search_proto(full_session, request_bytes.data(), request_bytes.size(),
                                 &response_buffer) == RAC_SUCCESS &&
            parse_buffer(response_buffer, &response)) {
            for (const auto& chunk : response.chunks())
                scores[chunk.text()] = chunk.score();
        }
        rac_proto_buffer_free(&response_buffer);
        return scores;
    };
    const auto default_scores = fused_scores(runanywhere::v1::RAGRetrievalOptions());
    runanywhere::v1::RAGRetrievalOptions small_rrf_k;
    small_rrf_k.set_rrf_k(1);
    runanywhere::v1::RAGRetrievalOptions no_length_norm;
    no_length_norm.set_bm25_b(0.0f);
    const auto small_rrf_k_scores = fused_scores(small_rrf_k);
    const auto no_length_norm_scores = fused_scores(no_length_norm);
    CHECK(default_scores.size() == 3 && small_rrf_k_scores.size() == 3 &&
              no_length_norm_scores.size() == 3,
          "tuning searches return the three matching chunks");
    CHECK(small_rrf_k_scores != default_scores, "rrf_k = 1 changes the fused scores");
    CHECK(no_length_norm_scores != default_scores, "bm25_b = 0 changes the fused scores");

    // Out-of-range / non-finite BM25 tuning is rejected, not silently dropped at scoring.
    runanywhere::v1::RAGSearchRequest bad_b_search = tuned_search;
    bad_b_search.mutable_retrieval()->set_bm25_b(100.0f);
    std::vector<uint8_t> bad_b_bytes;
    CHECK(serialize(bad_b_search, &bad_b_bytes), "bm25_b out-of-range request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_rag_search_proto(full_session, bad_b_bytes.data(), bad_b_bytes.size(), &out);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "rag.search rejects bm25_b outside [0, 1]");
    rac_proto_buffer_free(&out);

    // An explicit zero is the "unset" sentinel below the ABI, so it is rejected rather than
    // silently replaced by the default.
    runanywhere::v1::RAGSearchRequest zero_k1_search = tuned_search;
    zero_k1_search.mutable_retrieval()->set_bm25_k1(0.0f);
    std::vector<uint8_t> zero_k1_bytes;
    CHECK(serialize(zero_k1_search, &zero_k1_bytes), "bm25_k1 zero request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_rag_search_proto(full_session, zero_k1_bytes.data(), zero_k1_bytes.size(), &out);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "rag.search rejects an explicit bm25_k1 of 0");
    rac_proto_buffer_free(&out);

    runanywhere::v1::RAGSearchRequest zero_rrf_search = tuned_search;
    zero_rrf_search.mutable_retrieval()->set_rrf_k(0);
    std::vector<uint8_t> zero_rrf_bytes;
    CHECK(serialize(zero_rrf_search, &zero_rrf_bytes), "rrf_k zero request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_rag_search_proto(full_session, zero_rrf_bytes.data(), zero_rrf_bytes.size(), &out);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "rag.search rejects an explicit rrf_k of 0");
    rac_proto_buffer_free(&out);

    runanywhere::v1::RAGSearchRequest inf_k1_search = tuned_search;
    inf_k1_search.mutable_retrieval()->set_bm25_k1(std::numeric_limits<float>::infinity());
    std::vector<uint8_t> inf_k1_bytes;
    CHECK(serialize(inf_k1_search, &inf_k1_bytes), "bm25_k1 infinite request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_rag_search_proto(full_session, inf_k1_bytes.data(), inf_k1_bytes.size(), &out);
    CHECK(rc == RAC_ERROR_INVALID_ARGUMENT, "rag.search rejects non-finite bm25_k1");
    rac_proto_buffer_free(&out);

    // Per-query top_k / score_threshold are bounded like the session config. top_k == 0 keeps
    // meaning "use the session default", which every SDK sends when the caller leaves it unset.
    const auto search_with = [&](const runanywhere::v1::RAGRetrievalOptions& retrieval,
                                 int* out_chunks = nullptr) -> rac_result_t {
        runanywhere::v1::RAGSearchRequest request;
        request.set_query("Where does RAG live?");
        *request.mutable_retrieval() = retrieval;
        std::vector<uint8_t> request_bytes;
        if (!serialize(request, &request_bytes))
            return RAC_ERROR_PROCESSING_FAILED;
        rac_proto_buffer_t response_buffer;
        rac_proto_buffer_init(&response_buffer);
        const rac_result_t result = rac_rag_search_proto(full_session, request_bytes.data(),
                                                         request_bytes.size(), &response_buffer);
        runanywhere::v1::RAGSearchResponse response;
        if (out_chunks != nullptr && parse_buffer(response_buffer, &response))
            *out_chunks = response.chunks_size();
        rac_proto_buffer_free(&response_buffer);
        return result;
    };
    // rag.query checks the same bounds on its own path, before the answer model runs.
    const auto query_with = [&](const runanywhere::v1::RAGRetrievalOptions& retrieval) {
        runanywhere::v1::RAGQueryOptions options;
        options.set_query("Where does RAG live?");
        *options.mutable_retrieval() = retrieval;
        std::vector<uint8_t> options_bytes;
        if (!serialize(options, &options_bytes))
            return RAC_ERROR_PROCESSING_FAILED;
        g_dummy_llm_last_max_tokens = -1;
        rac_proto_buffer_t result_buffer;
        rac_proto_buffer_init(&result_buffer);
        const rac_result_t result = rac_rag_query_proto(full_session, options_bytes.data(),
                                                        options_bytes.size(), &result_buffer);
        rac_proto_buffer_free(&result_buffer);
        return result;
    };
    const auto query_is_refused = [&](const runanywhere::v1::RAGRetrievalOptions& retrieval) {
        return query_with(retrieval) == RAC_ERROR_INVALID_ARGUMENT &&
               g_dummy_llm_last_max_tokens == -1;
    };
    CHECK(query_with(runanywhere::v1::RAGRetrievalOptions()) == RAC_SUCCESS &&
              g_dummy_llm_last_max_tokens != -1,
          "rag.query without retrieval overrides reaches the answer model");
    runanywhere::v1::RAGRetrievalOptions negative_top_k;
    negative_top_k.set_top_k(-1);
    CHECK(search_with(negative_top_k) == RAC_ERROR_INVALID_ARGUMENT,
          "rag.search rejects a negative per-query top_k");
    CHECK(query_is_refused(negative_top_k), "rag.query rejects a negative per-query top_k");
    runanywhere::v1::RAGRetrievalOptions oversized_threshold;
    oversized_threshold.set_score_threshold(1.5f);
    CHECK(search_with(oversized_threshold) == RAC_ERROR_INVALID_ARGUMENT,
          "rag.search rejects a per-query score_threshold above 1");
    CHECK(query_is_refused(oversized_threshold),
          "rag.query rejects a per-query score_threshold above 1");
    runanywhere::v1::RAGRetrievalOptions nan_threshold;
    nan_threshold.set_score_threshold(std::numeric_limits<float>::quiet_NaN());
    CHECK(search_with(nan_threshold) == RAC_ERROR_INVALID_ARGUMENT,
          "rag.search rejects a NaN per-query score_threshold");
    CHECK(query_is_refused(nan_threshold), "rag.query rejects a NaN per-query score_threshold");
    runanywhere::v1::RAGRetrievalOptions default_top_k;
    default_top_k.set_top_k(0);
    int default_top_k_chunks = -1;
    CHECK(search_with(default_top_k, &default_top_k_chunks) == RAC_SUCCESS,
          "rag.search accepts top_k 0 as the session-default sentinel");
    CHECK(default_top_k_chunks > 0, "top_k 0 returns chunks instead of an empty result");

    rac_rag_session_destroy_proto(full_session);
    (void)rac_plugin_unregister("onnx");
    (void)rac_plugin_unregister("llamacpp");
    return 0;
}

// Adapter file with valid GGUF magic so the lifecycle-aware
// rac_lora_compatibility_proto + rac_lora_apply_proto headers see a
// well-formed adapter on disk.
void write_gguf_adapter(const std::filesystem::path& path) {
    std::ofstream out(path, std::ios::binary);
    const uint32_t magic = 0x46554747u;  // "GGUF" little-endian
    out.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
    const char tail[] = "adapter";
    out.write(tail, sizeof(tail) - 1);
}

// Lifecycle-aware LoRA service ABI test. Replaces the legacy
// rac_llm_component-based plumbing with the model-lifecycle registry +
// rac_model_lifecycle_load_proto so the proto ABI is exercised exactly the
// way the v2 SDK bridges call it.
const uint32_t g_lora_advanced_formats[] = {
    static_cast<uint32_t>(runanywhere::v1::MODEL_FORMAT_GGUF)};

runanywhere::v1::ModelInfo build_lora_test_model(const std::string& id, const std::string& name) {
    runanywhere::v1::ModelInfo model;
    model.set_id(id);
    model.set_name(name);
    model.set_category(runanywhere::v1::MODEL_CATEGORY_LANGUAGE);
    model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    model.set_local_path("/tmp/" + id + ".gguf");
    model.set_supports_lora(true);
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    model.set_is_available(true);
    return model;
}

bool register_lora_test_model(rac_model_registry_handle_t registry,
                              const runanywhere::v1::ModelInfo& model) {
    std::vector<uint8_t> bytes;
    if (!serialize(model, &bytes))
        return false;
    return rac_model_registry_register_proto(registry, bytes.empty() ? nullptr : bytes.data(),
                                             bytes.size()) == RAC_SUCCESS;
}

bool lifecycle_load_lora_model(rac_model_registry_handle_t registry, const std::string& model_id) {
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
    const bool ok = rc == RAC_SUCCESS && out.status == RAC_SUCCESS &&
                    result.ParseFromArray(out.data, static_cast<int>(out.size)) && result.has_error() == false;
    rac_proto_buffer_free(&out);
    return ok;
}

void lora_test_environment_reset() {
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();
    (void)rac_plugin_unregister("llamacpp");
}

int test_lora_register_compat_apply_remove_clear() {
    auto root = temp_root("lora");
    auto adapter_path = root / "adapter.gguf";
    write_gguf_adapter(adapter_path);

    rac_lora_registry_handle_t lora_registry = nullptr;
    CHECK(rac_lora_registry_create(&lora_registry) == RAC_SUCCESS && lora_registry != nullptr,
          "LoRA registry creates");
    // LoraAdapterCatalogEntry.filename was deleted; local_path (non-empty =
    // "the adapter file is on disk") is the single definition of downloaded
    // now.
    runanywhere::v1::LoraAdapterCatalogEntry entry;
    entry.set_id("style.adapter");
    entry.set_name("Style Adapter");
    entry.set_local_path(adapter_path.string());
    entry.add_compatible_models("mock-llm");
    std::vector<uint8_t> entry_bytes;
    CHECK(serialize(entry, &entry_bytes), "LoRA catalog entry serializes");
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_lora_register_proto(lora_registry, entry_bytes.data(), entry_bytes.size(), &out);
    runanywhere::v1::LoraAdapterCatalogEntry registered;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &registered),
          "LoRA register returns catalog entry");
    CHECK(registered.id() == "style.adapter", "LoRA register preserves id");
    rac_proto_buffer_free(&out);
    rac_lora_registry_destroy(lora_registry);

    rac_proto_buffer_init(&out);
    rc = rac_lora_register_proto(rac_get_lora_registry(), entry_bytes.data(), entry_bytes.size(),
                                 &out);
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &registered),
          "LoRA runtime catalog entry registers globally");
    rac_proto_buffer_free(&out);

    rac_model_registry_handle_t model_registry = nullptr;
    CHECK(rac_model_registry_create(&model_registry) == RAC_SUCCESS && model_registry != nullptr,
          "LoRA test model registry creates");

    lora_test_environment_reset();
    rac_llm_service_ops_t llm_ops = make_llm_ops(/*supports_lora=*/true);
    rac_engine_vtable_t llamacpp = make_vtable("llamacpp", &llm_ops, nullptr, nullptr);
    llamacpp.metadata.formats = g_lora_advanced_formats;
    llamacpp.metadata.formats_count =
        sizeof(g_lora_advanced_formats) / sizeof(g_lora_advanced_formats[0]);
    CHECK(rac_plugin_register(&llamacpp) == RAC_SUCCESS, "LoRA-capable plugin registers");
    CHECK(register_lora_test_model(model_registry, build_lora_test_model("mock-llm", "Mock LLM")),
          "mock-llm registers in model registry");
    CHECK(lifecycle_load_lora_model(model_registry, "mock-llm"), "lifecycle loads mock LLM model");

    runanywhere::v1::LoraAdapterConfig config;
    config.set_adapter_path(adapter_path.string());
    config.set_adapter_id("style.adapter");
    config.set_scale(0.5f);
    std::vector<uint8_t> config_bytes;
    CHECK(serialize(config, &config_bytes), "LoraAdapterConfig serializes");

    rac_proto_buffer_init(&out);
    rc = rac_lora_compatibility_proto(config_bytes.data(), config_bytes.size(), &out);
    runanywhere::v1::LoraCompatibilityResult compat;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &compat), "LoRA compatibility returns result");
    CHECK(compat.is_compatible(), "LoRA compatibility succeeds for capable backend");
    rac_proto_buffer_free(&out);

    runanywhere::v1::LoraApplyRequest apply;
    apply.set_request_id("advanced-lora-apply");
    *apply.add_adapters() = config;
    std::vector<uint8_t> apply_bytes;
    CHECK(serialize(apply, &apply_bytes), "LoraApplyRequest serializes");
    rac_proto_buffer_init(&out);
    rc = rac_lora_apply_proto(apply_bytes.data(), apply_bytes.size(), &out);
    runanywhere::v1::LoraApplyResult apply_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &apply_result),
          "LoRA apply returns generated result");
    CHECK(apply_result.has_error() == false && apply_result.adapters_size() == 1,
          "LoRA apply succeeds through generated service ABI");
    CHECK(apply_result.adapters(0).applied() &&
              apply_result.adapters(0).adapter_path() == adapter_path.string(),
          "LoRA apply marks adapter applied");
    rac_proto_buffer_free(&out);

    // LoraRemoveRequest has no request_id field (only adapter_ids + clear_all).
    runanywhere::v1::LoraRemoveRequest clear;
    clear.set_clear_all(true);
    std::vector<uint8_t> clear_bytes;
    CHECK(serialize(clear, &clear_bytes), "LoraRemoveRequest clear serializes");
    rac_proto_buffer_init(&out);
    rc = rac_lora_remove_proto(clear_bytes.data(), clear_bytes.size(), &out);
    runanywhere::v1::LoraState state;
    // LoraState.has_active_adapters was deleted; derivable from
    // loaded_adapters being non-empty.
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &state),
          "LoRA remove clear_all returns generated state");
    CHECK(state.loaded_adapters_size() == 0,
          "LoRA remove clear_all returns empty state");
    rac_proto_buffer_free(&out);

    lora_test_environment_reset();

    rac_llm_service_ops_t no_lora_ops = make_llm_ops(/*supports_lora=*/false);
    rac_engine_vtable_t no_lora = make_vtable("llamacpp", &no_lora_ops, nullptr, nullptr);
    no_lora.metadata.formats = g_lora_advanced_formats;
    no_lora.metadata.formats_count =
        sizeof(g_lora_advanced_formats) / sizeof(g_lora_advanced_formats[0]);
    CHECK(rac_plugin_register(&no_lora) == RAC_SUCCESS, "non-LoRA plugin registers");
    CHECK(lifecycle_load_lora_model(model_registry, "mock-llm"),
          "lifecycle reloads mock LLM with non-LoRA backend");
    rac_proto_buffer_init(&out);
    rc = rac_lora_compatibility_proto(config_bytes.data(), config_bytes.size(), &out);
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &compat),
          "unsupported LoRA compatibility still returns generated result");
    CHECK(!compat.is_compatible() &&
              compat.error().message().find("Backend does not support") != std::string::npos,
          "unsupported LoRA reports typed incompatibility");
    rac_proto_buffer_free(&out);

    lora_test_environment_reset();
    rac_model_registry_destroy(model_registry);
    return 0;
}

#endif

}  // namespace

int main() {
    std::fprintf(stdout, "test_advanced_modality_proto_abi\n");

#if !defined(RAC_HAVE_PROTOBUF)
    std::fprintf(stdout, "  skip: advanced modality proto ABI tests (no protobuf)\n");
    return 0;
#else
    try {
        test_missing_component_and_parse_error();
        test_vlm_raw_image_proto_adapter_validation();
        test_vlm_generate_repairs_invalid_utf8();
        test_vlm_process_stream_events();
        test_vlm_stream_decode_rate_excludes_prefill();
        test_vlm_stream_without_tokens_falls_back();
        test_vlm_stream_chunks_are_valid_utf8();
        test_vlm_component_stream_chunks_are_valid_utf8();
        test_vlm_component_null_options_use_defaults();
        test_vlm_companion_resolution();
        test_embeddings_mocked_result();
        test_embeddings_options_mapping();
        test_embeddings_vector_mapping();
        test_diffusion_progress_cancel_and_unsupported();
        test_rag_ingest_query_mocked_path();
        test_rag_dedup_reservation_lifecycle();
        test_rag_nul_byte_sanitization();
        test_rag_stream_chunks_are_valid_utf8();
        test_rag_dedup_preserves_document_scopes();
        test_rag_search_retrieval_only();
#if defined(RAC_TEST_HAVE_SOLUTIONS)
        test_retrieve_operator_searches_without_generating();
#endif
        test_rag_auto_embedding_dimension(384, 384, "384-reported");
        test_rag_auto_embedding_dimension(768, 0, "768-runtime");
        test_rag_reported_embedding_dimension_mismatch_fails();
        test_rag_unknown_embedding_model_id_fails();
        test_rag_missing_embedding_model_id_fails();
        test_lora_register_compat_apply_remove_clear();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FATAL: uncaught exception: %s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "FATAL: uncaught unknown exception\n");
        return 1;
    }

    std::fprintf(stdout, "  %d checks, %d failures\n", test_count, fail_count);
    return fail_count == 0 ? 0 : 1;
#endif
}

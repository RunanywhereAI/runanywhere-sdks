// SPDX-License-Identifier: Apache-2.0
//
// test_solution_runner.cpp — T4.7 lifecycle + C ABI tests.

#include <cstdio>
#include <cstring>
#include <locale>
#include <sstream>
#include <string>

#if defined(RAC_HAVE_PROTOBUF)
#include "pipeline.pb.h"
#include "sdk_events.pb.h"
#include "solutions.pb.h"
#include "voice_events.pb.h"

#include "../src/solutions/yaml_text.hpp"
#include "rac/core/rac_error.h"
#include "rac/graph/pipeline_node.hpp"
#include "rac/solutions/config_loader.hpp"
#include "rac/solutions/operator_registry.hpp"
#include "rac/solutions/rac_solution.h"
#include "rac/solutions/solution_converter.hpp"
#include "rac/solutions/solution_runner.hpp"

namespace {

int g_failed = 0;
int g_passed = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "[FAIL] %s:%d %s\n", __FILE__, __LINE__, #cond); \
            g_failed++;                                                           \
            return;                                                               \
        }                                                                         \
    } while (0)

#define TEST(name)                                      \
    static void test_##name();                          \
    static void run_test_##name() {                     \
        std::fprintf(stderr, "[RUN ] %s\n", #name);     \
        int before_failed = g_failed;                   \
        test_##name();                                  \
        if (g_failed == before_failed) {                \
            std::fprintf(stderr, "[  OK] %s\n", #name); \
            g_passed++;                                 \
        }                                               \
    }                                                   \
    static void test_##name()

using rac::solutions::Item;
using rac::solutions::OperatorFactory;
using rac::solutions::OperatorNode;
using rac::solutions::OperatorPortSchema;
using rac::solutions::OperatorRegistry;
using rac::solutions::SolutionRunner;
using runanywhere::v1::OperatorSpec;
using runanywhere::v1::PipelineSpec;
using runanywhere::v1::SolutionConfig;

bool last_error_detail_contains(const std::string& needle) {
    const char* details = rac_error_get_details();
    return details != nullptr && std::string(details).find(needle) != std::string::npos;
}

OperatorPortSchema make_text_schema(std::vector<std::string> inputs,
                                    std::vector<std::string> outputs) {
    OperatorPortSchema schema;
    schema.input_ports = std::move(inputs);
    schema.output_ports = std::move(outputs);
    for (const auto& port : schema.input_ports) {
        schema.input_port_types.emplace(port, rac::solutions::kPayloadTextUtf8);
    }
    for (const auto& port : schema.output_ports) {
        schema.output_port_types.emplace(port, rac::solutions::kPayloadTextUtf8);
    }
    return schema;
}

OperatorPortSchema make_audio_schema(std::vector<std::string> inputs,
                                     std::vector<std::string> outputs) {
    OperatorPortSchema schema;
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

OperatorPortSchema make_image_schema(std::vector<std::string> inputs,
                                     std::vector<std::string> outputs) {
    OperatorPortSchema schema;
    schema.input_ports = std::move(inputs);
    schema.output_ports = std::move(outputs);
    for (const auto& port : schema.input_ports) {
        schema.input_port_types.emplace(port, rac::solutions::kPayloadImagePng);
    }
    for (const auto& port : schema.output_ports) {
        schema.output_port_types.emplace(port, rac::solutions::kPayloadImagePng);
    }
    return schema;
}

OperatorPortSchema make_embedding_schema(std::vector<std::string> inputs,
                                         std::vector<std::string> outputs) {
    OperatorPortSchema schema;
    schema.input_ports = std::move(inputs);
    schema.output_ports = std::move(outputs);
    for (const auto& port : schema.input_ports) {
        schema.input_port_types.emplace(port, rac::solutions::kPayloadEmbeddingVectorFloat32);
    }
    for (const auto& port : schema.output_ports) {
        schema.output_port_types.emplace(port, rac::solutions::kPayloadEmbeddingVectorFloat32);
    }
    return schema;
}

OperatorPortSchema make_terminal_schema(std::vector<std::string> inputs,
                                        std::vector<std::string> outputs) {
    OperatorPortSchema schema;
    schema.input_ports = std::move(inputs);
    schema.output_ports = std::move(outputs);
    for (const auto& port : schema.input_ports) {
        schema.input_port_types.emplace(port, rac::solutions::kPayloadControlTerminal);
    }
    for (const auto& port : schema.output_ports) {
        schema.output_port_types.emplace(port, rac::solutions::kPayloadControlTerminal);
    }
    return schema;
}

OperatorPortSchema make_sdk_event_schema(std::vector<std::string> inputs,
                                         std::vector<std::string> outputs) {
    OperatorPortSchema schema;
    schema.input_ports = std::move(inputs);
    schema.output_ports = std::move(outputs);
    for (const auto& port : schema.input_ports) {
        schema.input_port_types.emplace(port, rac::solutions::kPayloadSdkEvent);
    }
    for (const auto& port : schema.output_ports) {
        schema.output_port_types.emplace(port, rac::solutions::kPayloadSdkEvent);
    }
    return schema;
}

OperatorPortSchema make_voice_event_schema(std::vector<std::string> inputs,
                                           std::vector<std::string> outputs) {
    OperatorPortSchema schema;
    schema.input_ports = std::move(inputs);
    schema.output_ports = std::move(outputs);
    for (const auto& port : schema.input_ports) {
        schema.input_port_types.emplace(port, rac::solutions::kPayloadVoiceEvent);
    }
    for (const auto& port : schema.output_ports) {
        schema.output_port_types.emplace(port, rac::solutions::kPayloadVoiceEvent);
    }
    return schema;
}

std::string make_pcm_s16le_frame() {
    std::string frame(4, '\0');
    frame[2] = '\x01';
    return frame;
}

std::string make_png_image_bytes() {
    const unsigned char bytes[] = {
        0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au, 0x00u, 0x00u, 0x00u, 0x0Du,
        0x49u, 0x48u, 0x44u, 0x52u, 0x00u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x01u,
        0x08u, 0x06u, 0x00u, 0x00u, 0x00u, 0x1Fu, 0x15u, 0xC4u, 0x89u, 0x00u, 0x00u, 0x00u,
        0x0Au, 0x49u, 0x44u, 0x41u, 0x54u, 0x78u, 0x9Cu, 0x63u, 0x00u, 0x01u, 0x00u, 0x00u,
        0x05u, 0x00u, 0x01u, 0x0Du, 0x0Au, 0x2Du, 0xB4u, 0x00u, 0x00u, 0x00u, 0x00u, 0x49u,
        0x45u, 0x4Eu, 0x44u, 0xAEu, 0x42u, 0x60u, 0x82u,
    };
    return std::string(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

std::string make_sdk_event_bytes() {
    runanywhere::v1::SDKEvent event;
    event.set_id("evt-03e");
    event.set_timestamp_ms(1);
    event.set_category(runanywhere::v1::EVENT_CATEGORY_INITIALIZATION);
    event.set_severity(runanywhere::v1::ERROR_SEVERITY_INFO);
    event.mutable_initialization()->set_stage(runanywhere::v1::INITIALIZATION_STAGE_STARTED);
    std::string bytes;
    if (!event.SerializeToString(&bytes))
        return {};
    return bytes;
}

std::string make_voice_event_bytes() {
    runanywhere::v1::VoiceEvent event;
    event.set_seq(1);
    // timestamp_us -> timestamp_ms (units changed, not just renamed); this
    // test uses a placeholder value of 1 with no downstream unit-dependent
    // arithmetic, so the rename alone is sufficient here.
    event.set_timestamp_ms(1);
    event.set_category(runanywhere::v1::EVENT_CATEGORY_VOICE_AGENT);
    event.set_severity(runanywhere::v1::ERROR_SEVERITY_INFO);
    event.set_component(runanywhere::v1::VOICE_PIPELINE_COMPONENT_AGENT);
    event.mutable_state()->set_previous(runanywhere::v1::PIPELINE_STATE_IDLE);
    event.mutable_state()->set_current(runanywhere::v1::PIPELINE_STATE_STOPPED);
    std::string bytes;
    if (!event.SerializeToString(&bytes))
        return {};
    return bytes;
}

class ForwardNode final : public OperatorNode {
   public:
    explicit ForwardNode(std::string name) : PipelineNode(std::move(name)) {}

   protected:
    void process(Item item, OutputEdge& out) override {
        out.push(std::move(item), this->cancel_token());
    }
};

class RawBytesTextEmitterNode final : public OperatorNode {
   public:
    explicit RawBytesTextEmitterNode(std::string name) : PipelineNode(std::move(name)) {}

   protected:
    void process(Item item, OutputEdge& out) override {
        out.push(Item::typed_bytes(rac::solutions::kPayloadTextUtf8, item.text()),
                 this->cancel_token());
    }
};

class RawBytesAudioEmitterNode final : public OperatorNode {
   public:
    explicit RawBytesAudioEmitterNode(std::string name) : PipelineNode(std::move(name)) {}

   protected:
    void process(Item /*item*/, OutputEdge& out) override {
        out.push(Item::typed_bytes(rac::solutions::kPayloadAudioPcmS16Le, make_pcm_s16le_frame()),
                 this->cancel_token());
    }
};

class RawBytesImageEmitterNode final : public OperatorNode {
   public:
    explicit RawBytesImageEmitterNode(std::string name) : PipelineNode(std::move(name)) {}

   protected:
    void process(Item /*item*/, OutputEdge& out) override {
        out.push(Item::typed_bytes(rac::solutions::kPayloadImagePng, make_png_image_bytes()),
                 this->cancel_token());
    }
};

class RawBytesEmbeddingEmitterNode final : public OperatorNode {
   public:
    explicit RawBytesEmbeddingEmitterNode(std::string name) : PipelineNode(std::move(name)) {}

   protected:
    void process(Item /*item*/, OutputEdge& out) override {
        out.push(
            Item::typed_bytes(rac::solutions::kPayloadEmbeddingVectorFloat32, "raw-float32-bytes"),
            this->cancel_token());
    }
};

class RawBytesSdkEventEmitterNode final : public OperatorNode {
   public:
    explicit RawBytesSdkEventEmitterNode(std::string name) : PipelineNode(std::move(name)) {}

   protected:
    void process(Item /*item*/, OutputEdge& out) override {
        out.push(Item::typed_bytes(rac::solutions::kPayloadSdkEvent, make_sdk_event_bytes()),
                 this->cancel_token());
    }
};

class CountingSinkNode final : public OperatorNode {
   public:
    CountingSinkNode(std::string name, std::shared_ptr<std::atomic<int>> count)
        : PipelineNode(std::move(name)), count_(std::move(count)) {}

   protected:
    void process(Item /*item*/, OutputEdge& /*out*/) override {
        count_->fetch_add(1, std::memory_order_acq_rel);
    }

   private:
    std::shared_ptr<std::atomic<int>> count_;
};

class TextCaptureSinkNode final : public OperatorNode {
   public:
    TextCaptureSinkNode(std::string name, std::shared_ptr<std::string> last)
        : PipelineNode(std::move(name)), last_(std::move(last)) {}

   protected:
    void process(Item item, OutputEdge& /*out*/) override { *last_ = item.text(); }

   private:
    std::shared_ptr<std::string> last_;
};

OperatorFactory make_forward_factory() {
    return [](const OperatorSpec& spec) { return std::make_shared<ForwardNode>(spec.name()); };
}

void cleanup_solution_standins() {
    const char* const kTypes[] = {
        "anomaly_detect", "detect_voice", "embed",      "generate_text",
        "retrieve",       "synthesize",   "transcribe",
    };
    auto& registry = OperatorRegistry::instance();
    for (const char* type : kTypes) {
        registry.unregister_factory(type);
    }
    // `retrieve` ships as a built-in tagged stand-in (see
    // register_builtin_operators). Re-register the built-in so subsequent
    // tests can rely on `has_factory("retrieve") == true`, while any
    // engine-backed or test-time override has been cleared above.
    rac::solutions::register_builtin_operators(registry);
}

class ScopedSolutionStandins {
   public:
    ScopedSolutionStandins() {
        cleanup_solution_standins();

        auto& registry = OperatorRegistry::instance();
        registry.register_factory("detect_voice", make_forward_factory(),
                                  make_text_schema({"in"}, {"out"}));
        registry.register_factory("transcribe", make_forward_factory(),
                                  make_text_schema({"in"}, {"final"}));
        registry.register_factory("generate_text", make_forward_factory(),
                                  make_text_schema({"in"}, {"token"}));
        registry.register_factory("synthesize", make_forward_factory(),
                                  make_text_schema({"in"}, {"out"}));
        registry.register_factory("embed", make_forward_factory(),
                                  make_text_schema({"in"}, {"vec"}));
        registry.register_factory("retrieve", make_forward_factory(),
                                  make_text_schema({"in"}, {"results"}));
    }

    ~ScopedSolutionStandins() { cleanup_solution_standins(); }

    ScopedSolutionStandins(const ScopedSolutionStandins&) = delete;
    ScopedSolutionStandins& operator=(const ScopedSolutionStandins&) = delete;
};

class ScopedTimeSeriesStandins {
   public:
    ScopedTimeSeriesStandins() {
        cleanup_solution_standins();

        auto& registry = OperatorRegistry::instance();
        registry.register_factory("anomaly_detect", make_forward_factory(),
                                  make_text_schema({"in"}, {"out"}));
        registry.register_factory("generate_text", make_forward_factory(),
                                  make_text_schema({"in"}, {"token"}));
    }

    ~ScopedTimeSeriesStandins() { cleanup_solution_standins(); }

    ScopedTimeSeriesStandins(const ScopedTimeSeriesStandins&) = delete;
    ScopedTimeSeriesStandins& operator=(const ScopedTimeSeriesStandins&) = delete;
};

class ScopedFactory {
   public:
    ScopedFactory(std::string type, OperatorFactory factory, OperatorPortSchema ports)
        : type_(std::move(type)) {
        auto& registry = OperatorRegistry::instance();
        registry.unregister_factory(type_);
        registry.register_factory(type_, std::move(factory), std::move(ports));
    }

    ~ScopedFactory() { OperatorRegistry::instance().unregister_factory(type_); }

    ScopedFactory(const ScopedFactory&) = delete;
    ScopedFactory& operator=(const ScopedFactory&) = delete;

   private:
    std::string type_;
};

PipelineSpec make_linear_spec() {
    PipelineSpec spec;
    spec.set_name("run_linear");
    auto* a = spec.add_operators();
    a->set_name("src");
    a->set_type("source");
    auto* b = spec.add_operators();
    b->set_name("mid");
    b->set_type("echo");
    auto* c = spec.add_operators();
    c->set_name("snk");
    c->set_type("sink");
    auto* e1 = spec.add_edges();
    e1->set_from("src.out");
    e1->set_to("mid.in");
    auto* e2 = spec.add_edges();
    e2->set_from("mid.out");
    e2->set_to("snk.in");
    return spec;
}

// ---------------------------------------------------------------------------
// 1. Full lifecycle: start + feed + close + wait.
// ---------------------------------------------------------------------------
TEST(start_feed_close_lifecycle) {
    SolutionRunner runner(make_linear_spec());
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("hello")) == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("world")) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();
    CHECK(!runner.running());
}

// ---------------------------------------------------------------------------
// 2. Double-start returns ALREADY_INITIALIZED.
// ---------------------------------------------------------------------------
TEST(double_start_is_rejected) {
    SolutionRunner runner(make_linear_spec());
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.start() == RAC_ERROR_ALREADY_INITIALIZED);
    runner.close_input();
    runner.wait();
}

// ---------------------------------------------------------------------------
// 3. cancel() fires mid-stream and the scheduler joins.
// ---------------------------------------------------------------------------
TEST(cancel_mid_stream_joins) {
    SolutionRunner runner(make_linear_spec());
    CHECK(runner.start() == RAC_SUCCESS);

    // Feed a few items but never close — the runner should only exit
    // because we cancel.
    for (int i = 0; i < 4; ++i) {
        CHECK(runner.feed(Item::text("item")) == RAC_SUCCESS);
    }
    runner.cancel();

    // Wait should return within a bounded time (cancellation deadline
    // in the graph runtime is ~50ms).
    auto start = std::chrono::steady_clock::now();
    runner.wait();
    auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < std::chrono::seconds(5));
    CHECK(!runner.running());
}

// ---------------------------------------------------------------------------
// 4. feed() before start is a user error.
// ---------------------------------------------------------------------------
TEST(feed_before_start_fails) {
    SolutionRunner runner(make_linear_spec());
    CHECK(runner.feed(Item::text("x")) == RAC_ERROR_COMPONENT_NOT_READY);
}

// ---------------------------------------------------------------------------
// 5. feed() enforces the root input payload type metadata.
// ---------------------------------------------------------------------------
TEST(feed_payload_type_mismatch_is_rejected) {
    OperatorPortSchema audio_ports;
    audio_ports.input_ports = {"in"};
    audio_ports.output_ports = {"out"};
    audio_ports.input_port_types.emplace("in", rac::solutions::kPayloadAudioPcmS16Le);
    audio_ports.output_port_types.emplace("out", rac::solutions::kPayloadAudioPcmS16Le);

    ScopedFactory audio("cpp_graph_02a_audio_forward", make_forward_factory(),
                        std::move(audio_ports));

    PipelineSpec spec;
    spec.set_name("audio_feed_contract");
    auto* op = spec.add_operators();
    op->set_name("audio");
    op->set_type("cpp_graph_02a_audio_forward");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("not-audio")) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("root input payload type"));
    CHECK(runner.feed(Item::text("mislabeled-audio", rac::solutions::kPayloadAudioPcmS16Le)) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("payload body contract"));
    CHECK(runner.feed(Item::typed_bytes(rac::solutions::kPayloadAudioPcmS16Le,
                                        make_pcm_s16le_frame())) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("bytes.raw"));
    CHECK(runner.feed(Item::audio_pcm_s16le(std::string(1, '\0'))) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("partial 16-bit sample"));
    CHECK(runner.feed(Item::audio_pcm_s16le(make_pcm_s16le_frame())) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();
}

TEST(feed_image_payload_body_contract_is_enforced) {
    ScopedFactory image("cpp_graph_03c_image_forward", make_forward_factory(),
                        make_image_schema({"in"}, {"out"}));

    PipelineSpec spec;
    spec.set_name("image_feed_contract");
    auto* op = spec.add_operators();
    op->set_name("image");
    op->set_type("cpp_graph_03c_image_forward");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("not-image")) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("root input payload type"));
    CHECK(runner.feed(Item::text("mislabeled-image", rac::solutions::kPayloadImagePng)) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("payload body contract"));
    CHECK(last_error_detail_contains("text.utf8"));
    CHECK(runner.feed(Item::typed_bytes(rac::solutions::kPayloadImagePng,
                                        make_png_image_bytes())) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("bytes.raw"));
    CHECK(runner.feed(Item::image_bytes(std::string{})) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("image.bytes"));
    CHECK(runner.feed(Item::image_bytes("not-a-png")) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("PNG signature"));
    CHECK(
        runner.feed(Item::image_bytes(make_png_image_bytes(), rac::solutions::kPayloadTextUtf8)) ==
        RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("image.bytes"));
    CHECK(last_error_detail_contains("text.utf8"));
    CHECK(runner.feed(Item::image_bytes(make_png_image_bytes())) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();
}

TEST(feed_text_payload_requires_text_body) {
    SolutionRunner runner(make_linear_spec());
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::typed_bytes(rac::solutions::kPayloadTextUtf8, "raw bytes")) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("payload body contract"));
    CHECK(last_error_detail_contains("bytes.raw"));
    CHECK(runner.feed(Item::text("typed text")) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();
}

TEST(feed_embedding_payload_body_contract_is_enforced) {
    ScopedFactory embedding("cpp_graph_03d_embedding_forward", make_forward_factory(),
                            make_embedding_schema({"in"}, {"vec"}));

    PipelineSpec spec;
    spec.set_name("embedding_feed_contract");
    auto* op = spec.add_operators();
    op->set_name("embed");
    op->set_type("cpp_graph_03d_embedding_forward");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("not-embedding")) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("root input payload type"));
    CHECK(runner.feed(
              Item::text("mislabeled-embedding", rac::solutions::kPayloadEmbeddingVectorFloat32)) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("payload body contract"));
    CHECK(last_error_detail_contains("text.utf8"));
    CHECK(runner.feed(Item::typed_bytes(rac::solutions::kPayloadEmbeddingVectorFloat32,
                                        "raw-float32-bytes")) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("bytes.raw"));
    CHECK(runner.feed(Item::embedding_vector(std::vector<float>{})) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("embedding.vector"));
    CHECK(last_error_detail_contains("empty"));

    auto misaligned = Item::embedding_vector(std::vector<float>{0.1f, 0.2f});
    misaligned.embedding_vector_body.element_count = 3;
    CHECK(runner.feed(std::move(misaligned)) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("misaligned"));
    CHECK(last_error_detail_contains("element count"));

    auto wrong_element_type = Item::embedding_vector(std::vector<float>{0.1f});
    wrong_element_type.embedding_vector_body.element_type_id = "float16";
    CHECK(runner.feed(std::move(wrong_element_type)) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("element type"));
    CHECK(last_error_detail_contains("float16"));

    CHECK(runner.feed(
              Item::embedding_vector(std::vector<float>{0.1f}, rac::solutions::kPayloadTextUtf8)) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("embedding.vector"));
    CHECK(last_error_detail_contains("text.utf8"));

    CHECK(runner.feed(Item::embedding_vector(std::vector<float>{0.1f, -0.2f, 0.3f})) ==
          RAC_SUCCESS);
    runner.close_input();
    runner.wait();
}

TEST(feed_terminal_control_payload_body_contract_is_enforced) {
    ScopedFactory terminal("cpp_graph_03e_terminal_forward", make_forward_factory(),
                           make_terminal_schema({"in"}, {"out"}));

    PipelineSpec spec;
    spec.set_name("terminal_feed_contract");
    auto* op = spec.add_operators();
    op->set_name("terminal");
    op->set_type("cpp_graph_03e_terminal_forward");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("not-terminal")) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("root input payload type"));
    CHECK(runner.feed(Item::text("mislabeled-terminal", rac::solutions::kPayloadControlTerminal)) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("payload body contract"));
    CHECK(last_error_detail_contains("text.utf8"));
    CHECK(runner.feed(Item::typed_bytes(rac::solutions::kPayloadControlTerminal, "done")) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("bytes.raw"));
    CHECK(runner.feed(Item::control_signal(rac::solutions::PayloadControlSignalKind::Cancellation,
                                           "cancel", 0, rac::solutions::kPayloadControlTerminal)) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("control.signal"));
    CHECK(last_error_detail_contains(rac::solutions::kPayloadControlCancellation));
    CHECK(runner.feed(Item::terminal_control("done")) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();
}

TEST(feed_event_payload_body_contracts_are_enforced) {
    const std::string sdk_event = make_sdk_event_bytes();
    const std::string voice_event = make_voice_event_bytes();
    CHECK(!sdk_event.empty());
    CHECK(!voice_event.empty());

    ScopedFactory sdk_forward("cpp_graph_03e_sdk_event_forward", make_forward_factory(),
                              make_sdk_event_schema({"in"}, {"out"}));
    PipelineSpec sdk_spec;
    sdk_spec.set_name("sdk_event_feed_contract");
    auto* sdk_op = sdk_spec.add_operators();
    sdk_op->set_name("event");
    sdk_op->set_type("cpp_graph_03e_sdk_event_forward");

    SolutionRunner sdk_runner(sdk_spec);
    CHECK(sdk_runner.start() == RAC_SUCCESS);
    CHECK(sdk_runner.feed(Item::typed_bytes(rac::solutions::kPayloadSdkEvent, sdk_event)) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("bytes.raw"));
    CHECK(sdk_runner.feed(Item::sdk_event_proto("not-proto")) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("SDKEvent"));
    CHECK(last_error_detail_contains("decode"));

    runanywhere::v1::SDKEvent no_oneof;
    no_oneof.set_id("evt-no-oneof");
    std::string no_oneof_bytes;
    CHECK(no_oneof.SerializeToString(&no_oneof_bytes));
    CHECK(sdk_runner.feed(Item::sdk_event_proto(no_oneof_bytes)) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("no SDKEvent oneof payload"));

    CHECK(sdk_runner.feed(Item::sdk_event_proto(sdk_event, rac::solutions::kPayloadVoiceEvent)) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("proto.runanywhere.v1.SDKEvent"));
    CHECK(last_error_detail_contains(rac::solutions::kPayloadVoiceEvent));
    CHECK(sdk_runner.feed(Item::sdk_event_proto(sdk_event)) == RAC_SUCCESS);
    sdk_runner.close_input();
    sdk_runner.wait();

    ScopedFactory voice_forward("cpp_graph_03e_voice_event_forward", make_forward_factory(),
                                make_voice_event_schema({"in"}, {"out"}));
    PipelineSpec voice_spec;
    voice_spec.set_name("voice_event_feed_contract");
    auto* voice_op = voice_spec.add_operators();
    voice_op->set_name("event");
    voice_op->set_type("cpp_graph_03e_voice_event_forward");

    SolutionRunner voice_runner(voice_spec);
    CHECK(voice_runner.start() == RAC_SUCCESS);
    CHECK(voice_runner.feed(Item::typed_bytes(rac::solutions::kPayloadVoiceEvent, voice_event)) ==
          RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("bytes.raw"));
    CHECK(voice_runner.feed(Item::voice_event_proto("not-proto")) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("VoiceEvent"));
    CHECK(last_error_detail_contains("decode"));
    CHECK(voice_runner.feed(Item::voice_event_proto(
              voice_event, rac::solutions::kPayloadSdkEvent)) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(last_error_detail_contains("proto.runanywhere.v1.VoiceEvent"));
    CHECK(last_error_detail_contains(rac::solutions::kPayloadSdkEvent));
    CHECK(voice_runner.feed(Item::voice_event_proto(voice_event)) == RAC_SUCCESS);
    voice_runner.close_input();
    voice_runner.wait();
}

TEST(operator_emitted_text_type_with_raw_bytes_body_is_rejected) {
    auto seen = std::make_shared<std::atomic<int>>(0);
    ScopedFactory bad(
        "cpp_graph_03a_raw_bytes_text_emitter",
        [](const OperatorSpec& spec) {
            return std::make_shared<RawBytesTextEmitterNode>(spec.name());
        },
        make_text_schema({"in"}, {"out"}));
    ScopedFactory sink(
        "cpp_graph_03a_counting_sink",
        [seen](const OperatorSpec& spec) {
            return std::make_shared<CountingSinkNode>(spec.name(), seen);
        },
        make_text_schema({"in"}, {}));

    PipelineSpec spec;
    spec.set_name("operator_body_contract");
    auto* src = spec.add_operators();
    src->set_name("src");
    src->set_type("source");
    auto* bad_op = spec.add_operators();
    bad_op->set_name("bad");
    bad_op->set_type("cpp_graph_03a_raw_bytes_text_emitter");
    auto* snk = spec.add_operators();
    snk->set_name("sink");
    snk->set_type("cpp_graph_03a_counting_sink");
    auto* e1 = spec.add_edges();
    e1->set_from("src.out");
    e1->set_to("bad.in");
    auto* e2 = spec.add_edges();
    e2->set_from("bad.out");
    e2->set_to("sink.in");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("typed text")) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();

    CHECK(seen->load(std::memory_order_acquire) == 0);
}

TEST(operator_emitted_audio_type_with_raw_bytes_body_is_rejected) {
    auto seen = std::make_shared<std::atomic<int>>(0);
    ScopedFactory bad(
        "cpp_graph_03b_raw_bytes_audio_emitter",
        [](const OperatorSpec& spec) {
            return std::make_shared<RawBytesAudioEmitterNode>(spec.name());
        },
        OperatorPortSchema{
            {"in"},
            {"audio"},
            {{"in", rac::solutions::kPayloadTextUtf8}},
            {{"audio", rac::solutions::kPayloadAudioPcmS16Le}},
        });
    ScopedFactory sink(
        "cpp_graph_03b_audio_counting_sink",
        [seen](const OperatorSpec& spec) {
            return std::make_shared<CountingSinkNode>(spec.name(), seen);
        },
        make_audio_schema({"audio"}, {}));

    PipelineSpec spec;
    spec.set_name("operator_audio_body_contract");
    auto* src = spec.add_operators();
    src->set_name("src");
    src->set_type("source");
    auto* bad_op = spec.add_operators();
    bad_op->set_name("bad");
    bad_op->set_type("cpp_graph_03b_raw_bytes_audio_emitter");
    auto* snk = spec.add_operators();
    snk->set_name("sink");
    snk->set_type("cpp_graph_03b_audio_counting_sink");
    auto* e1 = spec.add_edges();
    e1->set_from("src.out");
    e1->set_to("bad.in");
    auto* e2 = spec.add_edges();
    e2->set_from("bad.audio");
    e2->set_to("sink.audio");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("typed text")) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();

    CHECK(seen->load(std::memory_order_acquire) == 0);
}

TEST(operator_emitted_image_type_with_raw_bytes_body_is_rejected) {
    auto seen = std::make_shared<std::atomic<int>>(0);
    ScopedFactory bad(
        "cpp_graph_03c_raw_bytes_image_emitter",
        [](const OperatorSpec& spec) {
            return std::make_shared<RawBytesImageEmitterNode>(spec.name());
        },
        OperatorPortSchema{
            {"in"},
            {"image"},
            {{"in", rac::solutions::kPayloadTextUtf8}},
            {{"image", rac::solutions::kPayloadImagePng}},
        });
    ScopedFactory sink(
        "cpp_graph_03c_image_counting_sink",
        [seen](const OperatorSpec& spec) {
            return std::make_shared<CountingSinkNode>(spec.name(), seen);
        },
        make_image_schema({"image"}, {}));

    PipelineSpec spec;
    spec.set_name("operator_image_body_contract");
    auto* src = spec.add_operators();
    src->set_name("src");
    src->set_type("source");
    auto* bad_op = spec.add_operators();
    bad_op->set_name("bad");
    bad_op->set_type("cpp_graph_03c_raw_bytes_image_emitter");
    auto* snk = spec.add_operators();
    snk->set_name("sink");
    snk->set_type("cpp_graph_03c_image_counting_sink");
    auto* e1 = spec.add_edges();
    e1->set_from("src.out");
    e1->set_to("bad.in");
    auto* e2 = spec.add_edges();
    e2->set_from("bad.image");
    e2->set_to("sink.image");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("typed text")) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();

    CHECK(seen->load(std::memory_order_acquire) == 0);
}

TEST(operator_emitted_embedding_type_with_raw_bytes_body_is_rejected) {
    auto seen = std::make_shared<std::atomic<int>>(0);
    ScopedFactory bad(
        "cpp_graph_03d_raw_bytes_embedding_emitter",
        [](const OperatorSpec& spec) {
            return std::make_shared<RawBytesEmbeddingEmitterNode>(spec.name());
        },
        OperatorPortSchema{
            {"in"},
            {"vec"},
            {{"in", rac::solutions::kPayloadTextUtf8}},
            {{"vec", rac::solutions::kPayloadEmbeddingVectorFloat32}},
        });
    ScopedFactory sink(
        "cpp_graph_03d_embedding_counting_sink",
        [seen](const OperatorSpec& spec) {
            return std::make_shared<CountingSinkNode>(spec.name(), seen);
        },
        make_embedding_schema({"vec"}, {}));

    PipelineSpec spec;
    spec.set_name("operator_embedding_body_contract");
    auto* src = spec.add_operators();
    src->set_name("src");
    src->set_type("source");
    auto* bad_op = spec.add_operators();
    bad_op->set_name("bad");
    bad_op->set_type("cpp_graph_03d_raw_bytes_embedding_emitter");
    auto* snk = spec.add_operators();
    snk->set_name("sink");
    snk->set_type("cpp_graph_03d_embedding_counting_sink");
    auto* e1 = spec.add_edges();
    e1->set_from("src.out");
    e1->set_to("bad.in");
    auto* e2 = spec.add_edges();
    e2->set_from("bad.vec");
    e2->set_to("sink.vec");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("typed text")) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();

    CHECK(seen->load(std::memory_order_acquire) == 0);
}

TEST(operator_emitted_sdk_event_type_with_raw_bytes_body_is_rejected) {
    auto seen = std::make_shared<std::atomic<int>>(0);
    ScopedFactory bad(
        "cpp_graph_03e_raw_bytes_sdk_event_emitter",
        [](const OperatorSpec& spec) {
            return std::make_shared<RawBytesSdkEventEmitterNode>(spec.name());
        },
        OperatorPortSchema{
            {"in"},
            {"event"},
            {{"in", rac::solutions::kPayloadTextUtf8}},
            {{"event", rac::solutions::kPayloadSdkEvent}},
        });
    ScopedFactory sink(
        "cpp_graph_03e_sdk_event_counting_sink",
        [seen](const OperatorSpec& spec) {
            return std::make_shared<CountingSinkNode>(spec.name(), seen);
        },
        make_sdk_event_schema({"event"}, {}));

    PipelineSpec spec;
    spec.set_name("operator_sdk_event_body_contract");
    auto* src = spec.add_operators();
    src->set_name("src");
    src->set_type("source");
    auto* bad_op = spec.add_operators();
    bad_op->set_name("bad");
    bad_op->set_type("cpp_graph_03e_raw_bytes_sdk_event_emitter");
    auto* snk = spec.add_operators();
    snk->set_name("sink");
    snk->set_type("cpp_graph_03e_sdk_event_counting_sink");
    auto* e1 = spec.add_edges();
    e1->set_from("src.out");
    e1->set_to("bad.in");
    auto* e2 = spec.add_edges();
    e2->set_from("bad.event");
    e2->set_to("sink.event");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("typed text")) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();

    CHECK(seen->load(std::memory_order_acquire) == 0);
}

// ---------------------------------------------------------------------------
// 6. SolutionConfig (VoiceAgent) exposes missing real operator factories.
// ---------------------------------------------------------------------------
TEST(voice_agent_solution_without_real_factories_is_unavailable) {
    cleanup_solution_standins();

    SolutionConfig cfg;
    auto* va = cfg.mutable_voice_agent();
    va->set_llm_model_id("qwen3-4b");
    va->set_stt_model_id("whisper");
    va->set_tts_model_id("kokoro");
    va->set_vad_model_id("silero");

    SolutionRunner runner(cfg);
    CHECK(runner.start() == RAC_ERROR_FEATURE_NOT_AVAILABLE);
    CHECK(last_error_detail_contains("detect_voice"));
    CHECK(last_error_detail_contains("explicit stand-in factory"));
}

// ---------------------------------------------------------------------------
// 6. SolutionConfig (RAG) exposes missing real operator factories.
// ---------------------------------------------------------------------------
TEST(rag_solution_without_real_factories_is_unavailable) {
    cleanup_solution_standins();

    SolutionConfig cfg;
    auto* rag = cfg.mutable_rag();
    rag->set_embed_model_id("bge-small");
    rag->set_llm_model_id("qwen3-4b");
    rag->set_retrieve_k(12);

    SolutionRunner runner(cfg);
    CHECK(runner.start() == RAC_ERROR_FEATURE_NOT_AVAILABLE);
    // RAG solution graph now expands to: query(source) → retrieve →
    // context_build → llm(generate_text). `retrieve` and `context_build` are
    // built-in stand-ins (so they have factories), `generate_text` is the
    // first engine-backed operator with no real or stand-in factory after
    // cleanup_solution_standins(), so it surfaces the FEATURE_NOT_AVAILABLE
    // diagnostic.
    CHECK(last_error_detail_contains("generate_text"));
    CHECK(last_error_detail_contains("explicit stand-in factory"));
}

// ---------------------------------------------------------------------------
// 7. SolutionConfig (TimeSeries) reaches anomaly_detect after built-in window.
// ---------------------------------------------------------------------------
TEST(time_series_solution_without_anomaly_factory_reaches_anomaly_detect) {
    cleanup_solution_standins();

    SolutionConfig cfg;
    auto* ts = cfg.mutable_time_series();
    ts->set_anomaly_model_id("isolation-forest");
    ts->set_llm_model_id("qwen3-4b");
    ts->set_window_size(3);
    ts->set_stride(1);

    SolutionRunner runner(cfg);
    CHECK(runner.start() == RAC_ERROR_FEATURE_NOT_AVAILABLE);
    CHECK(last_error_detail_contains("anomaly_detect"));
    CHECK(last_error_detail_contains("explicit stand-in factory"));
    CHECK(!last_error_detail_contains("window"));
}

// ---------------------------------------------------------------------------
// 8. SolutionConfig (TimeSeries) compiles/runs without a window stand-in.
// ---------------------------------------------------------------------------
TEST(time_series_solution_compiles_with_builtin_window) {
    ScopedTimeSeriesStandins standins;

    SolutionConfig cfg;
    auto* ts = cfg.mutable_time_series();
    ts->set_anomaly_model_id("isolation-forest");
    ts->set_llm_model_id("qwen3-4b");
    ts->set_window_size(2);
    ts->set_stride(1);

    SolutionRunner runner(cfg);
    CHECK(runner.start() == RAC_SUCCESS);
    const auto& spec = runner.spec();
    CHECK(spec.operators_size() == 5);
    CHECK(spec.edges_size() == 4);
    CHECK(runner.feed(Item::text("1")) == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("2")) == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("3")) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();
}

// ---------------------------------------------------------------------------
// 8.1. Portable RAG prompt assembly has a real built-in context_build op.
// ---------------------------------------------------------------------------
TEST(context_build_builtin_applies_prompt_template) {
    auto captured = std::make_shared<std::string>();
    ScopedFactory capture(
        "cpp_solution_context_capture_sink",
        [captured](const OperatorSpec& spec) {
            return std::make_shared<TextCaptureSinkNode>(spec.name(), captured);
        },
        make_text_schema({"in"}, {}));

    PipelineSpec spec;
    spec.set_name("context_build_builtin");
    auto* src = spec.add_operators();
    src->set_name("src");
    src->set_type("source");
    auto* ctx = spec.add_operators();
    ctx->set_name("context");
    ctx->set_type("context_build");
    (*ctx->mutable_params())["prompt_template"] = "Context:\n{context}\nQuestion:{question}";
    auto* snk = spec.add_operators();
    snk->set_name("sink");
    snk->set_type("cpp_solution_context_capture_sink");
    auto* e1 = spec.add_edges();
    e1->set_from("src.out");
    e1->set_to("context.in");
    auto* e2 = spec.add_edges();
    e2->set_from("context.out");
    e2->set_to("sink.in");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("retrieved chunk")) == RAC_SUCCESS);
    runner.close_input();
    runner.wait();

    CHECK(*captured == "Context:\nretrieved chunk\nQuestion:retrieved chunk");
}

// ---------------------------------------------------------------------------
// 9. SolutionConfig (VoiceAgent) expands + compiles with explicit stand-ins.
// ---------------------------------------------------------------------------
TEST(voice_agent_solution_compiles) {
    ScopedSolutionStandins standins;

    SolutionConfig cfg;
    auto* va = cfg.mutable_voice_agent();
    va->set_llm_model_id("qwen3-4b");
    va->set_stt_model_id("whisper");
    va->set_tts_model_id("kokoro");
    va->set_vad_model_id("silero");

    SolutionRunner runner(cfg);
    CHECK(runner.start() == RAC_SUCCESS);
    // Confirm the expanded spec has the expected topology.
    const auto& spec = runner.spec();
    CHECK(spec.operators_size() == 4);
    CHECK(spec.edges_size() == 3);
    runner.close_input();
    runner.wait();
}

// ---------------------------------------------------------------------------
// 9b. An explicit temperature of 0.0 is greedy decoding. llm_options.proto
//     documents it as "honoured as an explicit request", so it has to reach
//     the llm operator instead of looking identical to an unset field.
// ---------------------------------------------------------------------------
TEST(voice_agent_explicit_zero_temperature_reaches_llm_operator) {
    SolutionConfig cfg;
    auto* va = cfg.mutable_voice_agent();
    va->set_llm_model_id("qwen3-4b");
    va->set_stt_model_id("whisper");
    va->set_tts_model_id("kokoro");
    va->set_vad_model_id("silero");
    va->mutable_generation()->set_temperature(0.0f);

    runanywhere::v1::PipelineSpec spec;
    CHECK(rac::solutions::convert_solution_to_pipeline(cfg, &spec) == RAC_SUCCESS);

    const runanywhere::v1::OperatorSpec* llm = nullptr;
    for (const auto& op : spec.operators()) {
        if (op.name() == "llm") {
            llm = &op;
            break;
        }
    }
    CHECK(llm != nullptr);
    if (llm == nullptr) {
        return;
    }
    const auto it = llm->params().find("temperature");
    CHECK(it != llm->params().end());
    if (it != llm->params().end()) {
        CHECK(std::stof(it->second) == 0.0f);
    }
}

// ---------------------------------------------------------------------------
// 10. SolutionConfig (RAG) expands + compiles with explicit stand-ins.
//     Topology: query (source) → retrieve → context → llm. The retrieve
//     operator owns the embedding lookup via the host-supplied RAG
//     session handle, so the L5 graph carries 4 operators + 3 edges.
// ---------------------------------------------------------------------------
TEST(rag_solution_compiles) {
    ScopedSolutionStandins standins;

    SolutionConfig cfg;
    auto* rag = cfg.mutable_rag();
    rag->set_embed_model_id("bge-small");
    rag->set_llm_model_id("qwen3-4b");
    rag->set_retrieve_k(12);

    SolutionRunner runner(cfg);
    CHECK(runner.start() == RAC_SUCCESS);
    const auto& spec = runner.spec();
    CHECK(spec.operators_size() == 4);
    CHECK(spec.edges_size() == 3);
    runner.close_input();
    runner.wait();
}

// ---------------------------------------------------------------------------
// 10a. An unknown rag.vector_store token fails at load time instead of being
//      dropped as if the key were absent (issue #1114).
// ---------------------------------------------------------------------------
TEST(rag_yaml_unknown_vector_store_is_a_load_error) {
    SolutionConfig typo_store_cfg;
    rac_error_clear_details();
    CHECK(rac::solutions::load_solution_from_yaml("rag:\n"
                                                  "  embed_model_id: \"bge-small\"\n"
                                                  "  vector_store: usearchh\n",
                                                  &typo_store_cfg) == RAC_ERROR_INVALID_FORMAT);
    const char* typo_details = rac_error_get_details();
    CHECK(typo_details != nullptr &&
          std::string(typo_details).find("usearchh") != std::string::npos);

    SolutionConfig usearch_cfg;
    CHECK(rac::solutions::load_solution_from_yaml("rag:\n"
                                                  "  embed_model_id: \"bge-small\"\n"
                                                  "  vector_store: usearch\n",
                                                  &usearch_cfg) == RAC_SUCCESS);
    CHECK(usearch_cfg.rag().vector_store() == runanywhere::v1::VECTOR_STORE_USEARCH);
}

// ---------------------------------------------------------------------------
// 10b. RAG retrieval tuning knobs reach the graph.
//      config_loader.cpp parses vector_store / bm25_k1 / bm25_b / rrf_k out of
//      the solution YAML. vector_store is the sharpest of the four: dropping
//      it while forwarding vector_store_path splits one setting in half.
// ---------------------------------------------------------------------------
TEST(rag_retrieval_params_reach_the_retrieve_operator) {
    ScopedSolutionStandins standins;

    SolutionConfig cfg;
    auto* rag = cfg.mutable_rag();
    rag->set_embed_model_id("bge-small");
    rag->set_llm_model_id("qwen3-4b");
    rag->set_vector_store(runanywhere::v1::VECTOR_STORE_USEARCH);
    rag->set_vector_store_path("/tmp/store");
    rag->set_bm25_k1(1.5f);
    rag->set_bm25_b(0.6f);
    rag->set_rrf_k(30);

    SolutionRunner runner(cfg);
    CHECK(runner.start() == RAC_SUCCESS);

    const runanywhere::v1::OperatorSpec* retrieve = nullptr;
    for (const auto& op : runner.spec().operators()) {
        if (op.name() == "retrieve")
            retrieve = &op;
    }
    CHECK(retrieve != nullptr);
    const auto& params = retrieve->params();
    // The path was already forwarded; assert it and the type travel together.
    const auto path = params.find("vector_store_path");
    CHECK(path != params.end());
    CHECK(path->second == "/tmp/store");
    const auto store = params.find("vector_store");
    CHECK(store != params.end());
    CHECK(store->second == "VECTOR_STORE_USEARCH");
    // Values, not just presence: a converter that forwarded the wrong number
    // would satisfy a presence-only check. Floats travel as classic-locale text
    // that round-trips exactly, which is what the retrieve operator parses.
    const auto parse_float = [](const std::string& text) {
        std::istringstream stream(text);
        stream.imbue(std::locale::classic());
        float value = -1.0f;
        stream >> value;
        return value;
    };
    const auto bm25_k1 = params.find("bm25_k1");
    CHECK(bm25_k1 != params.end());
    CHECK(bm25_k1->second == "1.5");
    const auto bm25_b = params.find("bm25_b");
    CHECK(bm25_b != params.end());
    CHECK(bm25_b->second.find(',') == std::string::npos);
    CHECK(parse_float(bm25_b->second) == 0.6f);
    const auto rrf = params.find("rrf_k");
    CHECK(rrf != params.end());
    CHECK(rrf->second == "30");

    runner.close_input();
    runner.wait();
}

// ---------------------------------------------------------------------------
// 10c. An explicit solution-YAML zero reaches the retrieve operator instead of
//      collapsing into "unset" (issue #1076), and garbage fails at load time.
// ---------------------------------------------------------------------------
TEST(rag_yaml_explicit_zero_tuning_reaches_the_retrieve_operator) {
    ScopedSolutionStandins standins;

    SolutionConfig cfg;
    CHECK(rac::solutions::load_solution_from_yaml("rag:\n"
                                                  "  embed_model_id: \"bge-small\"\n"
                                                  "  llm_model_id: \"qwen3-4b\"\n"
                                                  "  bm25_k1: 0\n"
                                                  "  bm25_b: 0\n"
                                                  "  rrf_k: 0\n",
                                                  &cfg) == RAC_SUCCESS);
    CHECK(cfg.rag().has_bm25_k1() && cfg.rag().has_bm25_b() && cfg.rag().has_rrf_k());

    SolutionRunner runner(cfg);
    CHECK(runner.start() == RAC_SUCCESS);
    const runanywhere::v1::OperatorSpec* retrieve = nullptr;
    for (const auto& op : runner.spec().operators()) {
        if (op.name() == "retrieve")
            retrieve = &op;
    }
    CHECK(retrieve != nullptr);
    if (retrieve != nullptr) {
        // Present, so the operator's "> 0" guard sees bm25_k1/rrf_k and rejects them,
        // and bm25_b = 0 (no length normalization) is honored instead of dropped.
        const auto& params = retrieve->params();
        CHECK(params.count("bm25_k1") == 1 && params.at("bm25_k1") == "0");
        CHECK(params.count("bm25_b") == 1 && params.at("bm25_b") == "0");
        CHECK(params.count("rrf_k") == 1 && params.at("rrf_k") == "0");
    }
    runner.close_input();
    runner.wait();

    // An unset key still means "session default": nothing is forwarded.
    SolutionConfig defaults_cfg;
    CHECK(rac::solutions::load_solution_from_yaml("rag:\n"
                                                  "  embed_model_id: \"bge-small\"\n"
                                                  "  llm_model_id: \"qwen3-4b\"\n",
                                                  &defaults_cfg) == RAC_SUCCESS);
    CHECK(!defaults_cfg.rag().has_bm25_k1() && !defaults_cfg.rag().has_bm25_b() &&
          !defaults_cfg.rag().has_rrf_k());
    SolutionRunner defaults_runner(defaults_cfg);
    CHECK(defaults_runner.start() == RAC_SUCCESS);
    bool saw_default_retrieve = false;
    for (const auto& op : defaults_runner.spec().operators()) {
        if (op.name() != "retrieve")
            continue;
        saw_default_retrieve = true;
        CHECK(op.params().count("bm25_k1") == 0);
        CHECK(op.params().count("bm25_b") == 0);
        CHECK(op.params().count("rrf_k") == 0);
    }
    CHECK(saw_default_retrieve);
    defaults_runner.close_input();
    defaults_runner.wait();

    // Garbage used to become 0 through to_float(); it is a load error now.
    SolutionConfig garbage_cfg;
    rac_error_clear_details();
    CHECK(rac::solutions::load_solution_from_yaml("rag:\n"
                                                  "  embed_model_id: \"bge-small\"\n"
                                                  "  bm25_b: \"abc\"\n",
                                                  &garbage_cfg) == RAC_ERROR_INVALID_FORMAT);
    const char* details = rac_error_get_details();
    CHECK(details != nullptr && std::string(details).find("rag.bm25_b") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 11. C ABI end-to-end: proto-bytes path.
// ---------------------------------------------------------------------------
TEST(c_abi_proto_bytes_lifecycle) {
    ScopedSolutionStandins standins;

    SolutionConfig cfg;
    auto* rag = cfg.mutable_rag();
    rag->set_embed_model_id("bge-small");
    rag->set_llm_model_id("qwen3-4b");
    rag->set_retrieve_k(8);

    std::string buf;
    CHECK(cfg.SerializeToString(&buf));

    rac_solution_handle_t h = nullptr;
    rac_result_t st = rac_solution_create_from_proto(buf.data(), buf.size(), &h);
    CHECK(st == RAC_SUCCESS);
    CHECK(h != nullptr);

    CHECK(rac_solution_start(h) == RAC_SUCCESS);
    CHECK(rac_solution_feed(h, "why is the sky blue?") == RAC_SUCCESS);
    CHECK(rac_solution_close_input(h) == RAC_SUCCESS);
    rac_solution_destroy(h);
}

// ---------------------------------------------------------------------------
// 11a. A failing call reports its own error detail, never one an earlier call left behind.
// ---------------------------------------------------------------------------
TEST(c_abi_failure_does_not_report_an_older_error_detail) {
    ScopedSolutionStandins standins;

    rac_solution_handle_t h = nullptr;
    CHECK(rac_solution_create_from_yaml("rag:\n"
                                        "  embed_model_id: \"bge-small\"\n"
                                        "  llm_model_id: \"qwen3-4b\"\n",
                                        &h) == RAC_SUCCESS);
    CHECK(rac_solution_start(h) == RAC_SUCCESS);

    rac_solution_handle_t refused = nullptr;
    CHECK(rac_solution_create_from_yaml("rag:\n"
                                        "  embed_model_id: \"bge-small\"\n"
                                        "  bm25_b: \"abc\"\n",
                                        &refused) == RAC_ERROR_INVALID_FORMAT);
    CHECK(rac_error_get_details() != nullptr);

    // Starting twice fails without a detail of its own.
    CHECK(rac_solution_start(h) == RAC_ERROR_ALREADY_INITIALIZED);
    CHECK(rac_error_get_details() == nullptr);

    rac_solution_destroy(h);

    // A config that could not be converted is reported by start, with the reason found earlier.
    rac_solution_handle_t unset = nullptr;
    CHECK(rac_solution_create_from_proto("", 0, &unset) == RAC_SUCCESS);
    CHECK(rac_solution_start(unset) == RAC_ERROR_INVALID_CONFIGURATION);
    const char* details = rac_error_get_details();
    CHECK(details != nullptr && std::string(details) == "SolutionConfig oneof is unset");
    rac_solution_destroy(unset);
}

// ---------------------------------------------------------------------------
// 11b. VoiceAgent barge-in knobs reach the graph.
//     config_loader.cpp parses enable_barge_in / barge_in_threshold_ms out of
//     the solution YAML, so the expansion has to carry them onto an operator
//     or a caller's setting stops at the proto. Explicit false is the case
//     that matters: it is the only way to turn barge-in off, and it is
//     indistinguishable from "unset" unless presence is honoured.
// ---------------------------------------------------------------------------
TEST(voice_agent_barge_in_params_reach_the_vad_operator) {
    ScopedSolutionStandins standins;

    SolutionConfig cfg;
    auto* va = cfg.mutable_voice_agent();
    va->set_llm_model_id("qwen3-4b");
    va->set_stt_model_id("whisper");
    va->set_tts_model_id("kokoro");
    va->set_vad_model_id("silero");
    va->set_enable_barge_in(false);
    va->set_barge_in_threshold_ms(250);
    va->mutable_generation()->mutable_reasoning()->set_include_in_output(true);

    SolutionRunner runner(cfg);
    CHECK(runner.start() == RAC_SUCCESS);
    const auto& spec = runner.spec();

    const runanywhere::v1::OperatorSpec* vad = nullptr;
    for (const auto& op : spec.operators()) {
        if (op.name() == "vad")
            vad = &op;
    }
    CHECK(vad != nullptr);
    const auto& params = vad->params();
    const auto enabled = params.find("enable_barge_in");
    CHECK(enabled != params.end());
    CHECK(enabled->second == "false");
    const auto threshold = params.find("barge_in_threshold_ms");
    CHECK(threshold != params.end());
    CHECK(threshold->second == "250");

    // emit_thoughts rides `generation.reasoning`, which was the other knob the
    // loader parsed and the expansion dropped.
    const runanywhere::v1::OperatorSpec* llm = nullptr;
    for (const auto& op : spec.operators()) {
        if (op.name() == "llm")
            llm = &op;
    }
    CHECK(llm != nullptr);
    const auto thoughts = llm->params().find("emit_thoughts");
    CHECK(thoughts != llm->params().end());
    CHECK(thoughts->second == "true");

    runner.close_input();
    runner.wait();
}

TEST(yaml_accepts_leading_utf8_bom) {
    for (const char* first_line : {"", "# example\n", "---\n"}) {
        for (const char* bom : {"", "\xEF\xBB\xBF"}) {
            const std::string prefix = std::string(bom) + first_line;
            // Only the first key identifies this document as a pipeline.
            const std::string pipeline = prefix + "operators:\n  - name: src\n    type: source\n";
            const std::string solution = prefix + "voice_agent:\n  llm_model_id: demo\n";

            for (const auto* yaml : {pipeline.c_str(), solution.c_str()}) {
                rac_solution_handle_t h = nullptr;
                CHECK(rac_solution_create_from_yaml(yaml, &h) == RAC_SUCCESS);
                CHECK(h != nullptr);
                rac_solution_destroy(h);
            }

            PipelineSpec spec;
            CHECK(rac::solutions::load_pipeline_from_yaml(pipeline, &spec) == RAC_SUCCESS);
            CHECK(spec.operators_size() == 1);
            CHECK(spec.operators(0).name() == "src");

            SolutionConfig config;
            CHECK(rac::solutions::load_solution_from_yaml(solution, &config) == RAC_SUCCESS);
            CHECK(config.voice_agent().llm_model_id() == "demo");
        }
    }
}

// ---------------------------------------------------------------------------
// 12. C ABI end-to-end: YAML path (SolutionConfig shape).
// ---------------------------------------------------------------------------
TEST(c_abi_yaml_solution_lifecycle) {
    ScopedSolutionStandins standins;

    const char* yaml =
        "voice_agent:\n"
        "  llm_model_id: \"qwen3-4b\"\n"
        "  stt_model_id: \"whisper\"\n"
        "  tts_model_id: \"kokoro\"\n"
        "  vad_model_id: \"silero\"\n"
        "  sample_rate_hz: 16000\n";

    rac_solution_handle_t h = nullptr;
    rac_result_t st = rac_solution_create_from_yaml(yaml, &h);
    CHECK(st == RAC_SUCCESS);
    CHECK(h != nullptr);

    CHECK(rac_solution_start(h) == RAC_SUCCESS);
    rac_solution_cancel(h);
    rac_solution_destroy(h);
}

TEST(yaml_apostrophe_does_not_swallow_a_trailing_comment) {
    const struct {
        const char* value;
        const char* expected;
        const char* decoded;
    } cases[] = {
        {"Don't use markdown  # keep replies short", "Don't use markdown", nullptr},
        {"Don't use markdown  # don't forget", "Don't use markdown", nullptr},
        {"\"has # inside\"  # don't forget", "has # inside", nullptr},
        {"id:'abc # don't", "id:'abc", nullptr},
        {"a#b  # real comment", "a#b", nullptr},
        {"Don't use # markdown  # keep replies short", "Don't use", nullptr},
        {"Don't - 'draft # don't copy", "Don't - 'draft", nullptr},
        {"'Don''t use # markdown'  # keep replies short", "Don''t use # markdown",
         "Don't use # markdown"},
        {"\"say \\\"hi\\\" # inside\"  # real comment", "say \\\"hi\\\" # inside",
         "say \"hi\" # inside"},
    };
    for (const auto& c : cases) {
        const std::string yaml =
            std::string("voice_agent:\n  llm_model_id: qwen3-4b\n  system_prompt: ") + c.value +
            "\n";
        runanywhere::v1::SolutionConfig cfg;
        CHECK(rac::solutions::load_solution_from_yaml(yaml.c_str(), &cfg) == RAC_SUCCESS);
        const std::string prompt = cfg.voice_agent().generation().system_prompt();
        std::printf("[yaml] %s -> %s\n", c.value, prompt.c_str());
        CHECK(prompt == c.expected || (c.decoded && prompt == c.decoded));
    }
}

// ---------------------------------------------------------------------------
// 13. C ABI YAML path — raw PipelineSpec shape (top-level `operators`).
// ---------------------------------------------------------------------------
TEST(c_abi_yaml_pipeline_lifecycle) {
    const char* yaml =
        "name: \"inline\"\n"
        "operators:\n"
        "  -   params:\n"
        "      # This operator has no parameters.\n"
        "      name: \"src\"\n"
        "      type: \"source\"\n"
        "  - name: \"snk\"\n"
        "    type: \"sink\"\n"
        "edges:\n"
        "  - from: \"src.out\"\n"
        "    to: \"snk.in\"\n";

    runanywhere::v1::PipelineSpec spec;
    CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 2);
    const auto& source = spec.operators(0);
    CHECK(source.name() == "src");
    CHECK(source.type() == "source");
    CHECK(source.params_size() == 0);

    rac_solution_handle_t h = nullptr;
    rac_result_t st = rac_solution_create_from_yaml(yaml, &h);
    CHECK(st == RAC_SUCCESS);
    CHECK(rac_solution_start(h) == RAC_SUCCESS);
    CHECK(rac_solution_feed(h, "tick") == RAC_SUCCESS);
    CHECK(rac_solution_close_input(h) == RAC_SUCCESS);
    rac_solution_destroy(h);
}

TEST(yaml_pipeline_requires_scalar_string_fields) {
    const struct {
        const char* yaml;
        const char* path;
    } cases[] = {
        {"name:\n  id: demo\noperators: []", "name"},
        {"name: []\noperators: []", "name"},
        {"operators:\n- name: src\n- name: [gen]", "operators[1].name"},
        {"operators:\n- type:\n    - generate_text", "operators[0].type"},
        {"operators:\n- pinned_engine: {}", "operators[0].pinned_engine"},
        {"operators:\n- name: gen\n  type: generate_text\n  model_id:\n    id: demo",
         "operators[0].model_id"},
        {"operators:\n- model_id: {id: demo}", "operators[0].model_id"},
        {"operators:\n- model_id:", "operators[0].model_id"},
        {"edges:\n- from:\n    port: out", "edges[0].from"},
        {"edges:\n- to:\n  - sink.in", "edges[0].to"},
    };
    for (const auto& c : cases) {
        const auto error = std::string(c.path) + " must be a scalar";
        PipelineSpec spec;
        rac_error_clear_details();
        CHECK(rac::solutions::load_pipeline_from_yaml(c.yaml, &spec) == RAC_ERROR_INVALID_FORMAT);
        CHECK(last_error_detail_contains(error.c_str()));
        CHECK(spec.ByteSizeLong() == 0);

        rac_solution_handle_t handle = nullptr;
        rac_error_clear_details();
        CHECK(rac_solution_create_from_yaml(c.yaml, &handle) == RAC_ERROR_INVALID_FORMAT);
        CHECK(last_error_detail_contains(error.c_str()));
        CHECK(handle == nullptr);
    }

    PipelineSpec spec;
    const char* yaml =
        "name: '[]'\noperators:\n- name: gen\n  type: generate_text\n"
        "  model_id: '{id: demo}'\n  pinned_engine: ''\n  extra: [ignored]\n"
        "edges:\n- from: 'gen.out'\n  to: \"[sink.in]\"\n  extra:\n    id: ignored\n";
    CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
    CHECK(spec.name() == "[]");
    CHECK(spec.operators_size() == 1);
    CHECK(spec.operators(0).model_id() == "{id: demo}");
    CHECK(spec.operators(0).pinned_engine().empty());
    CHECK(spec.edges_size() == 1);
    CHECK(spec.edges(0).to() == "[sink.in]");
}

TEST(yaml_pipeline_preserves_typed_fields_and_defaults) {
    const char* yaml =
        "operators:\n- name: src\n- device: CPU\n- device: gpu\n- device: AnE\n"
        "- device: npu\n- device: any\n"
        "edges:\n- from: src.out\n- capacity: 0\n  policy: block\n"
        "- capacity: +16\n  policy: drop_oldest\n- capacity: 1048576\n  policy: drop_newest\n";
    PipelineSpec spec;
    CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 6);
    CHECK(spec.operators(0).device() == runanywhere::v1::DEVICE_AFFINITY_UNSPECIFIED);
    CHECK(spec.operators(1).device() == runanywhere::v1::DEVICE_AFFINITY_CPU);
    CHECK(spec.operators(2).device() == runanywhere::v1::DEVICE_AFFINITY_GPU);
    CHECK(spec.operators(3).device() == runanywhere::v1::DEVICE_AFFINITY_NPU);
    CHECK(spec.operators(4).device() == runanywhere::v1::DEVICE_AFFINITY_NPU);
    CHECK(spec.operators(5).device() == runanywhere::v1::DEVICE_AFFINITY_ANY);
    CHECK(spec.edges_size() == 4);
    CHECK(spec.edges(0).capacity() == 0);
    CHECK(spec.edges(0).policy() == runanywhere::v1::EDGE_POLICY_UNSPECIFIED);
    CHECK(spec.edges(1).capacity() == 0);
    CHECK(spec.edges(1).policy() == runanywhere::v1::EDGE_POLICY_BLOCK);
    CHECK(spec.edges(2).capacity() == 16);
    CHECK(spec.edges(2).policy() == runanywhere::v1::EDGE_POLICY_DROP_OLDEST);
    CHECK(spec.edges(3).capacity() == 1048576);
    CHECK(spec.edges(3).policy() == runanywhere::v1::EDGE_POLICY_DROP_NEWEST);
}

TEST(yaml_pipeline_rejects_malformed_settings) {
    const struct {
        const char* settings;
        const char* path;
    } cases[] = {
        {"edges:\n- capacity: ten", "edges[0].capacity"},
        {"edges:\n- capacity: -1", "edges[0].capacity"},
        {"edges:\n- capacity: +", "edges[0].capacity"},
        {"edges:\n- capacity: 3ms", "edges[0].capacity"},
        {"edges:\n- capacity: 1048577", "edges[0].capacity"},
        {"edges:\n- capacity: 4294967296", "edges[0].capacity"},
        {"edges:\n- capacity: [8]", "edges[0].capacity"},
        {"edges:\n- capacity: 2\n  capacity: 3", "edges[0].capacity"},
        {"edges:\n- policy: block\n- policy: drop_oldst", "edges[1].policy"},
        {"edges:\n- policy:", "edges[0].policy"},
        {"edges:\n- policy: block\n  policy: block", "edges[0].policy"},
        {"  device: gup", "operators[1].device"},
        {"  device:\n    - cpu", "operators[1].device"},
        {"  device: cpu\n  device: gpu", "operators[1].device"},
        {"options: {strict_validation: true}", "options"},
        {"options:\n- invalid", "options"},
        {"options:\n  strict_validation:\n    - true", "options.strict_validation"},
        {"options:\n  strict_validation: invalid", "options.strict_validation"},
        {"options:\n  emit_metrics: 2", "options.emit_metrics"},
        {"options:\n  emit_metrics: on\n  emit_metrics: off", "options.emit_metrics"},
        {"options:\n  latency_budget_ms: abc", "options.latency_budget_ms"},
        {"options:\n  latency_budget_ms: -1", "options.latency_budget_ms"},
        {"options:\n  latency_budget_ms: 10ms", "options.latency_budget_ms"},
        {"options:\n  latency_budget_ms: 2147483648", "options.latency_budget_ms"},
        {"  params: {size: 3}", "operators[1].params"},
        {"  params:\n  params:\n    size: 3", "operators[1].params"},
        {"  params:\n    - invalid", "operators[1].params"},
        {"  params:\n    size:\n      depth: 3", "operators[1].params.size"},
        {"  params:\n    size: [3]", "operators[1].params.size"},
        {"  params:\n    size: 3\n    size: 4", "operators[1].params.size"},
    };
    for (const auto& c : cases) {
        const std::string yaml =
            std::string("name: demo\noperators:\n- name: src\n- name: mid\n") + c.settings + "\n";
        PipelineSpec spec;
        rac_error_clear_details();
        CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_ERROR_INVALID_FORMAT);
        CHECK(last_error_detail_contains(c.path));
        CHECK(spec.name().empty());
        CHECK(spec.operators_size() == 0);
        CHECK(spec.edges_size() == 0);
        CHECK(!spec.has_options());

        rac_solution_handle_t handle = nullptr;
        rac_error_clear_details();
        CHECK(rac_solution_create_from_yaml(yaml.c_str(), &handle) == RAC_ERROR_INVALID_FORMAT);
        CHECK(last_error_detail_contains(c.path));
        CHECK(handle == nullptr);
    }
}

TEST(yaml_pipeline_rejects_duplicate_top_level_keys) {
    for (const auto* key : {"operators", "edges"}) {
        const std::string yaml = std::string(key) + ": []\n" + key + ":\n- name: src\n";
        PipelineSpec spec;
        rac_error_clear_details();
        CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_ERROR_INVALID_FORMAT);
        CHECK(last_error_detail_contains(key));
        CHECK(last_error_detail_contains("duplicate"));
    }
}

TEST(yaml_pipeline_accepts_boolean_aliases_and_integer_budget) {
    PipelineSpec spec;
    for (const auto* truthy : {"YES", "True", "on", "1"}) {
        const std::string yaml = std::string("options:\n  emit_metrics: ") + truthy +
                                 "\n  strict_validation: Off\n  latency_budget_ms: +125\n";
        CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
        CHECK(spec.options().emit_metrics());
        CHECK(!spec.options().strict_validation());
        CHECK(spec.options().latency_budget_ms() == 125);
    }
}

TEST(yaml_pipeline_accepts_explicit_empty_lists) {
    PipelineSpec spec;
    CHECK(rac::solutions::load_pipeline_from_yaml("operators: []\nedges: [] # unused\n", &spec) ==
          RAC_SUCCESS);
    CHECK(spec.operators_size() == 0);
    CHECK(spec.edges_size() == 0);
    for (const auto* yaml : {"operators: '[]'", "edges: \"[]\""}) {
        CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_ERROR_INVALID_FORMAT);
    }

    const char* yaml =
        "operators:\n- name: src\n  params:\n    text: '[]'\n"
        "edges: []\noptions:\n  strict_validation: true\n";
    CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 1);
    CHECK(spec.operators(0).params().contains("text"));
    CHECK(spec.operators(0).params().at("text") == "[]");
    CHECK(spec.options().strict_validation());
}

TEST(yaml_pipeline_rejects_flow_blocks_and_list_items) {
    for (const auto* yaml :
         {"options:\n  {strict_validation: true}\n",
          "operators:\n- name: src\n  params:\n    [size: 3]\n",
          "operators:\n- {name: src, type: source}\n", "edges:\n- [from: src.out, to: snk.in]\n",
          "operators:\n-\n  {name: src}\n", "operators:\n- name: src\n  {type: source}\n"}) {
        PipelineSpec spec;
        CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_ERROR_INVALID_FORMAT);
        CHECK(spec.operators_size() == 0);
        rac_solution_handle_t handle = nullptr;
        CHECK(rac_solution_create_from_yaml(yaml, &handle) == RAC_ERROR_INVALID_FORMAT);
        CHECK(handle == nullptr);
    }
}

TEST(yaml_pipeline_rejects_indentation_after_inline_item_values) {
    for (const auto* yaml : {"operators:\n- name: src\n  params: {}\n    size: 3\n",
                             "operators:\n- params: {}\n    type: source\n",
                             "operators:\n- name: src\n    model_id: demo\n"}) {
        PipelineSpec spec;
        rac_error_clear_details();
        CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_ERROR_INVALID_FORMAT);
        CHECK(last_error_detail_contains("unexpected indentation"));
        CHECK(spec.operators_size() == 0);

        rac_solution_handle_t handle = nullptr;
        CHECK(rac_solution_create_from_yaml(yaml, &handle) == RAC_ERROR_INVALID_FORMAT);
        CHECK(handle == nullptr);
    }

    PipelineSpec spec;
    const char* aligned = "operators:\n  -   params: {}\n      name: src\n";
    CHECK(rac::solutions::load_pipeline_from_yaml(aligned, &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 1);
    CHECK(spec.operators(0).name() == "src");
}

TEST(yaml_pipeline_empty_mappings_and_quoted_settings) {
    PipelineSpec spec;
    const char* yaml = "operators:\n- name: src\n  'params': {}\noptions: {} # defaults\n";
    CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 1);
    CHECK(spec.operators(0).params().empty());
    CHECK(spec.has_options());
    CHECK(spec.options().ByteSizeLong() == 0);

    const char* quoted =
        "operators:\n- 'params':\n    '{key}': '{}'\noptions:\n  \"strict_validation\": true\n";
    CHECK(rac::solutions::load_pipeline_from_yaml(quoted, &spec) == RAC_SUCCESS);
    CHECK(spec.options().strict_validation());
    CHECK(spec.operators_size() == 1);
    CHECK(spec.operators(0).params().contains("{key}"));
    CHECK(spec.operators(0).params().at("{key}") == "{}");

    for (const auto* invalid :
         {"options: '{}'\n", "operators:\n- params: \"{}\"\n",
          "operators: []\n\"operators\":\n- name: src\n",
          "options:\n  strict_validation: true\n  'strict_validation': false\n"}) {
        CHECK(rac::solutions::load_pipeline_from_yaml(invalid, &spec) == RAC_ERROR_INVALID_FORMAT);
    }
}

TEST(yaml_sequences_at_mapping_key_indent) {
    const char* yaml =
        "operators:\n"
        "# No extra indentation before the list.\n"
        "- name: src\n"
        "  type: source\n"
        "- name: snk\n"
        "  type: sink\n"
        "edges:\n"
        "-\n"
        "  from: src.out\n"
        "  to: snk.in\n"
        "name: demo\n";

    PipelineSpec spec;
    CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 2);
    CHECK(spec.operators(0).name() == "src");
    CHECK(spec.operators(1).name() == "snk");
    CHECK(spec.edges_size() == 1);
    CHECK(spec.edges(0).from() == "src.out");
    CHECK(spec.edges(0).to() == "snk.in");
    CHECK(spec.name() == "demo");
}

TEST(yaml_sequence_at_later_key_indent_preserves_siblings) {
    // The loader ignores metadata, but must consume its list before reading type.
    const char* yaml =
        "operators:\n"
        "  - name: src\n"
        "    metadata:\n"
        "    - first\n"
        "    - second\n"
        "    type: source\n";

    PipelineSpec spec;
    CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 1);
    CHECK(spec.operators(0).type() == "source");
}

TEST(yaml_rejects_unread_sequence_after_scalar) {
    PipelineSpec spec;
    CHECK(rac::solutions::load_pipeline_from_yaml("name: demo\n- stray\n", &spec) ==
          RAC_ERROR_INVALID_FORMAT);
    CHECK(last_error_detail_contains("unexpected trailing content"));
    CHECK(spec.name().empty());
}

TEST(yaml_document_markers_bound_a_single_mapping) {
    PipelineSpec spec;
    CHECK(rac::solutions::load_pipeline_from_yaml("  name: demo\n... # end\n", &spec) ==
          RAC_SUCCESS);
    CHECK(spec.name() == "demo");
    CHECK(rac::solutions::load_pipeline_from_yaml("---\nname: demo\n...\nname: extra\n", &spec) ==
          RAC_ERROR_INVALID_FORMAT);
    CHECK(last_error_detail_contains("unexpected trailing content"));
}

TEST(yaml_rejects_missing_mapping_colons) {
    PipelineSpec spec;
    CHECK(rac::solutions::load_pipeline_from_yaml("name: demo\nbroken\n", &spec) ==
          RAC_ERROR_INVALID_FORMAT);
    CHECK(rac::solutions::load_pipeline_from_yaml("operators:\n- name: src\n  broken\n", &spec) ==
          RAC_ERROR_INVALID_FORMAT);
}

TEST(yaml_pipeline_lists_require_block_sequences) {
    PipelineSpec spec;
    for (const auto* key : {"operators", "edges"}) {
        for (const auto* value : {" [{name: src, type: source}]", " scalar", "\n  name: src", ""}) {
            const std::string yaml = std::string(key) + ":" + value + "\n";
            rac_solution_handle_t handle = nullptr;
            rac_error_clear_details();
            CHECK(rac_solution_create_from_yaml(yaml.c_str(), &handle) == RAC_ERROR_INVALID_FORMAT);
            CHECK(last_error_detail_contains(key));
            CHECK(handle == nullptr);
        }
    }
    // Omit an unused list rather than giving it an empty value.
    CHECK(rac::solutions::load_pipeline_from_yaml("name: demo\n", &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 0);
    CHECK(spec.edges_size() == 0);
}

TEST(yaml_pipeline_list_items_must_be_mappings) {
    PipelineSpec spec;
    const std::string pipeline = "name: demo\noperators:\n- name: src\n  type: source\n";
    rac_error_clear_details();
    CHECK(rac::solutions::load_pipeline_from_yaml(pipeline + "- invalid\n", &spec) ==
          RAC_ERROR_INVALID_FORMAT);
    CHECK(last_error_detail_contains("operators[1]"));
    CHECK(spec.operators_size() == 0);
    rac_error_clear_details();
    CHECK(rac::solutions::load_pipeline_from_yaml(pipeline + "edges:\n- invalid\n", &spec) ==
          RAC_ERROR_INVALID_FORMAT);
    CHECK(last_error_detail_contains("edges[0]"));
    CHECK(spec.name().empty());
    CHECK(spec.operators_size() == 0);
}

TEST(yaml_pipeline_rejects_scalar_items_with_colons) {
    for (const auto* item : {"a:b", "https://example.com", R"("a:b")", R"("note: invalid")",
                             "'note: invalid'", R"("say \"hi: there\"")", "'it''s: invalid'"}) {
        for (const auto* key : {"operators", "edges"}) {
            for (const auto* dash : {"- ", "-\n    "}) {
                const std::string yaml = std::string(key) + ":\n  " + dash + item + "\n";
                rac_solution_handle_t handle = nullptr;
                rac_error_clear_details();
                CHECK(rac_solution_create_from_yaml(yaml.c_str(), &handle) ==
                      RAC_ERROR_INVALID_FORMAT);
                CHECK(last_error_detail_contains(std::string(key) + "[0]"));
                CHECK(handle == nullptr);
            }
        }
    }
}

TEST(yaml_mapping_colon_requires_separation) {
    PipelineSpec spec;
    for (const auto* yaml : {"name:demo\n", "operators:\n- name: src\n  type:source\n",
                             "edges:\n- from: src.out\n  'note: invalid'\n"}) {
        CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_ERROR_INVALID_FORMAT);
    }
    const char* yaml = "operators:\n- name:\tsrc\n  params:\n    a:b: https://example.com\n";
    CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 1);
    CHECK(spec.operators(0).name() == "src");
    const auto& params = spec.operators(0).params();
    CHECK(params.contains("a:b"));
    CHECK(params.at("a:b") == "https://example.com");
}

TEST(yaml_scalar_child_rejects_indented_content) {
    for (const auto* key : {"operators", "edges"}) {
        const std::string yaml =
            std::string(key) + ":\n  - name: first\n  -\n    a:b\n    type: source\n";
        rac_solution_handle_t handle = nullptr;
        rac_error_clear_details();
        CHECK(rac_solution_create_from_yaml(yaml.c_str(), &handle) == RAC_ERROR_INVALID_FORMAT);
        CHECK(last_error_detail_contains((std::string(key) + "[1]").c_str()));
    }
    PipelineSpec spec;
    const std::string prefix = "operators:\n- name: src\n  metadata:\n  -\n    ignored\n";
    for (const auto* suffix : {"    type: source\n", "      type: source\n"}) {
        CHECK(rac::solutions::load_pipeline_from_yaml(prefix + suffix, &spec) ==
              RAC_ERROR_INVALID_FORMAT);
    }
    CHECK(rac::solutions::load_pipeline_from_yaml(prefix + "  type: source\n", &spec) ==
          RAC_SUCCESS);
    CHECK(spec.operators_size() == 1);
    CHECK(spec.operators(0).type() == "source");
}

TEST(yaml_inline_scalar_cannot_promote_nested_keys) {
    PipelineSpec spec;
    CHECK(rac::solutions::load_pipeline_from_yaml(
              "operators:\n- name: src\n  metadata:\n  - ignored\n    type: source\n", &spec) ==
          RAC_ERROR_INVALID_FORMAT);
}

TEST(yaml_solution_kind_follows_native_selection) {
    struct Fixture {
        const char* yaml;
        rac_solution_kind_t expected;
        int expected_operators;
    };
    const Fixture fixtures[] = {
        {"'rag':\n  retrieve_k: 3\n", RAC_SOLUTION_KIND_RAG, 4},
        {"'rag':\n  retrieve_k: 3\noperators:\n- name: src\n  type: source\n",
         RAC_SOLUTION_KIND_RAG, 4},
        {"\"voice_agent\":\n  llm_model_id: demo\noperators: []\n", RAC_SOLUTION_KIND_VOICE_AGENT,
         4},
        {"\"voice_agent\":\n  llm_model_id: demo\n", RAC_SOLUTION_KIND_VOICE_AGENT, 4},
        {"\"r\\x61g\":\n  retrieve_k: 3\n", RAC_SOLUTION_KIND_RAG, 4},
        {"  operators:\n  - name: src\n    type: source\n  voice_agent:\n    llm_model_id: demo\n",
         RAC_SOLUTION_KIND_PIPELINE, 1},
        {"operators: []\n'rag': ignored\n", RAC_SOLUTION_KIND_PIPELINE, 0},
        {"'time_series': ignored\noperators: []\n", RAC_SOLUTION_KIND_PIPELINE, 0},
        {"rag : ignored\noperators: []\n", RAC_SOLUTION_KIND_PIPELINE, 0},
        {"'operators': []\n'rag':\n  retrieve_k: 3\n", RAC_SOLUTION_KIND_RAG, 4},
        {"operators: []\nmetadata:\n  rag: ignored\n", RAC_SOLUTION_KIND_PIPELINE, 0},
        {"rag:metadata: x\nvoice_agent:\n  llm_model_id: demo\n", RAC_SOLUTION_KIND_VOICE_AGENT, 4},
        {"rag:\n  retrieve_k: 3\nvoice_agent:\n  llm_model_id: demo\n",
         RAC_SOLUTION_KIND_VOICE_AGENT, 4},
    };
    for (const auto& [yaml, expected, expected_operators] : fixtures) {
        rac_solution_kind_t kind = RAC_SOLUTION_KIND_UNKNOWN;
        CHECK(rac_solution_classify_yaml(yaml, &kind) == RAC_SUCCESS);
        CHECK(kind == expected);
        rac_solution_handle_t handle = nullptr;
        CHECK(rac_solution_create_from_yaml(yaml, &handle) == RAC_SUCCESS);
        CHECK(handle != nullptr);
        const auto spec = static_cast<const SolutionRunner*>(handle)->spec();
        rac_solution_destroy(handle);
        CHECK(spec.operators_size() == expected_operators);
        if (expected == RAC_SOLUTION_KIND_RAG) {
            CHECK(spec.operators(1).type() == "retrieve");
        } else if (expected == RAC_SOLUTION_KIND_VOICE_AGENT) {
            CHECK(spec.operators(1).type() == "transcribe");
        } else if (expected_operators == 1) {
            CHECK(spec.operators(0).name() == "src");
            CHECK(spec.operators(0).type() == "source");
        }
    }

    rac_solution_kind_t kind = RAC_SOLUTION_KIND_RAG;
    CHECK(rac_solution_classify_yaml("operators: invalid", &kind) == RAC_ERROR_INVALID_FORMAT);
    CHECK(kind == RAC_SOLUTION_KIND_UNKNOWN);
    CHECK(rac_solution_classify_yaml(nullptr, &kind) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(rac_solution_classify_yaml("rag:", nullptr) == RAC_ERROR_INVALID_ARGUMENT);
}

TEST(yaml_decodes_quoted_mapping_keys) {
    PipelineSpec spec;
    const char* yaml =
        "'operators':\n- \"name\": src\n  'type': source\n  params:\n    \"a: b\": value\n";
    CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 1);
    const auto& op = spec.operators(0);
    CHECK(op.name() == "src");
    CHECK(op.type() == "source");
    CHECK(op.params().contains("a: b"));
    CHECK(op.params().at("a: b") == "value");
}

TEST(yaml_supported_solution_ignores_unsupported_siblings) {
    for (const auto* key : {"agent_loop", "time_series"}) {
        const std::string unsupported = std::string(key) + ":\n  name: demo\n";
        rac_solution_handle_t rejected = nullptr;
        rac_error_clear_details();
        CHECK(rac_solution_create_from_yaml(unsupported.c_str(), &rejected) ==
              RAC_ERROR_INVALID_FORMAT);
        CHECK(rejected == nullptr);
        CHECK(last_error_detail_contains(key));

        const std::string voice = "voice_agent:\n  llm_model_id: demo\n";
        const std::string rag = "rag:\n  retrieve_k: 3\n";
        for (const auto& yaml :
             {voice + unsupported, unsupported + voice, rag + unsupported, unsupported + rag}) {
            SolutionConfig typed;
            CHECK(rac::solutions::load_solution_from_yaml(yaml, &typed) == RAC_SUCCESS);
            if (yaml.find("voice_agent:") != std::string::npos) {
                CHECK(typed.voice_agent().llm_model_id() == "demo");
            } else {
                CHECK(typed.rag().retrieve_k() == 3);
            }
            rac_solution_handle_t handle = nullptr;
            CHECK(rac_solution_create_from_yaml(yaml.c_str(), &handle) == RAC_SUCCESS);
            CHECK(handle != nullptr);
            rac_solution_destroy(handle);
        }
    }
}

TEST(yaml_plain_pipeline_before_wrapper_keeps_its_graph) {
    const std::string pipeline = "operators:\n- name: src\n  type: source\n";
    for (const auto* suffix : {"voice_agent:\n  llm_model_id: demo\n", "voice_agent: ignored\n",
                               "rag:\n  retrieve_k: 3\n"}) {
        const auto yaml = pipeline + suffix;
        rac::solutions::YamlConfig config;
        CHECK(rac::solutions::load_yaml_config(yaml, config) == RAC_SUCCESS);
        const auto* spec = std::get_if<PipelineSpec>(&config);
        CHECK(spec && spec->operators_size() == 1);
        CHECK(spec->operators(0).name() == "src");
        rac_solution_handle_t handle = nullptr;
        CHECK(rac_solution_create_from_yaml(yaml.c_str(), &handle) == RAC_SUCCESS);
        CHECK(handle != nullptr);
        rac_solution_destroy(handle);
    }
}

TEST(c_abi_yaml_detects_decoded_top_level_keys) {
    ScopedSolutionStandins standins;
    struct Fixture {
        const char* yaml;
        bool expect_voice_agent;
    };
    const Fixture fixtures[] = {
        {"edges : ignored\nvoice_agent:\n  llm_model_id: demo\n", true},
        {"'operators':\n- name: src\n  type: source\nvoice_agent:\n  llm_model_id: demo\n", true},
        {"voice_agent:\n  llm_model_id: demo\noperators:\n- name: src\n  type: source\n", true},
        {"options : ignored\nvoice_agent:\n  llm_model_id: demo\n", true},
        {"operators:metadata: ignored\nvoice_agent:\n  llm_model_id: demo\n", true},
        {"'operators':\n- name: src\n  type: source\n", false},
    };
    for (const auto& [yaml, expect_voice_agent] : fixtures) {
        rac::solutions::YamlConfig config;
        CHECK(rac::solutions::load_yaml_config(yaml, config) == RAC_SUCCESS);
        if (expect_voice_agent) {
            const auto* solution = std::get_if<SolutionConfig>(&config);
            CHECK(solution && solution->has_voice_agent());
            CHECK(solution->voice_agent().llm_model_id() == "demo");
        } else {
            CHECK(std::holds_alternative<PipelineSpec>(config));
        }
        rac_solution_handle_t handle = nullptr;
        CHECK(rac_solution_create_from_yaml(yaml, &handle) == RAC_SUCCESS);
        const auto start = rac_solution_start(handle);
        const auto feed = rac_solution_feed(handle, "hello");
        rac_solution_destroy(handle);
        CHECK(start == RAC_SUCCESS);
        CHECK(feed == RAC_SUCCESS);
    }
}

TEST(yaml_pipeline_accepts_colons_in_quoted_mapping_values) {
    PipelineSpec spec;
    const char* yaml =
        "operators:\n- name: 'src: one'\n  type: source\n"
        "edges:\n- from: \"src: one.out\"\n  to: snk.in\n";
    CHECK(rac::solutions::load_pipeline_from_yaml(yaml, &spec) == RAC_SUCCESS);
    CHECK(spec.operators_size() == 1);
    CHECK(spec.operators(0).name() == "src: one");
    CHECK(spec.edges_size() == 1);
    CHECK(spec.edges(0).from() == "src: one.out");
}

TEST(voice_agent_yaml_rejects_invalid_settings) {
    const struct {
        const char* field;
        const char* value;
    } cases[] = {
        {"sample_rate_hz", "16k"},
        {"chunk_ms", "-1"},
        {"chunk_ms", "fast"},
        {"barge_in_threshold_ms", "50.5"},
        {"max_context_tokens", "2147483648"},
        {"temperature", "warm"},
        {"temperature", "0.5x"},
        {"temperature", "nan"},
        {"temperature", "1e99"},
        {"temperature", "1e-99"},
        {"temperature", "0.5\n  temperature: 0"},
        {"temperature", "-0.1"},
        {"temperature", "2.1"},
        {"temperature", "2.0000001"},
        {"enable_barge_in", "sure"},
        {"emit_partials", "flase"},
        {"emit_thoughts", "[]"},
        {"audio_source", "mike"},
    };
    for (const auto& [field, value] : cases) {
        const auto yaml =
            std::string("voice_agent:\n  llm_model_id: demo\n  ") + field + ": " + value + "\n";
        const auto path = std::string("voice_agent.") + field;
        SolutionConfig config;
        rac_error_clear_details();
        CHECK(rac::solutions::load_solution_from_yaml(yaml.c_str(), &config) ==
              RAC_ERROR_INVALID_FORMAT);
        CHECK(last_error_detail_contains(path));
        CHECK(!config.has_voice_agent());
        rac_solution_handle_t handle = &config;
        rac_error_clear_details();
        CHECK(rac_solution_create_from_yaml(yaml.c_str(), &handle) == RAC_ERROR_INVALID_FORMAT);
        CHECK(last_error_detail_contains(path));
        CHECK(handle == nullptr);
    }
}

TEST(voice_agent_yaml_preserves_valid_and_omitted_settings) {
    SolutionConfig config;
    CHECK(rac::solutions::load_solution_from_yaml(
              "voice_agent:\n  sample_rate_hz: +16000\n  chunk_ms: 20\n  audio_source: mic\n"
              "  barge_in_threshold_ms: 0\n  max_context_tokens: 2048\n  temperature: 0.0\n"
              "  enable_barge_in: OFF\n  emit_partials: Yes\n  emit_thoughts: 1\n",
              &config) == RAC_SUCCESS);
    const auto& voice = config.voice_agent();
    CHECK(voice.sample_rate_hz() == 16000);
    CHECK(voice.chunk_ms() == 20);
    CHECK(voice.audio_source() == runanywhere::v1::AUDIO_SOURCE_MICROPHONE);
    CHECK(voice.barge_in_threshold_ms() == 0);
    CHECK(voice.max_context_tokens() == 2048);
    CHECK(voice.generation().has_temperature() && voice.generation().temperature() == 0.0f);
    CHECK(voice.has_enable_barge_in() && !voice.enable_barge_in());
    CHECK(voice.emit_partials());
    CHECK(voice.generation().reasoning().include_in_output());

    SolutionConfig decimal;
    CHECK(rac::solutions::load_solution_from_yaml("voice_agent:\n  temperature: 7.5e-1\n",
                                                  &decimal) == RAC_SUCCESS);
    CHECK(decimal.voice_agent().generation().temperature() == 0.75f);

    CHECK(rac::solutions::load_solution_from_yaml("voice_agent:\n  temperature: 2\n", &decimal) ==
          RAC_SUCCESS);
    CHECK(decimal.voice_agent().generation().temperature() == 2.0f);
    CHECK(rac::solutions::load_solution_from_yaml("voice_agent:\n  temperature: 1e-7\n",
                                                  &decimal) == RAC_SUCCESS);
    CHECK(decimal.voice_agent().generation().temperature() == 1e-7f);

    SolutionConfig omitted;
    CHECK(rac::solutions::load_solution_from_yaml("voice_agent:\n  llm_model_id: demo\n",
                                                  &omitted) == RAC_SUCCESS);
    CHECK(omitted.voice_agent().sample_rate_hz() == 0);
    CHECK(omitted.voice_agent().chunk_ms() == 0);
    CHECK(omitted.voice_agent().barge_in_threshold_ms() == 0);
    CHECK(omitted.voice_agent().max_context_tokens() == 0);
    CHECK(!omitted.voice_agent().has_generation());
    CHECK(!omitted.voice_agent().has_enable_barge_in());
    CHECK(omitted.voice_agent().audio_source() == runanywhere::v1::AUDIO_SOURCE_UNSPECIFIED);
}

TEST(yaml_quoted_scalars_decode_escapes) {
    runanywhere::v1::SolutionConfig single;
    CHECK(rac::solutions::load_solution_from_yaml("voice_agent:\n"
                                                  "  # Model selection.\n"
                                                  "  llm_model_id: qwen3-4b\n"
                                                  "  system_prompt: 'Don''t use markdown'\n",
                                                  &single) == RAC_SUCCESS);
    CHECK(single.voice_agent().generation().system_prompt() == "Don't use markdown");

    runanywhere::v1::SolutionConfig dbl;
    CHECK(rac::solutions::load_solution_from_yaml(
              "voice_agent:\n\n"
              "  llm_model_id: qwen3-4b\n"
              "  system_prompt: \"say \\\"hi\\\"\\nthen caf\\u00e9 \\\\ \\q\"\n",
              &dbl) == RAC_SUCCESS);
    CHECK(dbl.voice_agent().generation().system_prompt() == "say \"hi\"\nthen caf\xc3\xa9 \\ \\q");
}

// ---------------------------------------------------------------------------
// 13.5. Engine-backed retrieve operator: verifies the schema contract
//       (text.utf8 in → text.utf8 out on port "results") and the
//       honest-failure path when the host did not stamp `session_handle_id`
//       into OperatorSpec.params. The operator must refuse to run rather
//       than silently emit mock context.
// ---------------------------------------------------------------------------
TEST(retrieve_without_session_handle_fails_honestly) {
    using rac::solutions::OperatorRegistry;

    auto& registry = OperatorRegistry::instance();
    // Snapshot the current `retrieve` factory (the built-in tagged stand-in)
    // so the test does not bleed real engine-backed wiring into siblings.
    const bool had_retrieve_before = registry.has_factory("retrieve");
    CHECK(had_retrieve_before);  // Built-in stand-in is always present.

    const std::size_t registered = rac::solutions::register_engine_backed_operators(registry);
    // generate_text + agent_loop + transcribe + synthesize + detect_voice +
    // embed + retrieve = 7 factories.
    CHECK(registered == 7);

    // Schema contract: text.utf8 in → text.utf8 out, output port "results".
    const auto& in_ports = registry.input_ports("retrieve");
    const auto& out_ports = registry.output_ports("retrieve");
    CHECK(in_ports.size() == 1);
    CHECK(in_ports[0] == "in");
    CHECK(out_ports.size() == 1);
    CHECK(out_ports[0] == "results");
    CHECK(registry.input_port_type("retrieve", "in") == rac::solutions::kPayloadTextUtf8);
    CHECK(registry.output_port_type("retrieve", "results") == rac::solutions::kPayloadTextUtf8);

    // Build a pipeline that drives retrieve without a session handle. The
    // operator must cancel on the first input — never silently produce a
    // mock answer.
    PipelineSpec spec;
    spec.set_name("retrieve_missing_handle");
    auto* src = spec.add_operators();
    src->set_name("query");
    src->set_type("source");
    auto* retrieve = spec.add_operators();
    retrieve->set_name("retrieve");
    retrieve->set_type("retrieve");
    auto* sink = spec.add_operators();
    sink->set_name("ctx");
    sink->set_type("sink");
    auto* e1 = spec.add_edges();
    e1->set_from("query.out");
    e1->set_to("retrieve.in");
    auto* e2 = spec.add_edges();
    e2->set_from("retrieve.results");
    e2->set_to("ctx.in");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("why is the sky blue?")) == RAC_SUCCESS);
    runner.wait();
    const char* details = rac_error_get_details();
    CHECK(details != nullptr);
    CHECK(std::string(details).find("session_handle_id") != std::string::npos);

    // Restore the built-in stand-in factory so subsequent tests are not
    // affected by the engine-backed override.
    registry.unregister_factory("retrieve");
    rac::solutions::register_builtin_operators(registry);
}

// ---------------------------------------------------------------------------
// 13b. RetrieveNode rejects VECTOR_STORE_PGVECTOR honestly.
// ---------------------------------------------------------------------------
TEST(retrieve_pgvector_is_rejected) {
    // Needs the engine-backed retrieve factory registered, so the PGVECTOR
    // guard it exercises is the one RetrieveNode actually installs. Same call
    // as test 13 above, which is the only registration entry point here.
    auto& registry = OperatorRegistry::instance();
    static_cast<void>(rac::solutions::register_engine_backed_operators(registry));

    PipelineSpec spec;
    spec.set_name("retrieve_pgvector_rejection");
    auto* src = spec.add_operators();
    src->set_name("query");
    src->set_type("source");
    auto* retrieve = spec.add_operators();
    retrieve->set_name("retrieve");
    retrieve->set_type("retrieve");
    (*retrieve->mutable_params())["session_handle_id"] = "12345";
    (*retrieve->mutable_params())["vector_store"] = "VECTOR_STORE_PGVECTOR";
    auto* sink = spec.add_operators();
    sink->set_name("ctx");
    sink->set_type("sink");
    auto* e1 = spec.add_edges();
    e1->set_from("query.out");
    e1->set_to("retrieve.in");
    auto* e2 = spec.add_edges();
    e2->set_from("retrieve.results");
    e2->set_to("ctx.in");

    SolutionRunner runner(spec);
    CHECK(runner.start() == RAC_SUCCESS);
    CHECK(runner.feed(Item::text("why is the sky blue?")) == RAC_SUCCESS);
    runner.wait();
    const char* details = rac_error_get_details();
    CHECK(details != nullptr);
    CHECK(std::string(details).find("VECTOR_STORE_PGVECTOR is not supported on-device") !=
          std::string::npos);

    registry.unregister_factory("retrieve");
    rac::solutions::register_builtin_operators(registry);
}

// ---------------------------------------------------------------------------
// 13c. RetrieveNode rejects malformed numeric params and unknown vector stores
//      instead of falling back to defaults.
// ---------------------------------------------------------------------------
TEST(retrieve_rejects_malformed_params) {
    auto& registry = OperatorRegistry::instance();
    static_cast<void>(rac::solutions::register_engine_backed_operators(registry));

    struct Case {
        const char* key;
        const char* value;
        const char* expected;
    };
    const Case cases[] = {
        {"k", "30junk", "fully-numeric"},
        {"bm25_k1", "0,8", "fully-numeric"},
        {"bm25_k1", "inf", "fully-numeric"},
        {"bm25_b", "100", "0.0...1.0"},
        {"rrf_k", "-5", "rrf_k"},
        {"rrf_k", "0", "rrf_k"},
        {"bm25_k1", "0", "bm25_k1"},
        {"bm25_b", "-0.5", "0.0...1.0"},
        {"k", "0", "'k' must be >= 1"},
        {"similarity_threshold", "1.5", "similarity_threshold"},
        {"vector_store", "PGVECTOR", "unknown vector_store"},
        {"vector_store", "usearch ", "unknown vector_store"},
    };
    for (const Case& c : cases) {
        // A case that records no detail must not pass on the previous case's message.
        rac_error_clear_details();
        PipelineSpec spec;
        spec.set_name("retrieve_param_rejection");
        auto* src = spec.add_operators();
        src->set_name("query");
        src->set_type("source");
        auto* retrieve = spec.add_operators();
        retrieve->set_name("retrieve");
        retrieve->set_type("retrieve");
        (*retrieve->mutable_params())["session_handle_id"] = "12345";
        (*retrieve->mutable_params())[c.key] = c.value;
        auto* sink = spec.add_operators();
        sink->set_name("ctx");
        sink->set_type("sink");
        auto* e1 = spec.add_edges();
        e1->set_from("query.out");
        e1->set_to("retrieve.in");
        auto* e2 = spec.add_edges();
        e2->set_from("retrieve.results");
        e2->set_to("ctx.in");

        SolutionRunner runner(spec);
        CHECK(runner.start() == RAC_SUCCESS);
        CHECK(runner.feed(Item::text("why is the sky blue?")) == RAC_SUCCESS);
        runner.wait();
        const char* details = rac_error_get_details();
        CHECK(details != nullptr);
        CHECK(std::string(details).find(c.expected) != std::string::npos);
    }

    registry.unregister_factory("retrieve");
    rac::solutions::register_builtin_operators(registry);
}

// ---------------------------------------------------------------------------
// 14. Null / invalid handle paths.
// ---------------------------------------------------------------------------
TEST(null_handle_paths) {
    CHECK(rac_solution_start(nullptr) == RAC_ERROR_INVALID_HANDLE);
    CHECK(rac_solution_stop(nullptr) == RAC_ERROR_INVALID_HANDLE);
    CHECK(rac_solution_cancel(nullptr) == RAC_ERROR_INVALID_HANDLE);
    CHECK(rac_solution_feed(nullptr, "x") == RAC_ERROR_INVALID_HANDLE);
    CHECK(rac_solution_close_input(nullptr) == RAC_ERROR_INVALID_HANDLE);
    rac_solution_destroy(nullptr);  // no-op; must not crash

    rac_solution_handle_t h = nullptr;
    CHECK(rac_solution_create_from_yaml(nullptr, &h) == RAC_ERROR_INVALID_ARGUMENT);
    CHECK(rac_solution_create_from_proto(nullptr, 10, &h) == RAC_ERROR_INVALID_ARGUMENT);
}

}  // namespace

int main() {
    run_test_start_feed_close_lifecycle();
    run_test_double_start_is_rejected();
    run_test_cancel_mid_stream_joins();
    run_test_feed_before_start_fails();
    run_test_feed_payload_type_mismatch_is_rejected();
    run_test_feed_image_payload_body_contract_is_enforced();
    run_test_feed_text_payload_requires_text_body();
    run_test_feed_embedding_payload_body_contract_is_enforced();
    run_test_feed_terminal_control_payload_body_contract_is_enforced();
    run_test_feed_event_payload_body_contracts_are_enforced();
    run_test_operator_emitted_text_type_with_raw_bytes_body_is_rejected();
    run_test_operator_emitted_audio_type_with_raw_bytes_body_is_rejected();
    run_test_operator_emitted_image_type_with_raw_bytes_body_is_rejected();
    run_test_operator_emitted_embedding_type_with_raw_bytes_body_is_rejected();
    run_test_operator_emitted_sdk_event_type_with_raw_bytes_body_is_rejected();
    run_test_voice_agent_solution_without_real_factories_is_unavailable();
    run_test_rag_solution_without_real_factories_is_unavailable();
    run_test_time_series_solution_without_anomaly_factory_reaches_anomaly_detect();
    run_test_time_series_solution_compiles_with_builtin_window();
    run_test_context_build_builtin_applies_prompt_template();
    run_test_voice_agent_solution_compiles();
    run_test_voice_agent_explicit_zero_temperature_reaches_llm_operator();
    run_test_rag_solution_compiles();
    run_test_rag_yaml_unknown_vector_store_is_a_load_error();
    run_test_rag_retrieval_params_reach_the_retrieve_operator();
    run_test_rag_yaml_explicit_zero_tuning_reaches_the_retrieve_operator();
    run_test_c_abi_proto_bytes_lifecycle();
    run_test_c_abi_failure_does_not_report_an_older_error_detail();
    run_test_voice_agent_barge_in_params_reach_the_vad_operator();
    run_test_yaml_accepts_leading_utf8_bom();
    run_test_c_abi_yaml_solution_lifecycle();
    run_test_yaml_apostrophe_does_not_swallow_a_trailing_comment();
    run_test_c_abi_yaml_pipeline_lifecycle();
    run_test_yaml_pipeline_requires_scalar_string_fields();
    run_test_yaml_pipeline_preserves_typed_fields_and_defaults();
    run_test_yaml_pipeline_rejects_malformed_settings();
    run_test_yaml_pipeline_rejects_duplicate_top_level_keys();
    run_test_yaml_pipeline_accepts_boolean_aliases_and_integer_budget();
    run_test_yaml_pipeline_accepts_explicit_empty_lists();
    run_test_yaml_pipeline_rejects_flow_blocks_and_list_items();
    run_test_yaml_pipeline_rejects_indentation_after_inline_item_values();
    run_test_yaml_pipeline_empty_mappings_and_quoted_settings();
    run_test_yaml_sequences_at_mapping_key_indent();
    run_test_yaml_sequence_at_later_key_indent_preserves_siblings();
    run_test_yaml_rejects_unread_sequence_after_scalar();
    run_test_yaml_document_markers_bound_a_single_mapping();
    run_test_yaml_rejects_missing_mapping_colons();
    run_test_yaml_pipeline_lists_require_block_sequences();
    run_test_yaml_pipeline_list_items_must_be_mappings();
    run_test_yaml_pipeline_rejects_scalar_items_with_colons();
    run_test_yaml_mapping_colon_requires_separation();
    run_test_yaml_scalar_child_rejects_indented_content();
    run_test_yaml_inline_scalar_cannot_promote_nested_keys();
    run_test_yaml_solution_kind_follows_native_selection();
    run_test_yaml_decodes_quoted_mapping_keys();
    run_test_yaml_supported_solution_ignores_unsupported_siblings();
    run_test_yaml_plain_pipeline_before_wrapper_keeps_its_graph();
    run_test_c_abi_yaml_detects_decoded_top_level_keys();
    run_test_yaml_pipeline_accepts_colons_in_quoted_mapping_values();
    run_test_retrieve_without_session_handle_fails_honestly();
    run_test_retrieve_pgvector_is_rejected();
    run_test_retrieve_rejects_malformed_params();
    run_test_voice_agent_yaml_rejects_invalid_settings();
    run_test_voice_agent_yaml_preserves_valid_and_omitted_settings();
    run_test_yaml_quoted_scalars_decode_escapes();
    run_test_null_handle_paths();

    std::fprintf(stderr, "\n%d passed / %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}

#else  // !RAC_HAVE_PROTOBUF

int main() {
    std::fprintf(stderr, "[SKIP] RAC_HAVE_PROTOBUF not defined\n");
    return 0;
}

#endif

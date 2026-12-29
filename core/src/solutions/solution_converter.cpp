// SPDX-License-Identifier: Apache-2.0
//
// solution_converter.cpp — T4.7 SolutionConfig → PipelineSpec expansion.

#include "rac/solutions/solution_converter.hpp"

#include "pipeline.pb.h"
#include "solutions.pb.h"

#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string>

#include "rac/core/rac_error.h"

namespace rac::solutions {

namespace {

using runanywhere::v1::OperatorSpec;
using runanywhere::v1::PipelineSpec;
using runanywhere::v1::SolutionConfig;

OperatorSpec* add_op(PipelineSpec* spec, const std::string& name, const std::string& type,
                     const std::string& model_id = {}) {
    auto* op = spec->add_operators();
    op->set_name(name);
    op->set_type(type);
    if (!model_id.empty())
        op->set_model_id(model_id);
    return op;
}

void add_edge(PipelineSpec* spec, const std::string& from, const std::string& to) {
    auto* e = spec->add_edges();
    e->set_from(from);
    e->set_to(to);
}

// Operator params are strings. Format floats with the classic "C" locale and enough digits to
// round-trip, matching the retrieve operator's locale-independent parser; std::to_string follows
// the process locale (a comma-decimal host would emit "1,500000") and keeps only six decimals.
std::string format_float_param(float value) {
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << std::setprecision(std::numeric_limits<float>::max_digits10) << value;
    return stream.str();
}

// ---------------------------------------------------------------------------
// These expansions intentionally reference engine-backed operator type names
// without installing factories for them. PipelineExecutor must fail with
// RAC_ERROR_FEATURE_NOT_AVAILABLE until the host registers real factories or a
// test registers explicit stand-ins with matching port contracts.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// VoiceAgent — VAD → STT → LLM → TTS solution signature.
// ---------------------------------------------------------------------------
void expand_voice_agent(const runanywhere::v1::VoiceAgentConfig& cfg, PipelineSpec* out) {
    out->set_name("voice_agent");

    auto* vad = add_op(out, "vad", "detect_voice", cfg.vad_model_id());
    add_op(out, "stt", "transcribe", cfg.stt_model_id());
    auto* llm = add_op(out, "llm", "generate_text", cfg.llm_model_id());
    auto* tts = add_op(out, "tts", "synthesize", cfg.tts_model_id());

    if (cfg.sample_rate_hz() > 0) {
        (*vad->mutable_params())["sample_rate_hz"] = std::to_string(cfg.sample_rate_hz());
    }
    if (cfg.chunk_ms() > 0) {
        (*vad->mutable_params())["chunk_ms"] = std::to_string(cfg.chunk_ms());
    }
    if (cfg.has_generation() && !cfg.generation().system_prompt().empty()) {
        (*llm->mutable_params())["system_prompt"] = cfg.generation().system_prompt();
    }
    if (cfg.max_context_tokens() > 0) {
        (*llm->mutable_params())["max_context_tokens"] = std::to_string(cfg.max_context_tokens());
    }
    // Presence, not value: llm_options.proto documents "0.0 = greedy decoding, and
    // is honoured as an explicit request", so a caller asking for 0.0 must reach the
    // operator rather than look identical to a caller who set nothing.
    if (cfg.has_generation() && cfg.generation().has_temperature()) {
        (*llm->mutable_params())["temperature"] = std::to_string(cfg.generation().temperature());
    }
    (*tts->mutable_params())["emit_partials"] = cfg.emit_partials() ? "true" : "false";
    // Barge-in parameters (enable_barge_in, barge_in_threshold_ms) are forwarded
    // to the VAD operator params to preserve configuration across conversion.
    // Note: in the solutions graph pipeline, DetectVoiceNode acts solely as a speech
    // gate and has no visibility into TTS playback state; full echo-margin barge-in
    // interruption is handled by the canonical rac_voice_agent feed pipeline
    // (voice_agent_feed_abi.cpp). These keys are currently inert in graph execution
    // and omitted from the public solution YAML surface.
    if (cfg.has_enable_barge_in()) {
        (*vad->mutable_params())["enable_barge_in"] = cfg.enable_barge_in() ? "true" : "false";
    }
    if (cfg.barge_in_threshold_ms() > 0) {
        (*vad->mutable_params())["barge_in_threshold_ms"] =
            std::to_string(cfg.barge_in_threshold_ms());
    }
    // `emit_thoughts` in the YAML lands on generation.reasoning.include_in_output
    // (config_loader.cpp), and only system_prompt and temperature were being
    // read back off `generation`, so it stopped at the proto like the barge-in
    // pair. Guarded on has_reasoning() rather than the bool, which is a plain
    // proto3 field with no presence of its own.
    if (cfg.has_generation() && cfg.generation().has_reasoning()) {
        (*llm->mutable_params())["emit_thoughts"] =
            cfg.generation().reasoning().include_in_output() ? "true" : "false";
    }

    add_edge(out, "vad.out", "stt.in");
    add_edge(out, "stt.final", "llm.in");
    add_edge(out, "llm.token", "tts.in");
}

// ---------------------------------------------------------------------------
// RAG — Query → Retrieve → Context → LLM solution signature.
//
// The retrieve operator performs the embedding lookup internally against the
// host-provided RAG session, so the L5 graph carries 4 operators + 3 edges
// rather than 5 + 4 (no separate embed stage).
// ---------------------------------------------------------------------------
rac_result_t expand_rag(const runanywhere::v1::RAGConfig& cfg, PipelineSpec* out) {
    // Reject invalid tuning before starting workers. The C API has no wait() to
    // report an error discovered when the retrieve operator processes its first item.
    if (cfg.has_bm25_k1() && (!std::isfinite(cfg.bm25_k1()) || cfg.bm25_k1() <= 0.0f)) {
        rac_error_set_details("rag.bm25_k1 must be finite and > 0");
        return RAC_ERROR_INVALID_CONFIGURATION;
    }
    if (cfg.has_bm25_b() && !(cfg.bm25_b() >= 0.0f && cfg.bm25_b() <= 1.0f)) {
        rac_error_set_details("rag.bm25_b must be in [0, 1]");
        return RAC_ERROR_INVALID_CONFIGURATION;
    }
    if (cfg.has_rrf_k() && cfg.rrf_k() <= 0) {
        rac_error_set_details("rag.rrf_k must be > 0");
        return RAC_ERROR_INVALID_CONFIGURATION;
    }

    out->set_name("rag");

    add_op(out, "query", "source");
    auto* retrieve = add_op(out, "retrieve", "retrieve");
    auto* ctx = add_op(out, "context", "context_build");
    auto* llm = add_op(out, "llm", "generate_text", cfg.llm_model_id());

    if (cfg.retrieve_k() > 0) {
        (*retrieve->mutable_params())["k"] = std::to_string(cfg.retrieve_k());
    }
    if (cfg.rerank_top() > 0) {
        (*retrieve->mutable_params())["rerank_top"] = std::to_string(cfg.rerank_top());
    }
    if (!cfg.vector_store_path().empty()) {
        (*retrieve->mutable_params())["vector_store_path"] = cfg.vector_store_path();
    }
    if (!cfg.embed_model_id().empty()) {
        (*retrieve->mutable_params())["embed_model_id"] = cfg.embed_model_id();
    }
    if (!cfg.prompt_template().empty()) {
        (*ctx->mutable_params())["prompt_template"] = cfg.prompt_template();
    }
    if (!cfg.rerank_model_id().empty()) {
        (*retrieve->mutable_params())["rerank_model_id"] = cfg.rerank_model_id();
    }
    // vector_store selects the backend that vector_store_path points into, so
    // forwarding the path while dropping the type left the two halves of one
    // setting split. Retrieval tuning goes the same way: config_loader.cpp
    // parses bm25_k1/bm25_b/rrf_k out of the solution YAML, and without these
    // they stop at the proto.
    if (cfg.vector_store() != runanywhere::v1::VECTOR_STORE_UNSPECIFIED) {
        (*retrieve->mutable_params())["vector_store"] =
            runanywhere::v1::VectorStore_Name(cfg.vector_store());
    }
    // Forward only explicit values, including bm25_b = 0 (no length normalization).
    if (cfg.has_bm25_k1()) {
        (*retrieve->mutable_params())["bm25_k1"] = format_float_param(cfg.bm25_k1());
    }
    if (cfg.has_bm25_b()) {
        (*retrieve->mutable_params())["bm25_b"] = format_float_param(cfg.bm25_b());
    }
    if (cfg.has_rrf_k()) {
        (*retrieve->mutable_params())["rrf_k"] = std::to_string(cfg.rrf_k());
    }
    (void)llm;

    add_edge(out, "query.out", "retrieve.in");
    add_edge(out, "retrieve.results", "context.in");
    add_edge(out, "context.out", "llm.in");
    return RAC_SUCCESS;
}

// ---------------------------------------------------------------------------
// AgentLoop — multi-turn tool-calling LLM loop. A tools-bearing config maps
// to the dedicated `agent_loop` operator, which drives the real tool-calling
// run loop (rac_tool_calling_run_loop_proto) so `tools` and `max_iterations`
// are actually consumed. A tool-less config keeps the plain `generate_text`
// operator — identical to the historical behavior.
// ---------------------------------------------------------------------------
void expand_agent_loop(const runanywhere::v1::AgentLoopConfig& cfg, PipelineSpec* out) {
    out->set_name("agent_loop");

    const bool has_tools = cfg.tools_size() > 0;
    add_op(out, "input", "source");
    auto* llm = add_op(out, "llm", has_tools ? "agent_loop" : "generate_text", cfg.llm_model_id());
    add_op(out, "output", "sink");

    if (!cfg.system_prompt().empty()) {
        (*llm->mutable_params())["system_prompt"] = cfg.system_prompt();
    }
    if (cfg.max_iterations() > 0) {
        (*llm->mutable_params())["max_iterations"] = std::to_string(cfg.max_iterations());
    }
    if (has_tools) {
        // OperatorSpec.params is the only converter→operator channel, so the
        // tool set travels as indexed keys mirrored by AgentLoopNode.
        (*llm->mutable_params())["tool.count"] = std::to_string(cfg.tools_size());
        for (int i = 0; i < cfg.tools_size(); ++i) {
            const auto& tool = cfg.tools(i);
            const std::string prefix = "tool." + std::to_string(i) + ".";
            (*llm->mutable_params())[prefix + "name"] = tool.name();
            (*llm->mutable_params())[prefix + "description"] = tool.description();
            if (!tool.json_schema().empty()) {
                (*llm->mutable_params())[prefix + "json_schema"] = tool.json_schema();
            }
        }
    }

    add_edge(out, "input.out", "llm.in");
    add_edge(out, "llm.token", "output.in");
}

// ---------------------------------------------------------------------------
// TimeSeries — window + anomaly_detect + generate_text.
// ---------------------------------------------------------------------------
void expand_time_series(const runanywhere::v1::TimeSeriesConfig& cfg, PipelineSpec* out) {
    out->set_name("time_series");

    add_op(out, "samples", "source");
    auto* win = add_op(out, "window", "window");
    auto* ad = add_op(out, "anomaly", "anomaly_detect", cfg.anomaly_model_id());
    auto* llm = add_op(out, "llm", "generate_text", cfg.llm_model_id());
    add_op(out, "report", "sink");

    if (cfg.window_size() > 0) {
        (*win->mutable_params())["size"] = std::to_string(cfg.window_size());
    }
    if (cfg.stride() > 0) {
        (*win->mutable_params())["stride"] = std::to_string(cfg.stride());
    }
    if (cfg.anomaly_threshold() > 0.0f) {
        (*ad->mutable_params())["threshold"] = std::to_string(cfg.anomaly_threshold());
    }
    (void)llm;

    add_edge(out, "samples.out", "window.in");
    add_edge(out, "window.out", "anomaly.in");
    add_edge(out, "anomaly.out", "llm.in");
    add_edge(out, "llm.token", "report.in");
}

}  // namespace

rac_result_t convert_solution_to_pipeline(const SolutionConfig& config, PipelineSpec* out_spec) {
    if (out_spec == nullptr)
        return RAC_ERROR_INVALID_ARGUMENT;
    out_spec->Clear();

    switch (config.config_case()) {
        case SolutionConfig::kVoiceAgent:
            expand_voice_agent(config.voice_agent(), out_spec);
            return RAC_SUCCESS;
        case SolutionConfig::kRag:
            return expand_rag(config.rag(), out_spec);
        case SolutionConfig::kAgentLoop:
            expand_agent_loop(config.agent_loop(), out_spec);
            return RAC_SUCCESS;
        case SolutionConfig::kTimeSeries:
            expand_time_series(config.time_series(), out_spec);
            return RAC_SUCCESS;
        case SolutionConfig::CONFIG_NOT_SET:
            rac_error_set_details("SolutionConfig oneof is unset");
            return RAC_ERROR_INVALID_CONFIGURATION;
    }
    rac_error_set_details("SolutionConfig oneof case unrecognised");
    return RAC_ERROR_INVALID_CONFIGURATION;
}

}  // namespace rac::solutions

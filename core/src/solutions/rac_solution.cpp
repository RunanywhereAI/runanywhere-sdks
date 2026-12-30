// SPDX-License-Identifier: Apache-2.0
//
// rac_solution.cpp — T4.7 public C ABI for SolutionRunner.

#include "rac/solutions/rac_solution.h"

#include "pipeline.pb.h"
#include "solutions.pb.h"

#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <variant>

#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_types.h"
#include "rac/features/rag/rac_rag.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/solutions/config_loader.hpp"
#include "rac/solutions/operator_registry.hpp"
#include "rac/solutions/solution_runner.hpp"
#include "yaml_text.hpp"

using rac::solutions::SolutionRunner;

namespace {

SolutionRunner* as_runner(rac_solution_handle_t h) {
    return static_cast<SolutionRunner*>(h);
}

// The engine-backed operator factories (generate_text, transcribe, synthesize,
// detect_voice, embed, retrieve) are not part of the registry's builtin
// scaffolding — they must be registered into the shared OperatorRegistry before
// any pipeline that references them is built, or PipelineExecutor::build() fails
// the operator with RAC_ERROR_FEATURE_NOT_AVAILABLE. Nothing in the C core wired
// this up (only the unit tests registered them, on a private registry), so every
// Voice Agent / RAG / STT / TTS solution failed at build time. Register once,
// here at the solution-create entry, so all SDKs get working solutions.
void ensure_engine_backed_operators_registered() {
    static std::once_flag once;
    std::call_once(once, [] {
        const std::size_t registered = rac::solutions::register_engine_backed_operators(
            rac::solutions::OperatorRegistry::instance());
        if (registered == 0) {
            RAC_LOG_WARNING("Solutions",
                            "register_engine_backed_operators registered 0 operators; "
                            "engine-backed solution steps will fail to build");
        } else {
            RAC_LOG_DEBUG("Solutions", "Registered %zu engine-backed operators", registered);
        }
    });
}

rac_result_t validate_live_rag_session(rac_handle_t rag_session) {
#if !defined(RAC_HAVE_RAG)
    (void)rag_session;
    rac_error_set_details("RAG backend is not available in this build");
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    rac_proto_buffer_t stats;
    rac_proto_buffer_init(&stats);
    const rac_result_t rc = rac_rag_stats_proto(rag_session, &stats);
    std::string detail;
    if (rc != RAC_SUCCESS) {
        detail = stats.error_message ? stats.error_message : "RAG session validation failed";
    }
    rac_proto_buffer_free(&stats);

    if (rc == RAC_SUCCESS)
        return RAC_SUCCESS;

    rac_error_set_details(detail.c_str());
    if (rc == RAC_ERROR_COMPONENT_NOT_READY)
        return RAC_ERROR_INVALID_HANDLE;
    return rc;
#endif
}

}  // namespace

extern "C" {

// Each call below clears the thread's error detail first, so a detail read after a
// failure always belongs to the call that failed.

RAC_API rac_result_t rac_solution_create_from_proto(const void* proto_bytes, size_t len,
                                                    rac_solution_handle_t* out_handle) {
    rac_error_clear_details();
    if (!out_handle)
        return RAC_ERROR_INVALID_ARGUMENT;
    *out_handle = nullptr;
    ensure_engine_backed_operators_registered();

    runanywhere::v1::SolutionConfig config;
    rac_result_t st = rac::solutions::load_solution_from_proto_bytes(proto_bytes, len, &config);
    if (st != RAC_SUCCESS)
        return st;

    auto runner = std::make_unique<SolutionRunner>(config);
    *out_handle = runner.release();
    return RAC_SUCCESS;
}

RAC_API rac_result_t rac_solution_classify_yaml(const char* yaml_text,
                                                rac_solution_kind_t* out_kind) try {
    rac_error_clear_details();
    if (!out_kind)
        return RAC_ERROR_INVALID_ARGUMENT;
    *out_kind = RAC_SOLUTION_KIND_UNKNOWN;
    if (!yaml_text)
        return RAC_ERROR_INVALID_ARGUMENT;

    rac::solutions::YamlConfig config;
    const auto st = rac::solutions::load_yaml_config(yaml_text, config);
    if (st != RAC_SUCCESS)
        return st;

    if (const auto* solution = std::get_if<runanywhere::v1::SolutionConfig>(&config)) {
        if (solution->has_voice_agent())
            *out_kind = RAC_SOLUTION_KIND_VOICE_AGENT;
        else if (solution->has_rag())
            *out_kind = RAC_SOLUTION_KIND_RAG;
        else
            return RAC_ERROR_FEATURE_NOT_AVAILABLE;
    } else {
        *out_kind = RAC_SOLUTION_KIND_PIPELINE;
    }
    return RAC_SUCCESS;
} catch (const std::bad_alloc&) {
    return RAC_ERROR_OUT_OF_MEMORY;
} catch (...) {
    return RAC_ERROR_INTERNAL;
}

RAC_API rac_result_t rac_solution_create_from_yaml(const char* yaml_text,
                                                   rac_solution_handle_t* out_handle) try {
    rac_error_clear_details();
    if (!out_handle)
        return RAC_ERROR_INVALID_ARGUMENT;
    *out_handle = nullptr;
    if (!yaml_text)
        return RAC_ERROR_INVALID_ARGUMENT;
    ensure_engine_backed_operators_registered();

    rac::solutions::YamlConfig config;
    const auto st = rac::solutions::load_yaml_config(yaml_text, config);
    if (st != RAC_SUCCESS)
        return st;
    auto runner = std::visit(
        [](auto& spec) { return std::make_unique<SolutionRunner>(std::move(spec)); }, config);
    *out_handle = runner.release();
    return RAC_SUCCESS;
} catch (const std::bad_alloc&) {
    return RAC_ERROR_OUT_OF_MEMORY;
} catch (...) {
    return RAC_ERROR_INTERNAL;
}

RAC_API rac_result_t rac_solution_attach_rag_session(rac_solution_handle_t handle,
                                                     rac_handle_t rag_session) {
    rac_error_clear_details();
    auto* runner = as_runner(handle);
    if (!runner)
        return RAC_ERROR_INVALID_HANDLE;
    if (!rag_session)
        return RAC_ERROR_INVALID_HANDLE;

    const rac_result_t session_status = validate_live_rag_session(rag_session);
    if (session_status != RAC_SUCCESS)
        return session_status;

    return runner->attach_rag_session(rag_session);
}

RAC_API rac_result_t rac_solution_start(rac_solution_handle_t handle) {
    rac_error_clear_details();
    auto* runner = as_runner(handle);
    if (!runner)
        return RAC_ERROR_INVALID_HANDLE;
    return runner->start();
}

RAC_API rac_result_t rac_solution_stop(rac_solution_handle_t handle) {
    rac_error_clear_details();
    auto* runner = as_runner(handle);
    if (!runner)
        return RAC_ERROR_INVALID_HANDLE;
    runner->stop();
    return RAC_SUCCESS;
}

RAC_API rac_result_t rac_solution_cancel(rac_solution_handle_t handle) {
    rac_error_clear_details();
    auto* runner = as_runner(handle);
    if (!runner)
        return RAC_ERROR_INVALID_HANDLE;
    runner->cancel();
    return RAC_SUCCESS;
}

RAC_API rac_result_t rac_solution_feed(rac_solution_handle_t handle, const char* item) {
    rac_error_clear_details();
    auto* runner = as_runner(handle);
    if (!runner)
        return RAC_ERROR_INVALID_HANDLE;
    if (!item)
        return RAC_ERROR_INVALID_ARGUMENT;
    return runner->feed(rac::solutions::Item::text(std::string(item)));
}

RAC_API rac_result_t rac_solution_close_input(rac_solution_handle_t handle) {
    rac_error_clear_details();
    auto* runner = as_runner(handle);
    if (!runner)
        return RAC_ERROR_INVALID_HANDLE;
    runner->close_input();
    return RAC_SUCCESS;
}

RAC_API void rac_solution_destroy(rac_solution_handle_t handle) {
    auto* runner = as_runner(handle);
    if (!runner)
        return;
    runner->cancel();
    runner->wait();
    delete runner;
}

}  // extern "C"

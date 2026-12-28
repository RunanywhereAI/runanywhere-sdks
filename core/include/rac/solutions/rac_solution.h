/**
 * @file rac_solution.h
 * @brief RunAnywhere Commons — public C ABI for L5 solution runtime (T4.7).
 *
 * A "solution" is a prepackaged pipeline config (PipelineSpec or
 * SolutionConfig) that the core compiles into a GraphScheduler DAG and
 * runs. Front-ends interact with a solution through an opaque handle
 * and this ABI's start / stop / cancel / destroy verbs.
 *
 * The ABI is additive — existing voice-agent / RAG / LLM ABIs are
 * untouched. Two entry points are provided:
 *
 *   rac_solution_create_from_proto(bytes, len, &handle)
 *     Consumes a serialized SolutionConfig protobuf. Mandatory path when the
 *     build includes the Solutions runtime.
 *
 *   rac_solution_create_from_yaml(text, &handle)
 *     Consumes the YAML sugar shipped inside solution packages. The
 *     parser accepts a narrow YAML subset (block mappings, block
 *     sequences, scalars) sufficient for every field in
 *     pipeline.proto / solutions.proto; no external yaml-cpp dep.
 *
 * Both entry points produce the same `rac_solution_handle_t` type, so
 * callers that acquire a handle via one path can freely pass it to the
 * lifecycle verbs defined here.
 */

#ifndef RAC_SOLUTION_H
#define RAC_SOLUTION_H

#include <stddef.h>

#include "rac/core/rac_error.h"
#include "rac/core/rac_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque solution handle (owns a SolutionRunner internally). */
typedef void* rac_solution_handle_t;

/**
 * Construct a solution from a binary-encoded SolutionConfig.
 *
 * @param proto_bytes  Pointer to a serialized SolutionConfig message.
 * @param len          Byte length of the buffer.
 * @param out_handle   Receives the new solution handle on success.
 *
 * @return RAC_SUCCESS, RAC_ERROR_INVALID_ARGUMENT,
 *         RAC_ERROR_FEATURE_NOT_AVAILABLE (when the Solutions runtime is
 *         disabled at build time), RAC_ERROR_DECODING_ERROR, or
 *         RAC_ERROR_INVALID_CONFIGURATION.
 */
RAC_API rac_result_t rac_solution_create_from_proto(const void* proto_bytes, size_t len,
                                                    rac_solution_handle_t* out_handle);

/** Graph selected by the YAML loader, before a host or runner is allocated. */
typedef enum {
    RAC_SOLUTION_KIND_UNKNOWN = 0,
    RAC_SOLUTION_KIND_PIPELINE = 1,
    RAC_SOLUTION_KIND_RAG = 2,
    RAC_SOLUTION_KIND_VOICE_AGENT = 3,
} rac_solution_kind_t;

/**
 * Parse a NUL-terminated document as in rac_solution_create_from_yaml, without
 * creating a runner. On failure, return the loader error and set out_kind to
 * RAC_SOLUTION_KIND_UNKNOWN. Null arguments return RAC_ERROR_INVALID_ARGUMENT.
 * Both YAML entry points return RAC_ERROR_OUT_OF_MEMORY on allocation failure
 * or RAC_ERROR_INTERNAL for other unexpected exceptions.
 */
RAC_API rac_result_t rac_solution_classify_yaml(const char* yaml_text,
                                                rac_solution_kind_t* out_kind);

/**
 * Construct a solution from YAML. The first recognized plain root key with
 * an adjacent colon selects a pipeline (`operators`, `edges`, `options`) or a
 * solution (`voice_agent`, `rag`, `agent_loop`, `time_series`). Quoted `rag`
 * and `voice_agent` count like plain keys. With no such tag, decoded keys
 * count and solution wrappers take precedence. Within a solution, a
 * voice_agent mapping wins over rag. Other wrappers alone are unsupported.
 *
 * @param yaml_text    NUL-terminated YAML document.
 * @param out_handle   Receives the new solution handle on success.
 *
 * @return RAC_SUCCESS or the same error codes as the proto entry
 *         point, plus RAC_ERROR_INVALID_FORMAT on a YAML parse error.
 */
RAC_API rac_result_t rac_solution_create_from_yaml(const char* yaml_text,
                                                   rac_solution_handle_t* out_handle);

/**
 * Attach an existing live RAG session to every `retrieve` operator in this solution.
 *
 * The session is borrowed: the caller remains responsible for keeping it alive
 * while the solution can execute retrieval. This must be called before
 * `rac_solution_start()` because the runner materializes operator nodes from the
 * pipeline spec at start time. Attachment validates that the supplied session is
 * currently registered and open. After a started solution is joined/destroyed,
 * a later restart must attach a live RAG session again.
 *
 * @param handle       Solution handle returned by rac_solution_create_*.
 * @param rag_session  Live RAG session returned by rac_rag_session_create_proto().
 *
 * @return RAC_SUCCESS; RAC_ERROR_FEATURE_NOT_AVAILABLE when the Solutions
 *         runtime or RAG backend is unavailable; RAC_ERROR_INVALID_HANDLE for
 *         a null solution handle or a null/non-live RAG session handle;
 *         RAC_ERROR_INVALID_STATE if already started; or
 *         RAC_ERROR_INVALID_CONFIGURATION if no retrieve operator exists.
 */
RAC_API rac_result_t rac_solution_attach_rag_session(rac_solution_handle_t handle,
                                                     rac_handle_t rag_session);

/**
 * Start the underlying scheduler. Non-blocking; worker threads run in
 * the background until `rac_solution_stop` / `rac_solution_cancel` is
 * called.
 *
 * @return RAC_SUCCESS, RAC_ERROR_INVALID_HANDLE, or
 *         RAC_ERROR_ALREADY_INITIALIZED.
 */
RAC_API rac_result_t rac_solution_start(rac_solution_handle_t handle);

/**
 * Request a graceful shutdown. Input edges are closed, workers drain
 * in-flight items, then exit. Non-blocking; follow with
 * `rac_solution_destroy` (which joins) to observe completion.
 */
RAC_API rac_result_t rac_solution_stop(rac_solution_handle_t handle);

/**
 * Force-cancel the graph. Every blocked push/pop returns within the
 * scheduler's cancellation deadline (~50 ms).
 */
RAC_API rac_result_t rac_solution_cancel(rac_solution_handle_t handle);

/**
 * Feed one item into the root input edge. Intended for pipelines with
 * an externally-driven source (e.g. microphone captures, file feeders,
 * tests). Payload is wrapped as a `text.utf8` solution payload with a typed
 * text body; graphs whose root input expects another payload type reject it
 * with RAC_ERROR_INVALID_ARGUMENT.
 *
 * @return RAC_SUCCESS or RAC_ERROR_COMPONENT_NOT_READY if the solution
 *         has not been started.
 */
RAC_API rac_result_t rac_solution_feed(rac_solution_handle_t handle, const char* item);

/**
 * Close the root input edge. Signals end-of-stream so downstream
 * workers observe EOF and the scheduler drains naturally.
 */
RAC_API rac_result_t rac_solution_close_input(rac_solution_handle_t handle);

/**
 * Cancel, join, and destroy the solution. Always safe; a null handle
 * is a no-op.
 */
RAC_API void rac_solution_destroy(rac_solution_handle_t handle);

#ifdef __cplusplus
}
#endif

#endif /* RAC_SOLUTION_H */

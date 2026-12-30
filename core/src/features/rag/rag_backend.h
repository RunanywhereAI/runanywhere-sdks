/**
 * @file rag_backend.h
 * @brief RAG Pipeline Core — Orchestrates LLM + Embeddings services
 *
 * Follows the Voice Agent pattern: takes pre-created service handles
 * and orchestrates them for RAG (chunking, embedding, vector search,
 * adaptive context accumulation, generation).
 */

#ifndef RUNANYWHERE_RAG_BACKEND_H
#define RUNANYWHERE_RAG_BACKEND_H

#include "bm25_index.h"
#include "rag_chunker.h"
#include "vector_store_usearch.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <vector>

#include "rac/core/rac_types.h"
#include "rac/features/embeddings/rac_embeddings_service.h"
#include "rac/features/llm/rac_llm_service.h"

namespace runanywhere {
namespace rag {

struct RAGBackendConfig {
    // Canonical defaults mirrored from idl/rag.proto `rac_default` annotations
    // (see also Swift RARAGConfiguration.defaults()). These in-struct defaults
    // are what `build_backend_config` (rac_rag_proto_abi.cpp) applies when a
    // caller passes a partial RAGConfiguration (proto zeros), so every platform
    // SDK ends up with the same chunk/retrieval behavior. Keep these in sync
    // with the IDL.
    // Zero means "auto". The proto ABI first asks the loaded embedding service
    // for its dimension; providers that cannot report it until inference (for
    // example QHexRT) leave this unresolved and RAG binds the vector store to
    // the first actual embedding output. A caller-supplied non-zero dimension
    // remains an explicit contract and is validated against model output.
    size_t embedding_dimension = 0;
    size_t top_k = 5;
    // 0.0 (accept-everything) — MiniLM-class cosine similarities rarely exceed
    // ~0.5, and chunking lowers per-chunk similarity, so any positive floor
    // filters out real matches (multi-chunk docs return nothing). top_k bounds
    // the result count instead (matches idl/rag.proto).
    float similarity_threshold = 0.0f;
    size_t max_context_tokens = 2048;
    size_t chunk_size = 512;
    size_t chunk_overlap = 64;
    std::string prompt_template = "Context:\n{context}\n\nQuestion: {query}\n\nAnswer:";
    // When true, fused retrieval candidates are reranked by LLM-pointwise
    // relevance scoring before context assembly (RAGConfiguration.rerank_results).
    bool rerank = false;

    float bm25_k1 = 1.2f;
    float bm25_b = 0.75f;
    int32_t rrf_k = 60;

    std::string embedding_model_id;
};

/**
 * @brief RAG pipeline orchestrator using service handles
 *
 * Coordinates vector store, embeddings service, and LLM service for
 * retrieval-augmented generation. Thread-safe for all operations.
 */
// RAGBackend is an internal implementation class — it is only referenced from
// translation units inside this library and is never exposed through a public
// header. No visibility attribute is needed (and asymmetric visibility on
// non-MSVC vs MSVC previously caused inconsistent ABI behavior).
class RAGBackend {
   public:
    /**
     * @brief Construct RAG pipeline with service handles
     *
     * @param config Pipeline configuration
     * @param llm_service Handle to LLM service (from rac_llm_create)
     * @param embeddings_service Handle to an embeddings service
     * @param owns_services If true, pipeline will destroy services on cleanup
     */
    explicit RAGBackend(const RAGBackendConfig& config, rac_handle_t llm_service,
                        rac_handle_t embeddings_service, bool owns_services);

    ~RAGBackend();

    RAGBackend(const RAGBackend&) = delete;
    RAGBackend& operator=(const RAGBackend&) = delete;

    bool is_initialized() const { return initialized_; }

    /**
     * @brief Chunk, embed and index one document.
     *
     * @param out_error Optional. On failure receives a specific, user-facing
     *        reason ("the embedding model produced no vector …") instead of
     *        leaving the caller to publish the generic "Processing failed".
     *        Every ingest failure the user can act on is distinguishable here.
     */
    bool add_document(const std::string& text, const nlohmann::json& metadata = {},
                      std::string* out_error = nullptr);

    std::vector<SearchResult> search(const std::string& query_text, size_t top_k) const;

    /**
     * @brief End-to-end RAG query.
     *
     * This method constructs a per-call GraphScheduler-driven
     * DAG (Embed → Retrieve → ContextAssembly → LLM) via `run_rag_query()`
     * instead of running the steps imperatively. When `on_token` is non-null,
     * tokens are forwarded as the LLM streams them.
     */
    /**
     * Per-query retrieval overrides taken from RAGQueryOptions
     * (idl/rag.proto). A zero/unset value falls back to the session-level
     * `RAGConfig` defaults (top_k, similarity_threshold).
     */
    struct QueryOverrides {
        int32_t retrieval_top_k = 0;
        // has_similarity_threshold distinguishes an explicit floor (incl. 0.0 =
        // accept everything) from "unset" (fall back to the session default).
        bool has_similarity_threshold = false;
        float similarity_threshold = 0.0f;
        // Multi-query expansion (RAGQueryOptions.enable_multi_query).
        bool enable_multi_query = false;
        int32_t multi_query_count = 0;  // 0 = use default
        // Scoped retrieval: only chunks whose document_id starts with this
        // prefix are eligible. Empty = whole index.
        std::string scope_prefix;
        // BM25 / RRF retrieval tuning overrides. Each field has its own "unset" sentinel
        // meaning "use the session config": bm25_k1 <= 0, bm25_b < 0 (so b = 0, no length
        // normalization, is a real override), rrf_k <= 0.
        float bm25_k1 = 0.0f;
        float bm25_b = -1.0f;
        int32_t rrf_k = 0;
    };

    rac_result_t query(const std::string& question, const rac_llm_options_t* options,
                       rac_llm_result_t* out_result, nlohmann::json& out_metadata,
                       std::function<bool(const std::string&)> on_token = nullptr,
                       const QueryOverrides* overrides = nullptr);

    /**
     * @brief Retrieval-only search (no answer generation).
     *
     * Embed-only sessions are supported. Multi-query expansion and session
     * LLM rerank require an LLM and return RAC_ERROR_INVALID_STATE without one.
     * On success, `out_sources` holds the retrieved chunks (may be empty).
     */
    rac_result_t retrieve(const std::string& question, std::vector<SearchResult>& out_sources,
                          double* out_retrieval_ms = nullptr,
                          const QueryOverrides* overrides = nullptr);

    /** Request cancellation without taking the corpus mutex. */
    rac_result_t cancel_query();

    void clear();
    nlohmann::json get_statistics() const;
    size_t document_count() const;

   private:
    // Must be called with mutex_ held. Initializes the vector store on the
    // first real embedding when the provider could not report its dimension at
    // session creation, or validates an explicit/previously resolved value.
    bool ensure_embedding_dimension_locked(size_t actual_dimension, std::string* out_error);

    std::vector<float> embed_text(const std::string& text,
                                  rac_embeddings_input_type_t input_type) const;
    std::vector<std::vector<float>> embed_documents(const std::vector<std::string>& texts) const;

    std::vector<SearchResult> search_with_embedding(const std::string& query_text, size_t top_k,
                                                    size_t embedding_dimension,
                                                    float similarity_threshold) const;

    std::vector<SearchResult>
    fuse_results(const std::vector<SearchResult>& dense_results,
                 const std::vector<std::pair<std::string, float>>& bm25_results, size_t top_k,
                 int32_t rrf_k) const;

    RAGBackendConfig config_;
    std::unique_ptr<VectorStoreUSearch> vector_store_;
    std::unique_ptr<BM25Index> bm25_index_;
    std::unique_ptr<DocumentChunker> chunker_;

    rac_handle_t llm_service_;
    rac_handle_t embeddings_service_;
    bool owns_services_;

    bool initialized_ = false;
    mutable std::mutex mutex_;
    // Each query owns a fresh cancellation token. Publishing/removing the
    // shared token under a dedicated mutex avoids both failure modes of the
    // old process-wide bool: an early cancel cannot be cleared by query entry,
    // and a completed query cannot poison its successor.
    mutable std::mutex query_state_mutex_;
    std::shared_ptr<std::atomic<bool>> active_query_cancel_;
    size_t next_chunk_id_ = 0;

    // Content-addressed dedup: sha256 of the normalized document text mapped to
    // the chunk IDs created on first ingest and all document metadata entries
    // that share that content hash. Duplicate ingests that overlap an in-flight
    // first ingest wait for its outcome so they link to committed chunks on
    // success or retry on failure/clear(). Each reservation carries a monotonic
    // ID so completion never recreates an entry invalidated by clear().
    // In-memory only — lives for the session, gone on teardown.
    struct IngestedContent {
        uint64_t reservation_id = 0;
        bool in_flight = true;
        std::vector<std::string> chunk_ids;
        std::vector<nlohmann::json> documents;
    };
    void release_ingest_reservation_locked(const std::string& content_hash,
                                           uint64_t reservation_id);
    std::unordered_map<std::string, IngestedContent> ingested_content_;
    std::condition_variable ingest_cv_;
    uint64_t next_ingest_reservation_id_ = 1;
};

}  // namespace rag
}  // namespace runanywhere

#endif  // RUNANYWHERE_RAG_BACKEND_H

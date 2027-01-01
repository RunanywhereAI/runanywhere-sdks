/**
 * @file rag_backend.cpp
 * @brief RAG Pipeline Implementation — calls through LLM + Embeddings vtables
 */

#include "rag_backend.h"

#include "bm25_index.h"
#include "rag_pipeline_graph.h"
#include "vector_store_usearch.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <unordered_set>

#include "rac/core/rac_logger.h"
#include "rac/core/rac_platform_adapter.h"
#include "rac/foundation/rac_sha256.h"

#define LOG_TAG "RAG.Backend"
#define LOGI(...) RAC_LOG_INFO(LOG_TAG, __VA_ARGS__)
#define LOGE(...) RAC_LOG_ERROR(LOG_TAG, __VA_ARGS__)

static const std::string kSystemPrompt =
    "You are a helpful question-answering assistant. "
    "Answer the question using only the provided context passages. "
    "If the context does not contain enough information, say so.";

namespace runanywhere::rag {
namespace {

// Record a specific, user-facing ingest failure. Only the first reason is kept:
// the earliest failure is the cause, and everything after it is a consequence.
void set_error(std::string* out_error, std::string message) {
    if (out_error && out_error->empty()) {
        *out_error = std::move(message);
    }
}

std::string first_string_metadata(const nlohmann::json& metadata,
                                  std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        auto it = metadata.find(key);
        if (it != metadata.end() && it->is_string()) {
            return it->get<std::string>();
        }
    }
    return {};
}

}  // namespace

namespace {

// Normalize text for content-addressing: trim ends and collapse internal
// whitespace runs to a single space, so trivially-different copies of the same
// document hash identically and are not re-embedded.
std::string normalize_for_hash(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    size_t start = 0;
    size_t end = text.size();
    while (start < end && std::isspace(static_cast<unsigned char>(text[start])))
        ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1])))
        --end;
    bool in_space = false;
    for (size_t i = start; i < end; ++i) {
        const char c = text[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!in_space) {
                out.push_back(' ');
                in_space = true;
            }
        } else {
            out.push_back(c);
            in_space = false;
        }
    }
    return out;
}

}  // namespace

RAGBackend::RAGBackend(const RAGBackendConfig& config, rac_handle_t llm_service,
                       rac_handle_t embeddings_service, bool owns_services)
    : config_(config),
      llm_service_(llm_service),
      embeddings_service_(embeddings_service),
      owns_services_(owns_services) {
    if (config.embedding_dimension > 0) {
        VectorStoreConfig store_config;
        store_config.dimension = config.embedding_dimension;
        vector_store_ = std::make_unique<VectorStoreUSearch>(store_config);
    }

    bm25_index_ = std::make_unique<BM25Index>();

    ChunkerConfig chunker_config;
    chunker_config.chunk_size = config.chunk_size;
    chunker_config.chunk_overlap = config.chunk_overlap;
    chunker_ = std::make_unique<DocumentChunker>(chunker_config);

    initialized_ = (embeddings_service_ != nullptr);
    if (config.embedding_dimension > 0) {
        LOGI("RAG pipeline initialized: dim=%zu, chunk_size=%zu, has_llm=%d, has_embed=%d",
             config.embedding_dimension, config.chunk_size, llm_service_ != nullptr,
             embeddings_service_ != nullptr);
    } else {
        LOGI("RAG pipeline initialized: dim=auto, chunk_size=%zu, has_llm=%d, has_embed=%d",
             config.chunk_size, llm_service_ != nullptr, embeddings_service_ != nullptr);
    }
}

RAGBackend::~RAGBackend() {
    clear();
    if (owns_services_) {
        if (llm_service_) {
            rac_llm_destroy(llm_service_);
            llm_service_ = nullptr;
        }
        if (embeddings_service_) {
            rac_embeddings_destroy(embeddings_service_);
            embeddings_service_ = nullptr;
        }
    }
}

// =============================================================================
// Embedding helper — calls through embeddings service vtable
// =============================================================================

bool RAGBackend::ensure_embedding_dimension_locked(size_t actual_dimension,
                                                   std::string* out_error) {
    if (actual_dimension == 0) {
        LOGE("Embedding provider returned an empty vector; cannot resolve RAG dimension");
        set_error(out_error,
                  "The embedding model produced no vector, so this document could not be indexed. "
                  "Reload the embedding model and try again.");
        return false;
    }

    if (config_.embedding_dimension > 0 && config_.embedding_dimension != actual_dimension) {
        LOGE("Embedding dimension mismatch: model produced %zu, pipeline expects %zu",
             actual_dimension, config_.embedding_dimension);
        set_error(out_error, "This embedding model produces " + std::to_string(actual_dimension) +
                                 "-dimension vectors but the index expects " +
                                 std::to_string(config_.embedding_dimension) +
                                 ". Start a new document session with one embedding model.");
        return false;
    }

    if (config_.embedding_dimension == 0) {
        VectorStoreConfig store_config;
        store_config.dimension = actual_dimension;
        try {
            auto vector_store = std::make_unique<VectorStoreUSearch>(store_config);
            vector_store_ = std::move(vector_store);
            config_.embedding_dimension = actual_dimension;
            LOGI("Resolved RAG embedding dimension from model output: %zu", actual_dimension);
        } catch (const std::exception& e) {
            LOGE("Failed to initialize vector store for embedding dimension %zu: %s",
                 actual_dimension, e.what());
            set_error(out_error,
                      std::string("The document index could not be created: ") + e.what());
            return false;
        }
    }

    if (!vector_store_) {
        LOGE("RAG vector store is unavailable after resolving embedding dimension %zu",
             actual_dimension);
        set_error(out_error, "The document index is unavailable, so nothing could be stored.");
        return false;
    }
    return true;
}

std::vector<float> RAGBackend::embed_text(const std::string& text,
                                          rac_embeddings_input_type_t input_type) const {
    if (!embeddings_service_)
        return {};

    rac_embeddings_options_t options = RAC_EMBEDDINGS_OPTIONS_DEFAULT;
    options.input_type = input_type;

    rac_embeddings_result_t result = {};
    rac_result_t status =
        rac_embeddings_embed(embeddings_service_, text.c_str(), &options, &result);

    if (status != RAC_SUCCESS || result.num_embeddings == 0 || !result.embeddings) {
        rac_embeddings_result_free(&result);
        return {};
    }

    std::vector<float> embedding(result.embeddings[0].data,
                                 result.embeddings[0].data + result.embeddings[0].dimension);

    rac_embeddings_result_free(&result);
    return embedding;
}

std::vector<std::vector<float>>
RAGBackend::embed_documents(const std::vector<std::string>& texts) const {
    if (!embeddings_service_ || texts.empty())
        return {};

    std::vector<const char*> c_texts;
    c_texts.reserve(texts.size());
    for (const auto& t : texts) {
        c_texts.push_back(t.c_str());
    }

    rac_embeddings_options_t options = RAC_EMBEDDINGS_OPTIONS_DEFAULT;
    options.input_type = RAC_EMBEDDINGS_INPUT_TYPE_DOCUMENT;
    rac_embeddings_result_t result = {};
    rac_result_t status = rac_embeddings_embed_batch(embeddings_service_, c_texts.data(),
                                                     c_texts.size(), &options, &result);

    if (status != RAC_SUCCESS || result.num_embeddings == 0 || !result.embeddings) {
        rac_embeddings_result_free(&result);
        return {};
    }

    std::vector<std::vector<float>> embeddings;
    embeddings.reserve(result.num_embeddings);
    for (size_t i = 0; i < result.num_embeddings; ++i) {
        embeddings.emplace_back(result.embeddings[i].data,
                                result.embeddings[i].data + result.embeddings[i].dimension);
    }

    rac_embeddings_result_free(&result);
    return embeddings;
}

// =============================================================================
// Document management
// =============================================================================

void RAGBackend::release_ingest_reservation_locked(const std::string& content_hash,
                                                   uint64_t reservation_id) {
    auto it = ingested_content_.find(content_hash);
    if (it != ingested_content_.end() && it->second.reservation_id == reservation_id) {
        ingested_content_.erase(it);
        ingest_cv_.notify_all();
    }
}

bool RAGBackend::add_document(const std::string& text, const nlohmann::json& metadata,
                              std::string* out_error) {
    // Content-addressed dedup: skip re-chunk + re-embed when this exact input
    // (normalized) was already ingested into this index.
    const std::string content_hash = sha256_hex(normalize_for_hash(text));
    uint64_t reservation_id = 0;

    {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            if (!initialized_) {
                LOGE("Pipeline not initialized");
                set_error(
                    out_error,
                    "The document pipeline has no embedding model, so nothing could be indexed.");
                return false;
            }
            auto existing = ingested_content_.find(content_hash);
            if (existing == ingested_content_.end()) {
                // Reserve the hash now, under the lock, so a concurrent ingest
                // of the same content waits for this outcome instead of
                // double-embedding. Released on failure, exception, or clear().
                reservation_id = next_ingest_reservation_id_++;
                IngestedContent entry;
                entry.reservation_id = reservation_id;
                entry.in_flight = true;
                entry.documents.push_back(metadata);
                ingested_content_.emplace(content_hash, std::move(entry));
                break;
            }
            if (existing->second.in_flight) {
                ingest_cv_.wait(lock);
                continue;
            }
            LOGI(
                "Document already ingested (content hash match) — linking metadata, skipping "
                "re-embed");
            auto& entry = existing->second;
            const bool meta_recorded = std::any_of(
                entry.documents.begin(), entry.documents.end(),
                [&metadata](const nlohmann::json& doc_meta) { return doc_meta == metadata; });
            if (!meta_recorded) {
                if (vector_store_ && !entry.chunk_ids.empty()) {
                    for (const auto& chunk_id : entry.chunk_ids) {
                        vector_store_->link_document(chunk_id, metadata);
                    }
                }
                entry.documents.push_back(metadata);
            }
            return true;
        }
    }

    // Release the reservation if any post-reservation step fails or throws.
    // Declared outside all subsequent lock scopes so the lock always unwinds
    // before the guard reacquires mutex_.
    struct ReservationGuard {
        RAGBackend* backend;
        const std::string& hash;
        uint64_t id;
        bool active = true;

        void dismiss() { active = false; }

        ~ReservationGuard() {
            if (active) {
                std::lock_guard<std::mutex> lock(backend->mutex_);
                backend->release_ingest_reservation_locked(hash, id);
            }
        }
    } reservation_guard{this, content_hash, reservation_id};

    auto chunks = chunker_->chunk_document(text);
    LOGI("Split document into %zu chunks", chunks.size());

    if (chunks.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto existing = ingested_content_.find(content_hash);
        if (existing != ingested_content_.end() &&
            existing->second.reservation_id == reservation_id) {
            existing->second.in_flight = false;
            reservation_guard.dismiss();
            ingest_cv_.notify_all();
            return true;
        }
        reservation_guard.dismiss();
        set_error(out_error,
                  "The document index was cleared while this document was being indexed.");
        return false;
    }

    std::vector<std::string> chunk_texts;
    chunk_texts.reserve(chunks.size());
    for (const auto& chunk_obj : chunks) {
        chunk_texts.push_back(chunk_obj.text);
    }

    auto embeddings = embed_documents(chunk_texts);

    if (embeddings.empty()) {
        LOGI("Batch embedding unavailable, falling back to single embedding");
        embeddings.reserve(chunks.size());
        for (const auto& chunk_obj : chunks) {
            embeddings.push_back(embed_text(chunk_obj.text, RAC_EMBEDDINGS_INPUT_TYPE_DOCUMENT));
        }
    }

    if (embeddings.size() != chunks.size()) {
        LOGE("Embedding count mismatch: got %zu, expected %zu", embeddings.size(), chunks.size());
        set_error(out_error, "The embedding model returned " + std::to_string(embeddings.size()) +
                                 " vectors for " + std::to_string(chunks.size()) +
                                 " passages, so this document could not be indexed.");
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    auto existing = ingested_content_.find(content_hash);
    if (existing == ingested_content_.end() || existing->second.reservation_id != reservation_id) {
        reservation_guard.dismiss();
        LOGI("Document ingest aborted because its reservation was invalidated by clear()");
        set_error(out_error,
                  "The document index was cleared while this document was being indexed.");
        return false;
    }

    // Some embedding providers cannot report a dimension before their first
    // inference. Bind an auto-dimension pipeline to the first real output;
    // explicit dimensions and subsequent outputs are validated here before
    // any chunk reaches the index.
    const size_t actual_dimension = embeddings.empty() ? 0 : embeddings.front().size();
    if (!ensure_embedding_dimension_locked(actual_dimension, out_error)) {
        return false;
    }
    const size_t embedding_dimension = config_.embedding_dimension;

    // Truncate the source preview at a UTF-8 character boundary, not a raw
    // byte offset: a mid-sequence cut emits invalid UTF-8, which strict proto
    // decoders (e.g. SwiftProtobuf) reject when this flows into RAGResult's
    // string fields. Lenient decoders (Android/Wire, Flutter/dart) tolerated
    // it via U+FFFD substitution, masking the corruption on those platforms.
    size_t preview_len = text.size() < 100 ? text.size() : 100;
    while (preview_len > 0 && preview_len < text.size() &&
           (static_cast<unsigned char>(text[preview_len]) & 0xC0) == 0x80) {
        --preview_len;
    }
    std::string source_preview = text.substr(0, preview_len);
    std::vector<DocumentChunk> doc_chunks;
    std::vector<std::string> chunk_ids;
    doc_chunks.reserve(chunks.size());
    chunk_ids.reserve(chunks.size());

    for (size_t i = 0; i < chunks.size(); ++i) {
        // Atomic ingest: if any chunk failed to embed (empty vector from
        // embed_text fallback) or returned the wrong dimension, abort the
        // whole document instead of silently skipping. Skipping leaves the
        // caller's RAGStatistics looking like a successful ingest while
        // future queries against those chunks silently never match — data
        // loss without notification. Callers see this as
        // RAC_ERROR_PROCESSING_FAILED via rac_rag_ingest_proto.
        if (embeddings[i].size() != embedding_dimension) {
            LOGE(
                "Embedding dimension mismatch at chunk %zu: got %zu, expected %zu; aborting "
                "document ingest",
                i, embeddings[i].size(), embedding_dimension);
            set_error(out_error, embeddings[i].empty()
                                     ? "The embedding model produced no vector for passage " +
                                           std::to_string(i + 1) + " of " +
                                           std::to_string(chunks.size()) +
                                           ", so this document could not be indexed."
                                     : "The embedding model changed vector size mid-document, so "
                                       "this document could not be indexed.");
            return false;
        }

        DocumentChunk chunk;
        chunk.id = "chunk_" + std::to_string(next_chunk_id_++);
        chunk.text = chunks[i].text;
        chunk.embedding = std::move(embeddings[i]);
        chunk.metadata = metadata;
        chunk.metadata["source_text"] = source_preview;
        chunk_ids.push_back(chunk.id);
        doc_chunks.push_back(std::move(chunk));
    }

    std::vector<std::pair<std::string, std::string>> bm25_chunks;
    if (bm25_index_ && !doc_chunks.empty()) {
        bm25_chunks.reserve(doc_chunks.size());
        for (const auto& chunk : doc_chunks) {
            bm25_chunks.emplace_back(chunk.id, chunk.text);
        }
    }

    auto rollback_bm25 = [&]() {
        if (!bm25_index_)
            return;
        for (const auto& chunk : doc_chunks) {
            bm25_index_->remove_chunk(chunk.id);
        }
    };

    if (bm25_index_ && !bm25_chunks.empty()) {
        try {
            bm25_index_->add_chunks_batch(bm25_chunks);
        } catch (...) {
            rollback_bm25();
            throw;
        }
    }

    if (!doc_chunks.empty()) {
        bool stored = false;
        try {
            stored = vector_store_->add_chunks_batch(doc_chunks);
        } catch (...) {
            rollback_bm25();
            throw;
        }
        if (!stored) {
            rollback_bm25();
            LOGE("Failed to add chunks batch to vector store");
            set_error(out_error, "The document index rejected this document's passages.");
            return false;
        }
    }

    auto& entry = existing->second;
    entry.chunk_ids = std::move(chunk_ids);
    entry.in_flight = false;
    reservation_guard.dismiss();
    ingest_cv_.notify_all();

    LOGI("Successfully added %zu chunks from document", doc_chunks.size());
    return true;
}

// =============================================================================
// Search — retrieve top-k chunks from vector store
// =============================================================================

std::vector<SearchResult> RAGBackend::search(const std::string& query_text, size_t top_k) const {
    size_t embedding_dimension;
    float similarity_threshold;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!vector_store_ || config_.embedding_dimension == 0) {
            LOGE("Cannot search before the embedding dimension is resolved by document ingest");
            return {};
        }
        embedding_dimension = config_.embedding_dimension;
        similarity_threshold = config_.similarity_threshold;
    }

    return search_with_embedding(query_text, top_k, embedding_dimension, similarity_threshold);
}

std::vector<SearchResult> RAGBackend::search_with_embedding(const std::string& query_text,
                                                            size_t top_k,
                                                            size_t embedding_dimension,
                                                            float similarity_threshold) const {
    if (!initialized_)
        return {};

    try {
        auto query_embedding = embed_text(query_text, RAC_EMBEDDINGS_INPUT_TYPE_QUERY);

        if (query_embedding.size() != embedding_dimension) {
            LOGE("Query embedding dimension mismatch");
            return {};
        }

        auto dense_results = vector_store_->search(query_embedding, top_k, similarity_threshold);

        // BM25 keyword search
        std::vector<std::pair<std::string, float>> bm25_results;
        if (bm25_index_ && top_k > 0) {
            // Same session tuning the query path uses, so this route cannot silently diverge.
            // Score and sort once, then skip uncommitted BM25-only hits before taking top_k.
            const auto all_bm25 = bm25_index_->search(
                query_text, std::numeric_limits<size_t>::max(), config_.bm25_k1, config_.bm25_b);
            bm25_results.reserve(std::min(all_bm25.size(), top_k));
            for (const auto& [id, score] : all_bm25) {
                if (vector_store_ && !vector_store_->get_chunk(id))
                    continue;
                bm25_results.emplace_back(id, score);
                if (bm25_results.size() >= top_k)
                    break;
            }
        }

        auto fused = fuse_results(dense_results, bm25_results, top_k, config_.rrf_k);
        LOGI("Hybrid search: %zu dense, %zu bm25, %zu fused", dense_results.size(),
             bm25_results.size(), fused.size());

        return fused;

    } catch (const std::exception& e) {
        LOGE("Search failed: %s", e.what());
        return {};
    }
}

// =============================================================================
// Reciprocal Rank Fusion (RRF) — merges dense + BM25 results
// =============================================================================

std::vector<SearchResult>
RAGBackend::fuse_results(const std::vector<SearchResult>& dense_results,
                         const std::vector<std::pair<std::string, float>>& bm25_results,
                         size_t top_k, int32_t rrf_k) const {
    // rrf_k <= 0 means "unset": fall back to the classic RRF constant of 60.
    // Accumulate in double, like fuse_rankings: with a large rrf_k adjacent float
    // denominators round to the same value and would tie unrelated candidates.
    const double kRRFConstant = rrf_k > 0 ? static_cast<double>(rrf_k) : 60.0;
    // Best achievable fused score: rank 1 in both lists, so the normaliser must follow the same
    // constant as the rank terms rather than the hardcoded 60.
    const double kMaxRRFScore = 2.0 / (kRRFConstant + 1.0);

    if (bm25_results.empty())
        return dense_results;

    size_t missing_rank = top_k + 1;

    // Build RRF scores: chunk_id -> accumulated rrf score
    std::unordered_map<std::string, double> rrf_scores;

    for (size_t i = 0; i < dense_results.size(); ++i) {
        double rank_score = 1.0 / (kRRFConstant + static_cast<double>(i + 1));
        rrf_scores[dense_results[i].id] += rank_score;
    }

    for (size_t i = 0; i < bm25_results.size(); ++i) {
        double rank_score = 1.0 / (kRRFConstant + static_cast<double>(i + 1));
        rrf_scores[bm25_results[i].first] += rank_score;
    }

    double missing_score = 1.0 / (kRRFConstant + static_cast<double>(missing_rank));

    std::unordered_set<std::string> dense_ids;
    for (const auto& r : dense_results)
        dense_ids.insert(r.id);

    std::unordered_set<std::string> bm25_ids;
    for (const auto& r : bm25_results)
        bm25_ids.insert(r.first);

    for (auto& [id, score] : rrf_scores) {
        if (dense_ids.find(id) == dense_ids.end()) {
            score += missing_score;  // Not in dense → add missing-rank dense score
        }
        if (bm25_ids.find(id) == bm25_ids.end()) {
            score += missing_score;  // Not in BM25 → add missing-rank BM25 score
        }
    }

    std::unordered_map<std::string, const SearchResult*> dense_map;
    for (const auto& r : dense_results) {
        dense_map[r.id] = &r;
    }

    std::vector<std::pair<std::string, double>> sorted_ids;
    sorted_ids.reserve(rrf_scores.size());
    for (const auto& [id, score] : rrf_scores) {
        sorted_ids.emplace_back(id, score);
    }
    // Ties break on id so the order never depends on unordered_map iteration.
    std::sort(sorted_ids.begin(), sorted_ids.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });

    std::vector<SearchResult> fused;
    fused.reserve(std::min(sorted_ids.size(), top_k));

    for (const auto& [id, rrf_score] : sorted_ids) {
        if (fused.size() >= top_k)
            break;

        const double normalized = std::min(1.0, std::max(0.0, rrf_score / kMaxRRFScore));

        auto dense_it = dense_map.find(id);
        if (dense_it != dense_map.end()) {
            SearchResult result = *(dense_it->second);
            result.score = static_cast<float>(normalized);
            fused.push_back(std::move(result));
        } else {
            SearchResult result;
            result.id = id;
            result.score = static_cast<float>(normalized);

            if (vector_store_) {
                auto chunk = vector_store_->get_chunk(id);
                if (!chunk)
                    continue;
                result.text = chunk->text;
                result.metadata = chunk->metadata;
            }

            fused.push_back(std::move(result));
        }
    }

    return fused;
}

// =============================================================================
// Query — GraphScheduler-driven DAG
// =============================================================================
//
// The entire orchestration (embed → retrieve → assemble →
// generate) now lives in `run_rag_query()` which builds and runs a typed
// `GraphScheduler` per call. This method is just the snapshot+dispatch
// shim that hands the right inputs to the graph and translates its
// `RAGGraphResult` into the legacy `rac_llm_result_t` + metadata JSON
// pair that the public C ABI returns.

rac_result_t RAGBackend::query(const std::string& question, const rac_llm_options_t* options,
                               rac_llm_result_t* out_result, nlohmann::json& out_metadata,
                               std::function<bool(const std::string&)> on_token,
                               const QueryOverrides* overrides) {
    auto request_cancel = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> state_lock(query_state_mutex_);
        if (active_query_cancel_) {
            LOGE("A RAG query is already active for this session");
            return RAC_ERROR_INVALID_STATE;
        }
        active_query_cancel_ = request_cancel;
    }
    // Every return path retires exactly this request token. A later query gets
    // a distinct false token rather than resetting shared cancellation state.
    std::unique_ptr<void, std::function<void(void*)>> request_scope(
        reinterpret_cast<void*>(1), [this, request_cancel](void*) {
            std::lock_guard<std::mutex> state_lock(query_state_mutex_);
            if (active_query_cancel_.get() == request_cancel.get()) {
                active_query_cancel_.reset();
            }
        });
    RAGGraphInputs g_in;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_ || !llm_service_) {
            LOGE("Pipeline not initialized or LLM service not available");
            return RAC_ERROR_INVALID_STATE;
        }
        if (!vector_store_ || config_.embedding_dimension == 0) {
            LOGE("RAG query requires at least one successfully embedded document");
            return RAC_ERROR_INVALID_STATE;
        }
        g_in.llm_service = llm_service_;
        g_in.embeddings_service = embeddings_service_;
        g_in.vector_store = vector_store_.get();
        g_in.bm25_index = bm25_index_.get();
        g_in.embedding_dimension = config_.embedding_dimension;
        g_in.top_k = config_.top_k;
        g_in.similarity_threshold = config_.similarity_threshold;
        g_in.max_context_tokens = config_.max_context_tokens;
        g_in.prompt_template = config_.prompt_template;
        g_in.rerank = config_.rerank;
        g_in.bm25_k1 = config_.bm25_k1;
        g_in.bm25_b = config_.bm25_b;
        g_in.rrf_k = config_.rrf_k;
    }

    // Per-query overrides from RAGQueryOptions (idl/rag.proto). Zero/unset
    // values fall back to the session-level RAGConfig defaults captured
    // above so this stays backward-compatible with callers that omit them.
    if (overrides != nullptr) {
        if (overrides->retrieval_top_k > 0) {
            g_in.top_k = static_cast<size_t>(overrides->retrieval_top_k);
        }
        // Honor an explicit floor including 0.0 (accept-all); unset falls back.
        if (overrides->has_similarity_threshold) {
            g_in.similarity_threshold = overrides->similarity_threshold;
        }
        g_in.enable_multi_query = overrides->enable_multi_query;
        if (overrides->multi_query_count > 0) {
            g_in.multi_query_count = static_cast<size_t>(overrides->multi_query_count);
        }
        g_in.scope_prefix = overrides->scope_prefix;
        if (overrides->bm25_k1 > 0.0f) {
            g_in.bm25_k1 = overrides->bm25_k1;
        }
        if (overrides->bm25_b >= 0.0f) {
            g_in.bm25_b = overrides->bm25_b;
        }
        if (overrides->rrf_k > 0) {
            g_in.rrf_k = overrides->rrf_k;
        }
    }

    g_in.question = question;
    g_in.llm_options = options ? *options : RAC_LLM_OPTIONS_DEFAULT;
    g_in.system_prompt = kSystemPrompt;
    g_in.cancel_requested = request_cancel.get();

    auto t_start = std::chrono::high_resolution_clock::now();
    RAGGraphResult g_out;
    rac_result_t status = run_rag_query(g_in, std::move(on_token), g_out);
    auto t_end = std::chrono::high_resolution_clock::now();
    const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();

    if (status != RAC_SUCCESS)
        return status;

    if (out_result) {
        if (!g_out.answer.empty()) {
            out_result->text = rac_strdup(g_out.answer.c_str());
            if (out_result->text == nullptr) {
                return RAC_ERROR_OUT_OF_MEMORY;
            }
        } else {
            out_result->text = nullptr;
        }
        out_result->completion_tokens = 0;
        out_result->prompt_tokens = 0;
        out_result->total_tokens = 0;
        out_result->total_time_ms = total_ms;
        out_result->tokens_per_second = 0;
        out_result->time_to_first_token_ms = 0;
    }

    if (g_out.sources.empty()) {
        out_metadata["reason"] = "no_context";
        return RAC_SUCCESS;
    }

    out_metadata["chunks_used"] = g_out.sources.size();
    out_metadata["context_used"] = g_out.assembled_context;

    nlohmann::json sources = nlohmann::json::array();
    for (const auto& result : g_out.sources) {
        nlohmann::json source;
        source["id"] = result.id;
        source["score"] = result.score;
        source["text"] = result.text;
        const std::string source_document =
            first_string_metadata(result.metadata, {"source_document", "source", "filename"});
        if (!source_document.empty()) {
            source["source_document"] = source_document;
        }
        if (result.metadata.contains("source_text")) {
            source["source"] = result.metadata["source_text"];
        }
        sources.push_back(source);
    }
    out_metadata["sources"] = sources;
    return RAC_SUCCESS;
}

rac_result_t RAGBackend::retrieve(const std::string& question,
                                  std::vector<SearchResult>& out_sources, double* out_retrieval_ms,
                                  const QueryOverrides* overrides) {
    out_sources.clear();
    if (out_retrieval_ms)
        *out_retrieval_ms = 0.0;

    auto request_cancel = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> state_lock(query_state_mutex_);
        if (active_query_cancel_) {
            LOGE("A RAG query is already active for this session");
            return RAC_ERROR_INVALID_STATE;
        }
        active_query_cancel_ = request_cancel;
    }
    std::unique_ptr<void, std::function<void(void*)>> request_scope(
        reinterpret_cast<void*>(1), [this, request_cancel](void*) {
            std::lock_guard<std::mutex> state_lock(query_state_mutex_);
            if (active_query_cancel_.get() == request_cancel.get()) {
                active_query_cancel_.reset();
            }
        });

    RAGGraphInputs g_in;
    bool wants_llm_features = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_ || !embeddings_service_) {
            LOGE("Pipeline not initialized or embeddings service not available");
            return RAC_ERROR_INVALID_STATE;
        }
        if (!vector_store_ || config_.embedding_dimension == 0) {
            LOGE("RAG search requires at least one successfully embedded document");
            return RAC_ERROR_INVALID_STATE;
        }
        g_in.llm_service = llm_service_;
        g_in.embeddings_service = embeddings_service_;
        g_in.vector_store = vector_store_.get();
        g_in.bm25_index = bm25_index_.get();
        g_in.embedding_dimension = config_.embedding_dimension;
        g_in.top_k = config_.top_k;
        g_in.similarity_threshold = config_.similarity_threshold;
        g_in.max_context_tokens = config_.max_context_tokens;
        g_in.prompt_template = config_.prompt_template;
        g_in.rerank = config_.rerank;
        g_in.bm25_k1 = config_.bm25_k1;
        g_in.bm25_b = config_.bm25_b;
        g_in.rrf_k = config_.rrf_k;
        wants_llm_features = config_.rerank;
    }

    if (overrides != nullptr) {
        if (overrides->retrieval_top_k > 0) {
            g_in.top_k = static_cast<size_t>(overrides->retrieval_top_k);
        }
        if (overrides->has_similarity_threshold) {
            g_in.similarity_threshold = overrides->similarity_threshold;
        }
        g_in.enable_multi_query = overrides->enable_multi_query;
        if (overrides->multi_query_count > 0) {
            g_in.multi_query_count = static_cast<size_t>(overrides->multi_query_count);
        }
        g_in.scope_prefix = overrides->scope_prefix;
        if (overrides->bm25_k1 > 0.0f) {
            g_in.bm25_k1 = overrides->bm25_k1;
        }
        if (overrides->bm25_b >= 0.0f) {
            g_in.bm25_b = overrides->bm25_b;
        }
        if (overrides->rrf_k > 0) {
            g_in.rrf_k = overrides->rrf_k;
        }
        wants_llm_features = wants_llm_features || overrides->enable_multi_query;
    }

    if (wants_llm_features && !g_in.llm_service) {
        LOGE("RAG search multi-query/rerank requires a session LLM");
        return RAC_ERROR_INVALID_STATE;
    }

    g_in.question = question;
    g_in.llm_options = RAC_LLM_OPTIONS_DEFAULT;
    g_in.system_prompt = kSystemPrompt;
    g_in.cancel_requested = request_cancel.get();

    auto t_start = std::chrono::high_resolution_clock::now();
    RAGGraphResult g_out;
    rac_result_t status = run_rag_retrieve(g_in, g_out);
    auto t_end = std::chrono::high_resolution_clock::now();
    if (out_retrieval_ms) {
        *out_retrieval_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
    }
    if (status != RAC_SUCCESS)
        return status;

    out_sources = std::move(g_out.sources);
    return RAC_SUCCESS;
}

rac_result_t RAGBackend::cancel_query() {
    std::lock_guard<std::mutex> state_lock(query_state_mutex_);
    if (!active_query_cancel_) {
        // Idempotent idle cancellation must not affect a future query or its
        // provider session.
        return RAC_SUCCESS;
    }
    active_query_cancel_->store(true, std::memory_order_release);
    // Do not acquire mutex_: the query thread may be blocked inside the
    // provider while this call is delivered from a different thread. Keep the
    // small request-state lock through provider cancel so this request cannot
    // retire and publish a successor between selecting the token and issuing
    // its native cancel.
    const rac_result_t rc = llm_service_ ? rac_llm_cancel(llm_service_) : RAC_SUCCESS;
    return rc;
}

// =============================================================================
// Utility
// =============================================================================

void RAGBackend::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (vector_store_)
        vector_store_->clear();
    if (bm25_index_)
        bm25_index_->clear();
    next_chunk_id_ = 0;
    ingested_content_.clear();
    ingest_cv_.notify_all();
}

nlohmann::json RAGBackend::get_statistics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    nlohmann::json stats;
    if (vector_store_)
        stats = vector_store_->get_statistics();

    stats["bm25_chunks"] = bm25_index_ ? bm25_index_->size() : 0;
    stats["config"] = {{"embedding_dimension", config_.embedding_dimension},
                       {"top_k", config_.top_k},
                       {"similarity_threshold", config_.similarity_threshold},
                       {"chunk_size", config_.chunk_size},
                       {"chunk_overlap", config_.chunk_overlap}};
    return stats;
}

size_t RAGBackend::document_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return vector_store_ ? vector_store_->size() : 0;
}

}  // namespace runanywhere::rag

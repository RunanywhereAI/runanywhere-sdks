/**
 * @file vector_store_usearch.cpp
 * @brief Vector Store Implementation using USearch
 */

#include "vector_store_usearch.h"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <usearch/index_dense.hpp>

#include "rac/core/rac_logger.h"

#define LOG_TAG "RAG.VectorStore"
#define LOGI(...) RAC_LOG_INFO(LOG_TAG, __VA_ARGS__)
#define LOGW(...) RAC_LOG_WARNING(LOG_TAG, __VA_ARGS__)
#define LOGE(...) RAC_LOG_ERROR(LOG_TAG, __VA_ARGS__)

namespace runanywhere::rag {

using namespace unum::usearch;

// =============================================================================
// IMPLEMENTATION
// =============================================================================

class VectorStoreUSearch::Impl {
   public:
    explicit Impl(const VectorStoreConfig& config) : config_(config) {
        if (config.dimension == 0) {
            throw std::invalid_argument("Vector store embedding dimension must be greater than 0");
        }

        // Configure USearch index
        index_dense_config_t usearch_config;
        usearch_config.connectivity = config.connectivity;
        usearch_config.expansion_add = config.expansion_add;
        usearch_config.expansion_search = config.expansion_search;

        // Create metric for cosine similarity. Quantize further for RAM, switch to f32 for
        // precision
        metric_punned_t metric(static_cast<std::size_t>(config.dimension), metric_kind_t::cos_k,
                               scalar_kind_t::f16_k);

        // Create index
        auto result = index_dense_t::make(metric, usearch_config);
        // USearch errors throw when destroyed unless released first.
        if (const char* error = result.error.release()) {
            RAC_LOG_ERROR(LOG_TAG, "Failed to create USearch index: %s", error);
            throw std::runtime_error("Failed to create USearch index");
        }
        index_ = std::move(result.index);

        // Reserve capacity
        index_.reserve(config.max_elements);
        LOGI("Created vector store: dim=%zu, max=%zu, connectivity=%zu, quantization=f16",
             config.dimension, config.max_elements, config.connectivity);
    }

    bool add_chunk(const DocumentChunk& chunk) { return add_chunks_batch({chunk}); }

    // Adds every valid chunk, or none: a document must not end up half indexed.
    bool add_chunks_batch(const std::vector<DocumentChunk>& chunks) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::size_t first_key = next_key_;

        bool stored = false;
        try {
            stored = reserve_for(chunks.size()) && insert_valid(chunks);
        } catch (const std::exception& e) {
            RAC_LOG_ERROR(LOG_TAG, "Failed to add chunks: %s", e.what());
        }
        if (!stored) {
            for (std::size_t key = first_key; key < next_key_; ++key) {
                discard(key);
            }
        }
        return stored && next_key_ > first_key;
    }

    std::vector<SearchResult> search(const std::vector<float>& query_embedding, size_t top_k,
                                     float threshold) const {
        std::lock_guard<std::mutex> lock(mutex_);

        if (query_embedding.size() != config_.dimension) {
            RAC_LOG_ERROR(LOG_TAG, "Invalid query embedding dimension");
            return {};
        }

        if (chunks_.empty()) {
            return {};
        }

        // Search for the closest K matches among the chunks we still hold.
        auto matches =
            index_.filtered_search(query_embedding.data(), top_k, [this](std::size_t key) {
                return chunks_.find(key) != chunks_.end();
            });

        RAC_LOG_INFO(LOG_TAG, "USearch returned %zu matches from %zu total vectors", matches.size(),
                     chunks_.size());

        // Real-RAG retrieval: let top_k (+ downstream fusion/rerank) do the
        // selecting rather than an absolute cosine floor. all-MiniLM-class
        // scores are low and often near-zero/negative even for relevant chunks,
        // so any positive floor silently drops real matches (a multi-chunk doc
        // then retrieves nothing). Only apply a floor when the caller explicitly
        // set a positive threshold; <= 0 means accept-all, ranked by score.
        const bool apply_floor = threshold > 0.0f;
        if (threshold > 0.5f) {
            LOGW(
                "Similarity threshold %.2f is high — dense embeddings (e.g. all-MiniLM) rarely "
                "exceed 0.3-0.5",
                threshold);
        }

        std::vector<SearchResult> results;
        results.reserve(matches.size());

        for (std::size_t i = 0; i < matches.size(); ++i) {
            auto key = matches[i].member.key;
            float distance = matches[i].distance;

            // Convert distance to similarity (cosine distance -> similarity)
            // USearch cosine distance is 1 - cosine_similarity
            float similarity = 1.0f - distance;

            if (apply_floor && similarity < threshold) {
                continue;
            }

            const DocumentChunk& chunk = chunks_.at(key);
            SearchResult result;
            result.id = chunk.id;
            result.text = chunk.text;
            result.score = similarity;
            result.metadata = chunk.metadata;
            results.push_back(std::move(result));
        }

        return results;
    }

    std::optional<DocumentChunk> get_chunk(const std::string& chunk_id) const {
        std::lock_guard<std::mutex> lock(mutex_);

        auto it = id_to_key_.find(chunk_id);
        if (it == id_to_key_.end()) {
            return std::nullopt;
        }

        auto chunk_it = chunks_.find(it->second);
        if (chunk_it == chunks_.end()) {
            return std::nullopt;
        }

        return chunk_it->second;
    }

    bool link_document(const std::string& chunk_id, const nlohmann::json& metadata) {
        std::lock_guard<std::mutex> lock(mutex_);

        auto it = id_to_key_.find(chunk_id);
        if (it == id_to_key_.end()) {
            return false;
        }
        auto chunk_it = chunks_.find(it->second);
        if (chunk_it == chunks_.end()) {
            return false;
        }

        auto& chunk_meta = chunk_it->second.metadata;
        if (!chunk_meta.is_object()) {
            chunk_meta = nlohmann::json::object();
        }

        auto& doc_ids = chunk_meta["document_ids"];
        if (!doc_ids.is_array()) {
            doc_ids = nlohmann::json::array();
            auto existing_id = chunk_meta.find("document_id");
            if (existing_id != chunk_meta.end() && existing_id->is_string() &&
                !existing_id->get<std::string>().empty()) {
                doc_ids.push_back(*existing_id);
            }
        }
        auto new_id = metadata.find("document_id");
        if (new_id != metadata.end() && new_id->is_string() &&
            !new_id->get<std::string>().empty()) {
            const std::string id_str = new_id->get<std::string>();
            const bool already_present =
                std::any_of(doc_ids.begin(), doc_ids.end(), [&id_str](const nlohmann::json& v) {
                    return v.is_string() && v == id_str;
                });
            if (!already_present) {
                doc_ids.push_back(id_str);
            }
        }

        auto& aliases = chunk_meta["document_aliases"];
        if (!aliases.is_array()) {
            aliases = nlohmann::json::array();
        }
        const bool alias_present =
            std::any_of(aliases.begin(), aliases.end(),
                        [&metadata](const nlohmann::json& v) { return v == metadata; });
        if (!alias_present) {
            aliases.push_back(metadata);
        }

        return true;
    }

    bool remove_chunk(const std::string& chunk_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = id_to_key_.find(chunk_id);
        if (it == id_to_key_.end()) {
            return false;
        }
        discard(it->second);
        return true;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        index_.clear();
        chunks_.clear();
        id_to_key_.clear();
        next_key_ = 0;  // Reset counter
        RAC_LOG_INFO(LOG_TAG, "Cleared vector store");
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return chunks_.size();
    }

    size_t memory_usage() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return index_.memory_usage();
    }

    nlohmann::json get_statistics() const {
        std::lock_guard<std::mutex> lock(mutex_);

        nlohmann::json stats;
        stats["num_chunks"] = chunks_.size();
        stats["dimension"] = config_.dimension;
        stats["memory_bytes"] = index_.memory_usage();
        stats["connectivity"] = config_.connectivity;
        stats["max_elements"] = config_.max_elements;

        return stats;
    }

    std::vector<std::pair<std::string, std::string>> all_chunk_texts() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::pair<std::string, std::string>> out;
        out.reserve(chunks_.size());
        for (const auto& [key, chunk] : chunks_) {
            (void)key;
            out.emplace_back(chunk.id, chunk.text);
        }
        return out;
    }

   private:
    // The helpers below expect the caller to hold mutex_.

    bool accepts(const DocumentChunk& chunk) const {
        if (chunk.embedding.size() != config_.dimension) {
            RAC_LOG_ERROR(LOG_TAG, "Invalid embedding dimension: %zu (expected %zu)",
                          chunk.embedding.size(), config_.dimension);
            return false;
        }
        if (id_to_key_.find(chunk.id) != id_to_key_.end()) {
            RAC_LOG_ERROR(LOG_TAG, "Duplicate chunk ID: %s", chunk.id.c_str());
            return false;
        }
        return true;
    }

    // USearch never grows on its own: adding past the reserved capacity fails.
    bool reserve_for(std::size_t additional) {
        const std::size_t needed = index_.size() + additional;
        if (needed <= index_.capacity()) {
            return true;
        }
        if (index_.try_reserve(std::max(needed, index_.capacity() * 2))) {
            return true;
        }
        RAC_LOG_ERROR(LOG_TAG, "Out of memory growing the index to %zu chunks", needed);
        return false;
    }

    // Skips invalid chunks. Returns false when the index refuses one.
    bool insert_valid(const std::vector<DocumentChunk>& chunks) {
        for (const auto& chunk : chunks) {
            if (!accepts(chunk)) {
                continue;
            }
            const std::size_t key = next_key_++;
            chunks_[key] = DocumentChunk{chunk.id, chunk.text, {}, chunk.metadata};
            id_to_key_[chunk.id] = key;

            auto result = index_.add(key, chunk.embedding.data());
            if (const char* error = result.error.release()) {
                RAC_LOG_ERROR(LOG_TAG, "Failed to add chunk to index: %s", error);
                return false;
            }
        }
        return true;
    }

    // chunks_ decides what exists: search() and size() ignore a vector without
    // an entry there, so the chunk is gone even if USearch cannot free its slot.
    void discard(std::size_t key) {
        auto it = chunks_.find(key);
        if (it == chunks_.end()) {
            return;
        }
        id_to_key_.erase(it->second.id);
        chunks_.erase(it);

        auto result = index_.remove(key);
        if (const char* error = result.error.release()) {
            RAC_LOG_ERROR(LOG_TAG, "Failed to free the index slot of a chunk: %s", error);
        }
    }

    VectorStoreConfig config_;
    index_dense_t index_;
    std::unordered_map<std::size_t, DocumentChunk> chunks_;
    std::unordered_map<std::string, std::size_t> id_to_key_;
    std::size_t next_key_ = 0;  // Monotonically increasing counter for collision-free keys
    mutable std::mutex mutex_;
};

// =============================================================================
// PUBLIC API
// =============================================================================

VectorStoreUSearch::VectorStoreUSearch(const VectorStoreConfig& config)
    : impl_(std::make_unique<Impl>(config)) {}

VectorStoreUSearch::~VectorStoreUSearch() = default;

bool VectorStoreUSearch::add_chunk(const DocumentChunk& chunk) {
    return impl_->add_chunk(chunk);
}

bool VectorStoreUSearch::add_chunks_batch(const std::vector<DocumentChunk>& chunks) {
    return impl_->add_chunks_batch(chunks);
}

std::vector<SearchResult> VectorStoreUSearch::search(const std::vector<float>& query_embedding,
                                                     size_t top_k, float threshold) const noexcept {
    try {
        return impl_->search(query_embedding, top_k, threshold);
    } catch (const std::exception& e) {
        RAC_LOG_ERROR(LOG_TAG, "search() exception: %s", e.what());
        return {};
    } catch (...) {
        RAC_LOG_ERROR(LOG_TAG, "search() unknown exception");
        return {};
    }
}

std::optional<DocumentChunk> VectorStoreUSearch::get_chunk(const std::string& chunk_id) const {
    return impl_->get_chunk(chunk_id);
}

bool VectorStoreUSearch::link_document(const std::string& chunk_id,
                                       const nlohmann::json& metadata) {
    return impl_->link_document(chunk_id, metadata);
}

bool VectorStoreUSearch::remove_chunk(const std::string& chunk_id) {
    return impl_->remove_chunk(chunk_id);
}

void VectorStoreUSearch::clear() {
    impl_->clear();
}

size_t VectorStoreUSearch::size() const {
    return impl_->size();
}

size_t VectorStoreUSearch::memory_usage() const {
    return impl_->memory_usage();
}

nlohmann::json VectorStoreUSearch::get_statistics() const {
    return impl_->get_statistics();
}

std::vector<std::pair<std::string, std::string>> VectorStoreUSearch::all_chunk_texts() const {
    return impl_->all_chunk_texts();
}

}  // namespace runanywhere::rag

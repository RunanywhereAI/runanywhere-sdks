/**
 * @file rag_pipeline_graph.cpp
 * @brief Sequential implementation of the RAG query pipeline.
 */

#include "rag_pipeline_graph.h"

#include "bm25_index.h"
#include "rag_fusion.h"
#include "rag_rerank.h"
#include "vector_store_usearch.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <unordered_map>
#include <utility>

#include "rac/core/rac_logger.h"
#include "rac/features/embeddings/rac_embeddings_service.h"
#include "rac/features/llm/rac_llm_service.h"

#define LOG_TAG "RAG.Graph"
#define LOGI(...) RAC_LOG_INFO(LOG_TAG, __VA_ARGS__)
#define LOGE(...) RAC_LOG_ERROR(LOG_TAG, __VA_ARGS__)

namespace runanywhere::rag {

namespace {

// ---------------------------------------------------------------------------
// Reciprocal Rank Fusion — pulled verbatim from the previous RAGBackend
// implementation so the graph path matches retrieval semantics 1:1.
// ---------------------------------------------------------------------------

// Embed a single query string; returns an empty vector on failure.
std::vector<float> embed_query(rac_handle_t embeddings_handle, const std::string& text) {
    rac_embeddings_options_t options = RAC_EMBEDDINGS_OPTIONS_DEFAULT;
    options.input_type = RAC_EMBEDDINGS_INPUT_TYPE_QUERY;
    rac_embeddings_result_t er = {};
    const rac_result_t st = rac_embeddings_embed(embeddings_handle, text.c_str(), &options, &er);
    std::vector<float> v;
    if (st == RAC_SUCCESS && er.num_embeddings > 0 && er.embeddings) {
        v.assign(er.embeddings[0].data, er.embeddings[0].data + er.embeddings[0].dimension);
    }
    rac_embeddings_result_free(&er);
    return v;
}

bool starts_with(const std::string& value, const std::string& prefix) {
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

// True when any document_id linked to a chunk starts with `prefix`.
bool chunk_matches_scope(const VectorStoreUSearch* vstore, const std::string& id,
                         const std::string& prefix) {
    const auto chunk = vstore->get_chunk(id);
    if (!chunk)
        return false;
    const auto it = chunk->metadata.find("document_id");
    if (it != chunk->metadata.end() && it->is_string() &&
        starts_with(it->get<std::string>(), prefix)) {
        return true;
    }
    const auto ids_it = chunk->metadata.find("document_ids");
    if (ids_it != chunk->metadata.end() && ids_it->is_array()) {
        for (const auto& entry : *ids_it) {
            if (entry.is_string() && starts_with(entry.get<std::string>(), prefix)) {
                return true;
            }
        }
    }
    return false;
}

// When a scoped query matches a chunk via a linked document alias rather than
// its primary document_id, overlay the matching alias metadata onto the
// returned SearchResult so callers see the scoped document's ID and metadata.
void apply_matching_scope_alias(nlohmann::json& metadata, const std::string& prefix) {
    if (!metadata.is_object())
        return;
    const auto primary = metadata.find("document_id");
    if (primary != metadata.end() && primary->is_string() &&
        starts_with(primary->get<std::string>(), prefix)) {
        return;
    }
    const auto aliases = metadata.find("document_aliases");
    if (aliases == metadata.end() || !aliases->is_array())
        return;
    for (const auto& alias : *aliases) {
        if (!alias.is_object())
            continue;
        const auto doc_id = alias.find("document_id");
        if (doc_id != alias.end() && doc_id->is_string() &&
            starts_with(doc_id->get<std::string>(), prefix)) {
            nlohmann::json alias_metadata = alias;
            for (const char* key : {"source_text", "document_ids", "document_aliases"}) {
                auto chunk_field = metadata.find(key);
                if (chunk_field != metadata.end()) {
                    alias_metadata[key] = *chunk_field;
                }
            }
            metadata = std::move(alias_metadata);
            return;
        }
    }
}

// Multi-query expansion: ask the answer LLM to rewrite the query into `count`
// alternative phrasings (port of ToolNeuron RagQueryRewriter). Returns [] on any
// failure so the caller falls back to the single original query.
std::vector<std::string> generate_query_variants(rac_handle_t llm_handle, const std::string& query,
                                                 size_t count) {
    std::vector<std::string> out;
    if (!llm_handle || query.empty() || count == 0)
        return out;

    const std::string prompt =
        "Rewrite the user's search query into " + std::to_string(count) +
        " distinct alternative phrasings that capture the same intent but use different words. "
        "Output exactly " +
        std::to_string(count) +
        " lines, each starting with '- '. No numbering, no commentary.\n\nQuery: " + query +
        "\n\nVariants:\n";

    rac_llm_options_t opts = RAC_LLM_OPTIONS_DEFAULT;
    opts.temperature = 0.0f;
    opts.max_tokens = static_cast<int32_t>(std::min<size_t>(96, count * 24 + 24));
    opts.disable_thinking = RAC_TRUE;
    opts.system_prompt = nullptr;

    rac_llm_result_t r = {};
    if (rac_llm_generate(llm_handle, prompt.c_str(), &opts, &r) != RAC_SUCCESS || !r.text) {
        rac_llm_result_free(&r);
        return out;
    }
    const std::string text(r.text);
    rac_llm_result_free(&r);

    return parse_query_variants(text, query, count);
}

std::string format_prompt(const std::string& query, const std::string& context,
                          const std::string& tmpl) {
    static constexpr const char* kQueryPlaceholder = "{query}";
    static constexpr const char* kContextPlaceholder = "{context}";
    static constexpr size_t kQueryPlaceholderSize = 7;
    static constexpr size_t kContextPlaceholderSize = 9;

    std::string prompt;
    prompt.reserve(tmpl.size() + query.size() + context.size());

    for (size_t pos = 0; pos < tmpl.size();) {
        if (tmpl.compare(pos, kQueryPlaceholderSize, kQueryPlaceholder) == 0) {
            prompt.append(query);
            pos += kQueryPlaceholderSize;
        } else if (tmpl.compare(pos, kContextPlaceholderSize, kContextPlaceholder) == 0) {
            prompt.append(context);
            pos += kContextPlaceholderSize;
        } else {
            prompt.push_back(tmpl[pos]);
            ++pos;
        }
    }

    return prompt;
}

// ---------------------------------------------------------------------------
// Token sink helpers
// ---------------------------------------------------------------------------

struct LLMStreamCtx {
    std::string* accumulated_answer;
    const RAGTokenSink* on_token;
    const std::atomic<bool>* cancel_requested;
    std::atomic<bool>* consumer_stop_requested;
};

rac_bool_t llm_stream_trampoline(const char* token, rac_bool_t is_final,
                                 const char* /*finish_reason*/, int32_t /*tokens_in_delta*/,
                                 void* user_data) {
    auto* ctx = static_cast<LLMStreamCtx*>(user_data);
    if (!ctx)
        return RAC_TRUE;

    // Ignore empty finals / terminal signals — only accumulate non-final tokens.
    if (is_final) {
        return RAC_TRUE;
    }
    if (!token)
        return RAC_TRUE;

    if (ctx->cancel_requested && ctx->cancel_requested->load(std::memory_order_acquire)) {
        return RAC_FALSE;
    }
    if (ctx->consumer_stop_requested &&
        ctx->consumer_stop_requested->load(std::memory_order_acquire)) {
        return RAC_FALSE;
    }

    const std::string s(token);
    ctx->accumulated_answer->append(s);

    if (ctx->on_token && *ctx->on_token) {
        const bool keep_going = (*ctx->on_token)(s);
        if (!keep_going) {
            if (ctx->consumer_stop_requested) {
                ctx->consumer_stop_requested->store(true, std::memory_order_release);
            }
            return RAC_FALSE;
        }
    }
    return RAC_TRUE;
}

}  // namespace

std::string build_context(const std::vector<SearchResult>& results, size_t max_context_tokens) {
    static constexpr size_t kCharsPerToken = 4;
    const size_t max_chars = max_context_tokens * kCharsPerToken;

    std::string context;
    for (size_t i = 0; i < results.size(); ++i) {
        const std::string& chunk_text = results[i].text;
        const size_t separator_len = (i > 0) ? 2 : 0;
        if (context.size() + separator_len + chunk_text.size() > max_chars) {
            LOGI("Context budget reached at chunk %zu/%zu (%zu chars, limit ~%zu)", i,
                 results.size(), context.size(), max_chars);
            break;
        }
        if (i > 0)
            context += "\n\n";
        context += chunk_text;
    }
    return context;
}

// ---------------------------------------------------------------------------
// run_rag_retrieve — embed → retrieve (+ optional multi-query / rerank).
// ---------------------------------------------------------------------------

rac_result_t run_rag_retrieve(const RAGGraphInputs& inputs, RAGGraphResult& out_result) {
    out_result = RAGGraphResult{};

    if (!inputs.embeddings_service || !inputs.vector_store) {
        LOGE("run_rag_retrieve: missing embeddings/vector_store handle");
        return RAC_ERROR_INVALID_STATE;
    }
    if ((inputs.enable_multi_query || inputs.rerank) && !inputs.llm_service) {
        LOGE("run_rag_retrieve: multi-query/rerank require an LLM service");
        return RAC_ERROR_INVALID_STATE;
    }

    const auto cancelled = [&inputs]() {
        return inputs.cancel_requested && inputs.cancel_requested->load(std::memory_order_acquire);
    };
    if (cancelled())
        return RAC_ERROR_CANCELLED;

    const std::string question = inputs.question;
    const rac_handle_t embeddings_handle = inputs.embeddings_service;
    const rac_handle_t llm_handle = inputs.llm_service;
    const VectorStoreUSearch* vstore = inputs.vector_store;
    const BM25Index* bm25 = inputs.bm25_index;
    const size_t embed_dim = inputs.embedding_dimension;
    const size_t top_k = inputs.top_k;
    const float sim_thresh = inputs.similarity_threshold;
    rac_llm_options_t llm_options = inputs.llm_options;
    const std::string sys_prompt = inputs.system_prompt;
    if (!llm_options.system_prompt && !sys_prompt.empty()) {
        llm_options.system_prompt = sys_prompt.c_str();
    }

    // Query set: the original question plus, when enabled, LLM-generated
    // rewrites (multi-query expansion).
    std::vector<std::string> queries;
    queries.push_back(question);
    if (inputs.enable_multi_query) {
        auto variants = generate_query_variants(llm_handle, question, inputs.multi_query_count);
        if (cancelled())
            return RAC_ERROR_CANCELLED;
        LOGI("RAG multi-query: %zu variants", variants.size());
        for (auto& v : variants)
            queries.push_back(std::move(v));
    }

    // Under a scope filter, fetch a wider candidate pool per query so enough
    // survive the document_id-prefix filter to still fill top_k.
    const bool scoped = !inputs.scope_prefix.empty();
    const size_t fetch_k = scoped ? std::min<size_t>(top_k * 8, 200) : top_k;

    std::vector<SearchResult> results;
    try {
        std::vector<std::vector<std::string>> rankings;
        bool embedded_any = false;
        for (size_t qi = 0; qi < queries.size(); ++qi) {
            if (cancelled())
                return RAC_ERROR_CANCELLED;
            const std::string& q = queries[qi];
            const std::vector<float> emb = embed_query(embeddings_handle, q);
            if (cancelled())
                return RAC_ERROR_CANCELLED;
            if (emb.size() != embed_dim) {
                // The original query MUST embed; variants may be skipped.
                if (qi == 0) {
                    LOGE("RAG embed failed/dim mismatch for primary query");
                    out_result.status = RAC_ERROR_PROCESSING_FAILED;
                    return out_result.status;
                }
                continue;
            }
            embedded_any = true;

            auto dense = vstore->search(emb, fetch_k, sim_thresh);
            LOGI("RAG dense: query %zu -> %zu candidates (sim_thresh=%.3f)", qi, dense.size(),
                 sim_thresh);
            std::vector<std::string> dense_ids;
            for (const auto& d : dense) {
                if (!scoped || chunk_matches_scope(vstore, d.id, inputs.scope_prefix))
                    dense_ids.push_back(d.id);
            }
            if (!dense_ids.empty())
                rankings.push_back(std::move(dense_ids));

            if (bm25 && fetch_k > 0) {
                std::vector<std::string> bm_ids;
                const size_t bm25_total = bm25->size();
                size_t bm_fetch_k = fetch_k;
                while (true) {
                    const auto bm = bm25->search(q, bm_fetch_k, inputs.bm25_k1, inputs.bm25_b);
                    bm_ids.clear();
                    for (const auto& [id, score] : bm) {
                        (void)score;
                        if (scoped) {
                            if (!chunk_matches_scope(vstore, id, inputs.scope_prefix))
                                continue;
                        } else if (vstore && !vstore->get_chunk(id)) {
                            continue;
                        }
                        bm_ids.push_back(id);
                        if (bm_ids.size() >= fetch_k)
                            break;
                    }
                    if (bm_ids.size() >= fetch_k || bm.size() < bm_fetch_k ||
                        bm_fetch_k >= bm25_total) {
                        break;
                    }
                    bm_fetch_k =
                        bm_fetch_k <= bm25_total / 2 ? bm_fetch_k * 2 : bm25_total;
                }
                if (!bm_ids.empty())
                    rankings.push_back(std::move(bm_ids));
            }
        }
        (void)embedded_any;

        results = fuse_rankings(rankings, vstore, top_k, inputs.rrf_k);
        if (scoped) {
            for (auto& result : results) {
                apply_matching_scope_alias(result.metadata, inputs.scope_prefix);
            }
        }
        LOGI("RAG retrieve: %zu queries, %zu rankings, %zu fused%s", queries.size(),
             rankings.size(), results.size(), scoped ? " (scoped)" : "");

        if (inputs.rerank) {
            rerank_llm_pointwise(llm_handle, question, llm_options, results);
            if (cancelled())
                return RAC_ERROR_CANCELLED;
        }
    } catch (const std::exception& e) {
        LOGE("RAG retrieve failed: %s", e.what());
        out_result.status = RAC_ERROR_PROCESSING_FAILED;
        return out_result.status;
    }

    out_result.sources = std::move(results);
    return out_result.status;
}

// ---------------------------------------------------------------------------
// run_rag_query — retrieve → assemble → LLM once, then return the result.
// ---------------------------------------------------------------------------

rac_result_t run_rag_query(const RAGGraphInputs& inputs, RAGTokenSink on_token,
                           RAGGraphResult& out_result) {
    if (!inputs.embeddings_service || !inputs.llm_service || !inputs.vector_store) {
        LOGE("run_rag_query: missing embeddings/llm/vector_store handle");
        return RAC_ERROR_INVALID_STATE;
    }

    const auto cancelled = [&inputs]() {
        return inputs.cancel_requested && inputs.cancel_requested->load(std::memory_order_acquire);
    };

    rac_result_t status = run_rag_retrieve(inputs, out_result);
    if (status != RAC_SUCCESS)
        return status;

    const std::string question = inputs.question;
    const rac_handle_t llm_handle = inputs.llm_service;
    const size_t max_ctx_tokens = inputs.max_context_tokens;
    const std::string prompt_tmpl = inputs.prompt_template;
    rac_llm_options_t llm_options = inputs.llm_options;
    const std::string sys_prompt = inputs.system_prompt;
    if (!llm_options.system_prompt && !sys_prompt.empty()) {
        llm_options.system_prompt = sys_prompt.c_str();
    }

    if (out_result.sources.empty()) {
        out_result.answer = "I don't have enough information to answer that question.";
        return RAC_SUCCESS;
    }

    out_result.assembled_context = build_context(out_result.sources, max_ctx_tokens);
    const std::string prompt = format_prompt(question, out_result.assembled_context, prompt_tmpl);

    LOGI("RAG assemble: built prompt, %zu chars context, %zu sources",
         out_result.assembled_context.size(), out_result.sources.size());

    if (!prompt.empty()) {
        if (cancelled())
            return RAC_ERROR_CANCELLED;
        std::atomic<bool> consumer_stop_requested{false};
        LLMStreamCtx ctx{&out_result.answer, &on_token, inputs.cancel_requested,
                         &consumer_stop_requested};
        status = rac_llm_generate_stream(llm_handle, prompt.c_str(), &llm_options,
                                         llm_stream_trampoline, &ctx);
        // Callback-stop semantics differ by provider: one backend may report
        // inference failure while another treats the consumer stop as success.
        // The request-owned latch is the portable source of truth, so normalize
        // a delivered cancellation before interpreting the provider status or
        // exposing a partial answer as successful.
        if (cancelled() || consumer_stop_requested.load(std::memory_order_acquire)) {
            out_result.status = RAC_ERROR_CANCELLED;
            return out_result.status;
        }
        if (status != RAC_SUCCESS) {
            LOGE("RAG LLM generate_stream failed (%d)", status);
            out_result.status = status;
            return out_result.status;
        }
    }

    return out_result.status;
}

}  // namespace runanywhere::rag

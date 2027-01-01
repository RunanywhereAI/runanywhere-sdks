/**
 * @file test_rag_fusion.cpp
 * @brief Deterministic unit tests for RRF fusion + multi-query variant parsing.
 *
 * Verifies the LLM-independent halves of multi-query expansion (Item 6): the
 * N-way Reciprocal Rank Fusion math and the query-rewrite parser, without a
 * live model. The LLM generation itself is exercised for robustness in
 * test_rag_e2e.
 */

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

#include "features/rag/bm25_index.h"
#include "features/rag/rag_fusion.h"
#include "features/rag/vector_store_usearch.h"

#if defined(__SANITIZE_ADDRESS__)
#define RAG_FUSION_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define RAG_FUSION_HAS_ASAN 1
#endif
#endif

#if !defined(RAG_FUSION_HAS_ASAN) && !defined(_WIN32) && !defined(RAC_SHARED_BUILD)
#define RAG_FUSION_TEST_ALLOC_INTERPOSE 1
#endif

#if defined(RAG_FUSION_TEST_ALLOC_INTERPOSE)
namespace {
// Countdown for injected std::bad_alloc failures (-1 = disabled).
int g_fail_alloc_after = -1;
}  // namespace

void* operator new(std::size_t size) {
    if (g_fail_alloc_after >= 0) {
        if (g_fail_alloc_after == 0) {
            g_fail_alloc_after = -1;
            throw std::bad_alloc();
        }
        --g_fail_alloc_after;
    }
    if (size == 0)
        size = 1;
    void* ptr = std::malloc(size);
    if (!ptr)
        throw std::bad_alloc();
    return ptr;
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

void* operator new[](std::size_t size) {
    return ::operator new(size);
}

void operator delete[](void* ptr) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t) noexcept {
    std::free(ptr);
}
#endif

using runanywhere::rag::BM25Index;
using runanywhere::rag::DocumentChunk;
using runanywhere::rag::fuse_rankings;
using runanywhere::rag::parse_query_variants;
using runanywhere::rag::SearchResult;
using runanywhere::rag::VectorStoreConfig;
using runanywhere::rag::VectorStoreUSearch;

namespace {
int g_checks = 0;
int g_failures = 0;

#define CHECK(cond, label)                                                           \
    do {                                                                             \
        ++g_checks;                                                                  \
        if (cond) {                                                                  \
            std::fprintf(stdout, "  ok:   %s\n", label);                             \
        } else {                                                                     \
            ++g_failures;                                                            \
            std::fprintf(stderr, "  FAIL: %s (%s:%d)\n", label, __FILE__, __LINE__); \
        }                                                                           \
    } while (0)

std::vector<std::string> ids_of(const std::vector<SearchResult>& v) {
    std::vector<std::string> out;
    for (const auto& r : v)
        out.push_back(r.id);
    return out;
}
}  // namespace

int main() {
    std::fprintf(stdout, "=== RAG fusion unit test ===\n");

    // --- single ranking: order preserved ---
    {
        auto f = fuse_rankings({{"a", "b", "c"}}, nullptr, 10);
        CHECK(ids_of(f) == std::vector<std::string>({"a", "b", "c"}), "single ranking preserves order");
    }

    // --- two rankings: an id ranked in both outranks singletons ---
    {
        // "b" appears rank-2 in list1 and rank-1 in list2 → highest combined.
        auto f = fuse_rankings({{"a", "b"}, {"b", "c"}}, nullptr, 10);
        CHECK(!f.empty() && f[0].id == "b", "id present in both rankings ranks first");
    }

    // --- top_k truncation ---
    {
        auto f = fuse_rankings({{"a", "b", "c", "d", "e"}}, nullptr, 2);
        CHECK(f.size() == 2, "top_k truncates result set");
    }

    // --- scores normalized into [0,1] ---
    {
        auto f = fuse_rankings({{"a"}, {"a"}}, nullptr, 10);
        CHECK(f.size() == 1 && f[0].score > 0.0f && f[0].score <= 1.0f,
              "fused score normalized to (0,1]");
    }

    // --- bm25_k1 / bm25_b measurably change BM25 scores ---
    {
        BM25Index index;
        index.add_chunk("short", "apple apple apple");
        index.add_chunk("long", "apple banana cherry date elder fig grape honey iris jade kiwi lime");
        const auto base = index.search("apple", 2, 1.2f, 0.75f);
        const auto high_k1 = index.search("apple", 2, 3.0f, 0.75f);
        const auto no_len_norm = index.search("apple", 2, 1.2f, 0.0f);
        const bool sized = base.size() == 2 && high_k1.size() == 2 && no_len_norm.size() == 2;
        CHECK(sized, "BM25 returns both matching chunks");
        // Index only after the size check so a short result is a failure, not UB.
        CHECK(sized && base[0].first == "short" && base[0].second != high_k1[0].second,
              "bm25_k1 changes the term-frequency saturation score");
        CHECK(sized && base[1].second != no_len_norm[1].second,
              "bm25_b changes the document-length normalization score");
    }

    // --- equal BM25 scores break ties on chunk id before the top_k cut ---
    {
        BM25Index index;
        index.add_chunk("chunk-c", "apple");
        index.add_chunk("chunk-a", "apple");
        index.add_chunk("chunk-d", "apple");
        index.add_chunk("chunk-b", "apple");
        const auto top = index.search("apple", 2);
        CHECK(top.size() == 2, "tied BM25 scores return top_k chunks");
        if (top.size() == 2) {
            CHECK(top[0].first == "chunk-a" && top[1].first == "chunk-b",
                  "tied BM25 scores keep the lowest chunk ids before top_k");
        }
    }

    // --- custom rrf_k alters score decay and ranking weights ---
    {
        // Compare ranking score ratio between rank 1 and rank 2 under default rrf_k (60) vs small rrf_k (1).
        // For rrf_k=60: rank1 = 1/61, rank2 = 1/62. Ratio = 62/61 ~= 1.016
        // For rrf_k=1:  rank1 = 1/2,  rank2 = 1/3.  Ratio = 3/2  = 1.5
        auto f_def = fuse_rankings({{"first", "second"}}, nullptr, 10, 60);
        auto f_low = fuse_rankings({{"first", "second"}}, nullptr, 10, 1);
        CHECK(f_def.size() == 2 && f_low.size() == 2, "rrf_k returns both items");
        float ratio_def = f_def[0].score / f_def[1].score;
        float ratio_low = f_low[0].score / f_low[1].score;
        CHECK(ratio_low > ratio_def + 0.3f, "lower rrf_k gives steeper rank decay");
    }

    // --- empty input ---
    {
        auto f = fuse_rankings({}, nullptr, 10);
        CHECK(f.empty(), "empty rankings -> empty result");
    }

    // --- missing chunk in vector store is skipped before cutting to top_k ---
    {
        VectorStoreConfig vs_config;
        vs_config.dimension = 4;
        vs_config.max_elements = 8;
        VectorStoreUSearch store(vs_config);

        DocumentChunk doc1;
        doc1.id = "doc-1";
        doc1.text = "alpha passage";
        doc1.embedding = {1.0f, 0.0f, 0.0f, 0.0f};
        DocumentChunk doc2;
        doc2.id = "doc-2";
        doc2.text = "beta passage";
        doc2.embedding = {0.0f, 1.0f, 0.0f, 0.0f};
        CHECK(store.add_chunks_batch({doc1, doc2}), "vector store seeded with committed chunks");

        BM25Index bm25;
        bm25.add_chunks_batch({
            {"ghost", "alpha beta"},
            {"doc-1", "alpha"},
            {"doc-2", "beta"},
        });
        const auto kw_hits = bm25.search("alpha beta", 3);
        std::vector<std::string> kw_ids;
        for (const auto& [id, _] : kw_hits) {
            kw_ids.push_back(id);
        }
        CHECK(!kw_ids.empty() && kw_ids[0] == "ghost",
              "keyword search ranks missing-from-vector-store chunk first");

        const auto f = fuse_rankings({kw_ids}, &store, 2);
        CHECK(ids_of(f) == std::vector<std::string>({"doc-1", "doc-2"}),
              "fuse_rankings skips keyword hit missing from vector store before top_k cut");
        CHECK(f.size() == 2 && f[0].text == "alpha passage" && f[1].text == "beta passage",
              "fuse_rankings returns committed chunk text for remaining top_k hits");

        // Pool saturated with top_k uncommitted ids followed by committed matches.
        BM25Index saturated;
        saturated.add_chunks_batch({
            {"ghost-1", "alpha beta gamma"},
            {"ghost-2", "alpha beta gamma"},
            {"doc-1", "alpha"},
            {"doc-2", "beta"},
        });
        const auto all_hits = saturated.search("alpha beta gamma", 4);
        std::vector<std::string> all_ids;
        for (const auto& [id, _] : all_hits) {
            all_ids.push_back(id);
        }
        CHECK(all_ids.size() == 4 && all_ids[0] == "ghost-1" && all_ids[1] == "ghost-2",
              "saturated BM25 pool places top_k uncommitted hits ahead of committed matches");
        const auto refilled = fuse_rankings({all_ids}, &store, 2);
        CHECK(ids_of(refilled) == std::vector<std::string>({"doc-1", "doc-2"}),
              "fuse_rankings returns committed hits past top_k uncommitted hits");
    }

    // --- variant parsing: dash list ---
    {
        auto v = parse_query_variants("- how does zephyr dedupe\n- zephyr duplicate avoidance",
                                      "orig", 3);
        CHECK(v.size() == 2, "dash-list variants parsed");
    }

    // --- variant parsing: numbered list + original dropped + count cap ---
    {
        auto v = parse_query_variants("1. first variant here\n2. orig\n3. second variant here\n"
                                      "4. third variant here",
                                      "orig", 2);
        CHECK(v.size() == 2, "count cap honored");
        CHECK(std::find(v.begin(), v.end(), std::string("orig")) == v.end(),
              "original query not echoed as a variant");
    }

    // --- variant parsing: too-short lines dropped ---
    {
        auto v = parse_query_variants("- ok\n- a valid longer variant", "orig", 5);
        CHECK(v.size() == 1, "too-short variant dropped");
    }

    // --- BM25 batch add + remove restores size and exact scores ---
    {
        BM25Index index;
        index.add_chunk("base", "alpha beta gamma");
        const size_t base_size = index.size();
        const auto base_scores = index.search("alpha", 10);
        CHECK(base_size == 1 && base_scores.size() == 1 && base_scores[0].first == "base",
              "BM25 baseline chunk indexed");

        index.add_chunks_batch({{"temp-1", "alpha delta epsilon"}, {"temp-2", "alpha zeta eta"}});
        index.remove_chunk("temp-1");
        index.remove_chunk("temp-2");
        CHECK(index.size() == base_size && index.search("alpha", 10) == base_scores,
              "BM25 batch rollback restores size and scores of earlier chunks");
    }

#if defined(RAG_FUSION_TEST_ALLOC_INTERPOSE)
    // --- BM25 partial-chunk allocation failure leaves no dangling inverted_index_ ids ---
    {
        const std::vector<std::string> batch_terms = {
            "alpha", "delta", "epsilon", "zeta", "eta", "theta", "iota", "kappa", "lambda", "mu",
        };
        BM25Index index;
        index.add_chunk("base",
                        "alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu");
        const size_t base_size = index.size();
        std::vector<std::vector<std::pair<std::string, float>>> base_scores;
        base_scores.reserve(batch_terms.size());
        for (const auto& term : batch_terms) {
            base_scores.push_back(index.search(term, 10));
        }

        const std::vector<std::pair<std::string, std::string>> batch = {
            {"bad-1", "alpha delta epsilon zeta eta theta"},
            {"bad-2", "alpha iota kappa lambda mu"},
        };

        bool saw_throw = false;
        bool clean_after_every_failure = true;
        bool completed = false;
        for (int fail_after = 0; fail_after < 64; ++fail_after) {
            bool threw = false;
            g_fail_alloc_after = fail_after;
            try {
                index.add_chunks_batch(batch);
            } catch (const std::bad_alloc&) {
                threw = true;
                saw_throw = true;
            }
            g_fail_alloc_after = -1;

            for (const auto& [id, _] : batch) {
                index.remove_chunk(id);
            }

            if (index.size() != base_size) {
                clean_after_every_failure = false;
            }
            for (size_t i = 0; i < batch_terms.size(); ++i) {
                if (index.search(batch_terms[i], 10) != base_scores[i]) {
                    clean_after_every_failure = false;
                }
            }

            if (!threw) {
                completed = true;
                break;
            }
        }
        CHECK(saw_throw, "BM25 allocation injection throws during batch insert");
        CHECK(completed, "BM25 batch insert eventually succeeds past all allocation points");
        CHECK(clean_after_every_failure,
              "BM25 remove_chunk restores size and exact scores across all terms after every partial failure");
    }
#endif

    std::fprintf(stdout, "=== %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

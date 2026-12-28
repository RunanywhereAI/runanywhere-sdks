/**
 * @file test_rag_vector_store.cpp
 * @brief Unit tests for the USearch-backed RAG vector store.
 */

#include <cstdio>
#include <string>
#include <vector>

#include "features/rag/vector_store_usearch.h"

using runanywhere::rag::DocumentChunk;
using runanywhere::rag::VectorStoreConfig;
using runanywhere::rag::VectorStoreUSearch;

namespace {
constexpr size_t kDimension = 32;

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
        }                                                                            \
    } while (0)

// One-hot vectors, so each chunk is its own nearest neighbour.
std::vector<float> one_hot(size_t index) {
    std::vector<float> v(kDimension, 0.0f);
    v[index] = 1.0f;
    return v;
}

DocumentChunk chunk(size_t index) {
    DocumentChunk c;
    c.id = "chunk_" + std::to_string(index);
    c.text = "text " + std::to_string(index);
    c.embedding = one_hot(index);
    return c;
}

std::vector<DocumentChunk> chunks(size_t first, size_t count) {
    std::vector<DocumentChunk> out;
    for (size_t i = first; i < first + count; ++i)
        out.push_back(chunk(i));
    return out;
}

VectorStoreConfig config(size_t max_elements) {
    VectorStoreConfig c;
    c.dimension = kDimension;
    c.max_elements = max_elements;
    return c;
}

bool finds_all(const VectorStoreUSearch& store, size_t first, size_t count) {
    for (size_t i = first; i < first + count; ++i) {
        const auto hits = store.search(one_hot(i), 1, 0.0f);
        if (hits.size() != 1 || hits[0].id != "chunk_" + std::to_string(i))
            return false;
    }
    return true;
}
}  // namespace

int main() {
    std::fprintf(stdout, "=== RAG vector store unit test ===\n");

    {
        VectorStoreUSearch store(config(4));
        CHECK(store.add_chunks_batch(chunks(0, 3)), "batch within the reserved capacity is added");
        CHECK(store.add_chunks_batch(chunks(3, 17)), "batch crossing the capacity is added");
        CHECK(store.size() == 20, "no chunk is lost when the index grows");
        CHECK(finds_all(store, 0, 20), "every chunk is found after growing");
    }

    {
        VectorStoreUSearch store(config(1));
        CHECK(store.add_chunk(chunk(0)) && store.add_chunk(chunk(1)), "single adds grow the index");
        CHECK(!store.add_chunk(chunk(1)), "duplicate id is rejected");
        CHECK(store.size() == 2, "a rejected chunk is not stored");
    }

    {
        VectorStoreUSearch store(config(4));
        store.add_chunks_batch(chunks(0, 4));
        CHECK(store.remove_chunk("chunk_2") && store.size() == 3, "chunk is removed");
        CHECK(store.add_chunk(chunk(10)) && store.add_chunk(chunk(11)), "adds work after a removal");
        CHECK(finds_all(store, 10, 2) && finds_all(store, 0, 2), "search works after a removal");
    }

    {
        VectorStoreUSearch store(config(4));
        store.add_chunks_batch(chunks(0, 6));
        store.clear();
        CHECK(store.size() == 0, "clear empties the store");
        CHECK(store.add_chunks_batch(chunks(0, 3)) && finds_all(store, 0, 3),
              "a small batch works after clear");
        CHECK(store.add_chunks_batch(chunks(3, 12)) && finds_all(store, 0, 15),
              "the store grows after clear");
    }

    std::fprintf(stdout, "=== %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

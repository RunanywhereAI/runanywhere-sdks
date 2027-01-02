/**
 * @file rag_fusion.cpp
 * @brief RRF fusion + multi-query variant parsing.
 */

#include "rag_fusion.h"

#include <algorithm>
#include <cctype>
#include <unordered_map>

namespace runanywhere {
namespace rag {

std::vector<SearchResult> fuse_rankings(const std::vector<std::vector<std::string>>& rankings,
                                        const VectorStoreUSearch* vector_store, size_t top_k,
                                        int32_t rrf_k) {
    // Accumulate in double: with a large rrf_k (up to INT32_MAX) adjacent float
    // denominators round to the same value and would tie unrelated candidates.
    const double kRRFConstant = rrf_k > 0 ? static_cast<double>(rrf_k) : 60.0;

    std::unordered_map<std::string, double> rrf_scores;
    for (const auto& ranking : rankings) {
        for (size_t i = 0; i < ranking.size(); ++i) {
            rrf_scores[ranking[i]] += 1.0 / (kRRFConstant + static_cast<double>(i + 1));
        }
    }

    std::vector<std::pair<std::string, double>> sorted_ids(rrf_scores.begin(), rrf_scores.end());
    // Ties break on id so the order never depends on unordered_map iteration.
    std::sort(sorted_ids.begin(), sorted_ids.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    if (sorted_ids.size() > top_k)
        sorted_ids.resize(top_k);

    // Best achievable score: rank-1 in every ranking. Normalizes into [0,1] so
    // the reported similarity is comparable regardless of fan-out.
    const double max_possible =
        rankings.empty() ? 1.0 : static_cast<double>(rankings.size()) / (kRRFConstant + 1.0);

    std::vector<SearchResult> fused;
    fused.reserve(sorted_ids.size());
    for (const auto& [id, rrf_score] : sorted_ids) {
        double normalized = max_possible > 0.0 ? rrf_score / max_possible : rrf_score;
        normalized = std::min(1.0, std::max(0.0, normalized));
        SearchResult result;
        result.id = id;
        result.score = static_cast<float>(normalized);
        if (vector_store) {
            auto chunk = vector_store->get_chunk(id);
            if (chunk) {
                result.text = chunk->text;
                result.metadata = chunk->metadata;
            }
        }
        fused.push_back(std::move(result));
    }
    return fused;
}

std::vector<std::string> parse_query_variants(const std::string& llm_text,
                                              const std::string& original, size_t count) {
    std::vector<std::string> out;
    if (count == 0)
        return out;

    size_t pos = 0;
    while (pos < llm_text.size() && out.size() < count) {
        size_t eol = llm_text.find('\n', pos);
        if (eol == std::string::npos)
            eol = llm_text.size();
        std::string line = llm_text.substr(pos, eol - pos);
        pos = eol + 1;

        // A dash or period before a digit can be a sign or decimal point.
        // Keep compact list markers such as "-query" and "1)query" working.
        const auto digit_at = [&](size_t i) {
            return i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]));
        };
        size_t s = 0;
        while (s < line.size() && std::isspace(static_cast<unsigned char>(line[s])))
            ++s;
        const bool negative_number = s < line.size() && line[s] == '-' &&
                                     (digit_at(s + 1) || (line[s + 1] == '.' && digit_at(s + 2)));
        if (s < line.size() && (line[s] == '*' || (line[s] == '-' && !negative_number))) {
            ++s;
        } else {
            size_t d = s;
            while (digit_at(d))
                ++d;
            if (d > s && d < line.size() &&
                (line[d] == ')' || (line[d] == '.' && !digit_at(d + 1))))
                s = d + 1;
        }
        while (s < line.size() && std::isspace(static_cast<unsigned char>(line[s])))
            ++s;
        size_t e = line.size();
        while (e > s && std::isspace(static_cast<unsigned char>(line[e - 1])))
            --e;
        const std::string v = line.substr(s, e - s);
        if (v.size() >= 4 && v.size() <= 256 && v != original)
            out.push_back(v);
    }
    return out;
}

}  // namespace rag
}  // namespace runanywhere

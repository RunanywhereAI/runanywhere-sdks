/**
 * @file test_llamacpp_sampling_options.cpp
 * @brief How the llama.cpp engine maps rac_llm_options_t onto its request.
 *
 * Needs no weights: it checks the TextGenerationRequest that
 * apply_extended_sampling_options builds, which is what build_sampler_chain reads.
 */

#include "llamacpp_sampling_options.h"

#include <cstdint>
#include <cstdio>

namespace {

using runanywhere::TextGenerationRequest;
using runanywhere::llamacpp_internal::apply_extended_sampling_options;

int failures = 0;

void expect_top_k(const char* what, int actual, int expected) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL %s\n  expected top_k: %d\n  actual top_k:   %d\n", what,
                     expected, actual);
        ++failures;
    }
}

int top_k_for(int32_t requested) {
    rac_llm_options_t options = RAC_LLM_OPTIONS_DEFAULT;
    options.top_k = requested;
    TextGenerationRequest request;
    apply_extended_sampling_options(&options, &request);
    return request.top_k;
}

void test_top_k() {
    const int engine_default = TextGenerationRequest{}.top_k;

    rac_llm_options_t defaults = RAC_LLM_OPTIONS_DEFAULT;
    TextGenerationRequest from_defaults;
    apply_extended_sampling_options(&defaults, &from_defaults);
    expect_top_k("default options keep the IDL default", from_defaults.top_k,
                 RAC_DEFAULT_LLM_GENERATION_OPTIONS_TOP_K);

    // rac_llm_types.h: "0 = disabled". build_sampler_chain only adds the top-k
    // sampler for top_k > 0, so the 0 has to reach the request.
    expect_top_k("explicit 0 turns top-k off", top_k_for(0), 0);
    expect_top_k("explicit value is kept", top_k_for(7), 7);
    expect_top_k("negative keeps the engine default", top_k_for(-1), engine_default);

    TextGenerationRequest untouched;
    apply_extended_sampling_options(nullptr, &untouched);
    expect_top_k("null options leave the request alone", untouched.top_k, engine_default);
}

}  // namespace

int main() {
    test_top_k();

    if (failures > 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("all sampling options tests passed\n");
    return 0;
}

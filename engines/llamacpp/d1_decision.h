#ifndef RAC_ENGINE_LLAMACPP_D1_DECISION_H
#define RAC_ENGINE_LLAMACPP_D1_DECISION_H

#include "llama.h"

#include "rac/features/decision/rac_decision_types.h"

// lfm2-d1 and lfm3-d1 read vocab logits. lfm2-d1-omni reads an embedding column
// at a mask token. GLiNER reads one score at each [L] marker. d3 reads the logit
// of one label code per option. Kev compares the hidden state of the question
// with the one at the end of each option. None of them use Clef spans.
enum class rac_llamacpp_d1_kind { none, lfm2, omni, gliner, d3, kev };

rac_llamacpp_d1_kind rac_llamacpp_d1_kind_of(const llama_model* model);

// True when the scores are read from logits rather than from embeddings.
bool rac_llamacpp_d1_reads_logits(rac_llamacpp_d1_kind kind);

rac_result_t rac_llamacpp_d1_decide(llama_model* model, llama_context* ctx,
                                    rac_llamacpp_d1_kind kind, const char* state,
                                    const rac_decision_question_t* questions, size_t question_count,
                                    const rac_decision_options_t* options,
                                    rac_decision_result_t* output, const char* model_id);

#endif

#ifndef RAC_ENGINE_LLAMACPP_D1_DECISION_H
#define RAC_ENGINE_LLAMACPP_D1_DECISION_H

#include "llama.h"

#include <string>
#include <vector>

#include "rac/features/decision/rac_decision_types.h"

// lfm2-d1 and lfm3-d1 read vocab logits. lfm2-d1-omni reads an embedding column
// at a mask token. GLiNER reads one score at each [L] marker. d3 reads the
// logit of one label code per option. Kev compares the hidden state of the
// question with the one at the end of each option. pplx-decider-joint reads the
// answer-code logits at a marker after each question, one question per sequence
// unless joint grouping is asked for. None of them use Clef spans.
enum class rac_llamacpp_d1_kind { none, lfm2, lfm3, omni, gliner, d3, kev, pplx_joint };

// pplx-decider-joint reads one row of logits per question marker. The context
// reserves full-vocab logits for this many outputs, not for every token.
constexpr uint32_t kRacLlamacppPplxMaxMarkers = 256;

rac_llamacpp_d1_kind rac_llamacpp_d1_kind_of(const llama_model* model);

// True when the scores are read from logits rather than from embeddings.
bool rac_llamacpp_d1_reads_logits(rac_llamacpp_d1_kind kind);

// lfm3-d1: breaks control-token spellings in request text with a zero-width
// space after the first character, so the tokenizer cannot parse user text as
// a control token. Mirrors llama.cpp's d1_break.
std::string rac_llamacpp_d1_break(const std::string& text,
                                  const std::vector<std::string>& spellings);

// Score questions use the option's position as both the prompt key and the
// label, so caller keys such as "very_low" never have to be one token.
std::string rac_llamacpp_d1_option_key(rac_decision_question_type_t type,
                                       const std::string& key, size_t index);

// pplx-decider-joint: rewrites each escape token in user text with fullwidth
// angle brackets, longest first as listed, so it cannot forge a marker or a
// chat-template boundary.
std::string rac_llamacpp_pplx_escape(const std::string& text,
                                     const std::vector<std::string>& escapes);

// Parses a JSON list of strings; empty when it is not one.
std::vector<std::string> rac_llamacpp_pplx_parse_string_list(const std::string& json);

// Option texts in prompt order, and the request option index of each, as the
// reference lists them: choices in request order as "key: description", score
// levels in order (the key when a level has no description), and yes/no as
// false then true.
void rac_llamacpp_pplx_option_rows(const rac_decision_question_t& question,
                                   std::vector<std::string>* texts, std::vector<size_t>* order);

rac_result_t rac_llamacpp_d1_decide(llama_model* model, llama_context* ctx,
                                    rac_llamacpp_d1_kind kind, const char* state,
                                    const rac_decision_question_t* questions, size_t question_count,
                                    const rac_decision_options_t* options,
                                    rac_decision_result_t* output, const char* model_id);

#endif

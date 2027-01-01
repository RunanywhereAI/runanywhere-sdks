#include "d1_decision.h"

#include "chat.h"
#include "common.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <new>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/features/decision/rac_decision_service.h"

namespace {

constexpr const char* kLogCategory = "Decision.LlamaCpp";

// A rendered prompt the context cannot take in one decode. Kept apart from
// other scoring failures so the caller gets RAC_ERROR_TEXT_TOO_LONG.
class prompt_too_long : public std::runtime_error {
   public:
    using std::runtime_error::runtime_error;
};

std::string meta_str(const llama_model* model, const std::string& key) {
    char buf[256];
    const int32_t n = llama_model_meta_val_str(model, key.c_str(), buf, sizeof(buf));
    return n < 0 ? std::string() : std::string(buf);
}

const char* type_name(rac_decision_question_type_t type) {
    switch (type) {
        case RAC_DECISION_QUESTION_CHOICE:
            return "choice";
        case RAC_DECISION_QUESTION_NOUL:
            return "noul";
        case RAC_DECISION_QUESTION_SCORE:
            return "score";
        default:
            return "";
    }
}

float temperature_for(const llama_model* model, rac_decision_question_type_t type, size_t option_count,
                      const rac_decision_options_t* options) {
    if (options != nullptr && options->temperature > 0.0f) {
        return options->temperature;
    }
    const char* bucket = option_count <= 2 ? "2" : option_count <= 5 ? "3_5" : option_count <= 10 ? "6_10" : "11";
    const std::string prefix = meta_str(model, "general.architecture") + ".decision.temperature.";
    const std::string names[] = {std::string(type_name(type)) + "." + bucket, type_name(type)};
    for (const std::string& name : names) {
        const std::string value = meta_str(model, prefix + name);
        if (!value.empty()) {
            return std::strtof(value.c_str(), nullptr);
        }
    }
    return 1.0f;
}

std::vector<float> softmax(const std::vector<float>& scores, float temperature) {
    const float temp = temperature > 0.0f ? temperature : 1.0f;
    const float max_score = *std::max_element(scores.begin(), scores.end());
    std::vector<float> probs(scores.size());
    double sum = 0.0;
    for (size_t i = 0; i < scores.size(); ++i) {
        probs[i] = std::exp((scores[i] - max_score) / temp);
        sum += probs[i];
    }
    for (float& p : probs) {
        p = static_cast<float>(p / sum);
    }
    return probs;
}

float choice_confidence(const std::vector<float>& probs) {
    if (probs.size() < 2) {
        return 1.0f;
    }
    const float uniform = 1.0f / static_cast<float>(probs.size());
    const float p_max = *std::max_element(probs.begin(), probs.end());
    return std::max(0.0f, (p_max - uniform) / (1.0f - uniform));
}

float score_confidence(const std::vector<float>& probs) {
    if (probs.size() < 2) {
        return 1.0f;
    }
    const size_t n = probs.size();
    const size_t mode =
        static_cast<size_t>(std::max_element(probs.begin(), probs.end()) - probs.begin());
    double dist = 0.0;
    double dist_uniform = 0.0;
    for (size_t i = 0; i < n; ++i) {
        dist += probs[i] * std::fabs(static_cast<double>(i) - static_cast<double>(mode));
        dist_uniform += std::fabs(static_cast<double>(i) - (n - 1) / 2.0) / n;
    }
    if (dist_uniform <= 0.0) {
        return 1.0f;
    }
    return std::max(0.0f, static_cast<float>(1.0 - dist / dist_uniform));
}

// Normalized entropy: the confidence the d3 reference reports.
float entropy_confidence(const std::vector<float>& probs) {
    if (probs.size() < 2) {
        return 1.0f;
    }
    double entropy = 0.0;
    for (const float p : probs) {
        if (p > 0.0f) {
            entropy -= p * std::log(static_cast<double>(p));
        }
    }
    const double confidence = 1.0 - entropy / std::log(static_cast<double>(probs.size()));
    return static_cast<float>(std::clamp(confidence, 0.0, 1.0));
}

float confidence_of(rac_llamacpp_d1_kind kind, rac_decision_question_type_t type,
                    const std::vector<float>& probs) {
    if (kind == rac_llamacpp_d1_kind::lfm3) {
        return probs.empty() ? 1.0f : *std::max_element(probs.begin(), probs.end());
    }
    const bool is_d3 = kind == rac_llamacpp_d1_kind::d3;
    if (type == RAC_DECISION_QUESTION_NOUL && (is_d3 || kind == rac_llamacpp_d1_kind::kev)) {
        return 1.0f;  // their references give no confidence for a yes/no question
    }
    if (is_d3) {
        return entropy_confidence(probs);
    }
    return type == RAC_DECISION_QUESTION_SCORE ? score_confidence(probs) : choice_confidence(probs);
}

std::vector<llama_token> one_token_forms(const llama_vocab* vocab, const std::vector<std::string>& forms) {
    std::vector<llama_token> out;
    for (const std::string& form : forms) {
        const std::vector<llama_token> toks = common_tokenize(vocab, form, false, false);
        if (toks.size() == 1 && std::find(out.begin(), out.end(), toks[0]) == out.end()) {
            out.push_back(toks[0]);
        }
    }
    return out;
}

std::string ascii_lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// 1 is the yes side, 0 the no side, -1 is not a yes/no key.
int noul_polarity(const char* key) {
    if (key == nullptr) {
        return -1;
    }
    const std::string lower = ascii_lower(key);
    if (lower == "true" || lower == "yes") {
        return 1;
    }
    if (lower == "false" || lower == "no") {
        return 0;
    }
    return -1;
}

std::string choice_label(const std::string& key, size_t index, size_t count) {
    if (key.size() == 1 && std::isalpha(static_cast<unsigned char>(key[0]))) {
        return key;
    }
    if (count <= 26) {
        return std::string(1, static_cast<char>('A' + index));
    }
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02zu", index);
    return buf;
}

std::vector<llama_token> label_group(const llama_vocab* vocab, rac_decision_question_type_t type,
                                     const std::string& key, const std::string& code) {
    if (type == RAC_DECISION_QUESTION_CHOICE || type == RAC_DECISION_QUESTION_SCORE) {
        const std::string text = type == RAC_DECISION_QUESTION_CHOICE ? code : key;
        const std::vector<llama_token> toks = common_tokenize(vocab, text, false, false);
        if (toks.size() != 1) {
            throw std::runtime_error("decision label is not one token: " + text);
        }
        std::vector<llama_token> group = {toks[0]};
        for (const llama_token extra : one_token_forms(vocab, {" " + text})) {
            if (extra != toks[0]) {
                group.push_back(extra);
            }
        }
        return group;
    }
    const int polarity = noul_polarity(key.c_str());
    if (polarity == 1) {
        return one_token_forms(vocab, {"yes", "Yes", "YES"});
    }
    if (polarity == 0) {
        return one_token_forms(vocab, {"no", "No", "NO"});
    }
    throw std::runtime_error("yes/no options must be true/false or yes/no");
}

std::string render_template(const llama_model* model, const common_json& input) {
    const char* src = llama_model_chat_template(model, "systemone");
    if (src == nullptr) {
        throw std::runtime_error("model has no systemone template");
    }
    const common_chat_template tmpl(src, "", "");
    jinja::context ctx(tmpl.source());
    jinja::global_from_json(ctx, input, false);
    jinja::runtime runtime(ctx);
    return jinja::runtime::gather_string_parts(runtime.execute(tmpl.prog))->as_string().str();
}

// Each scorer decodes the whole prompt in one llama_decode call, so the prompt
// must fit n_batch. Omni and GLiNER are non-causal and read every position in
// one pass, so it must also fit n_ubatch (512 for those models, below n_ctx).
// llama.cpp aborts the process on either overflow instead of returning an
// error, so the length is checked before decoding.
size_t decode_limit(const llama_context* ctx) {
    return std::min({llama_n_ctx(ctx), llama_n_batch(ctx), llama_n_ubatch(ctx)});
}

void decode_all(llama_context* ctx, const std::vector<llama_token>& tokens) {
    const size_t limit = decode_limit(ctx);
    if (tokens.size() > limit) {
        throw prompt_too_long("decision prompt (" + std::to_string(tokens.size()) +
                              " tokens) exceeds the decode limit (" + std::to_string(limit) +
                              " tokens)");
    }
    llama_batch batch =
        llama_batch_get_one(const_cast<llama_token*>(tokens.data()), static_cast<int32_t>(tokens.size()));
    if (llama_decode(ctx, batch) != 0) {
        throw std::runtime_error("llama_decode failed");
    }
}

std::vector<std::string> control_token_spellings(const llama_vocab* vocab) {
    std::vector<std::string> spellings;
    const llama_token count = llama_vocab_n_tokens(vocab);
    for (llama_token id = 0; id < count; ++id) {
        if ((llama_vocab_get_attr(vocab, id) & LLAMA_TOKEN_ATTR_CONTROL) == 0) {
            continue;
        }
        const char* text = llama_vocab_get_text(vocab, id);
        if (text == nullptr) {
            continue;
        }
        std::string spelling(text);
        if (spelling.size() >= 2) {
            spellings.push_back(std::move(spelling));
        }
    }
    std::stable_sort(spellings.begin(), spellings.end(),
                     [](const std::string& a, const std::string& b) {
                         return a.size() > b.size();
                     });
    return spellings;
}

std::vector<float> score_lfm2(llama_model* model, llama_context* ctx, const llama_vocab* vocab,
                              const char* state, const rac_decision_question_t& question,
                              float temperature, bool break_control_tokens,
                              int32_t* token_count) {
    const std::vector<std::string> control_spellings =
        break_control_tokens ? control_token_spellings(vocab) : std::vector<std::string>{};
    const auto escape_text = [&](const std::string& text) {
        return break_control_tokens ? rac_llamacpp_d1_break(text, control_spellings) : text;
    };

    const bool true_first = question.type == RAC_DECISION_QUESTION_NOUL;
    std::vector<size_t> order(question.option_count);
    for (size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    if (true_first) {
        std::stable_partition(order.begin(), order.end(), [&](size_t index) {
            const char* key = question.options[index].key;
            return noul_polarity(key) == 1;
        });
    }

    common_json options = common_json::array();
    std::vector<std::vector<llama_token>> groups;
    for (size_t slot = 0; slot < order.size(); ++slot) {
        const rac_decision_option_t& option = question.options[order[slot]];
        const std::string key = option.key != nullptr ? option.key : "";
        const std::string label_key =
            rac_llamacpp_d1_option_key(question.type, key, order[slot]);
        const std::string code = choice_label(key, slot, question.option_count);
        common_json row = common_json::object();
        row["key"] = escape_text(label_key);
        row["description"] = option.description != nullptr
                                 ? common_json(escape_text(option.description))
                                 : common_json(nullptr);
        if (question.type == RAC_DECISION_QUESTION_CHOICE) {
            row["label"] = code;
        }
        options.push_back(row);
        groups.push_back(label_group(vocab, question.type, label_key, code));
    }

    common_json input = common_json::object();
    input["id"] = escape_text(question.id != nullptr ? question.id : "");
    input["type"] = type_name(question.type);
    input["instructions"] =
        escape_text(question.instructions != nullptr ? question.instructions : "");
    input["state"] = escape_text(state != nullptr ? state : "");
    input["options"] = std::move(options);

    const std::vector<llama_token> tokens =
        common_tokenize(vocab, render_template(model, input), false, true);
    *token_count += static_cast<int32_t>(tokens.size());
    llama_memory_clear(llama_get_memory(ctx), true);
    decode_all(ctx, tokens);
    const float* logits = llama_get_logits_ith(ctx, -1);
    if (logits == nullptr) {
        throw std::runtime_error("no logits");
    }
    const int32_t n_vocab = llama_vocab_n_tokens(vocab);
    std::vector<float> prompt_scores;
    for (const auto& group : groups) {
        if (group.empty()) {
            throw std::runtime_error("empty label group");
        }
        float best = -1e30f;
        for (const llama_token id : group) {
            if (id < 0 || id >= n_vocab) {
                throw std::runtime_error("label token out of range");
            }
            best = std::max(best, logits[id]);
        }
        prompt_scores.push_back(best);
    }
    const std::vector<float> prompt_probs = softmax(prompt_scores, temperature);
    std::vector<float> probs(question.option_count);
    for (size_t slot = 0; slot < order.size(); ++slot) {
        probs[order[slot]] = prompt_probs[slot];
    }
    return probs;
}

std::vector<float> score_omni(llama_model* model, llama_context* ctx, const llama_vocab* vocab,
                              const char* state, const rac_decision_question_t& question, float temperature,
                              int32_t* token_count) {
    const llama_token mask = llama_vocab_mask(vocab);
    if (mask == LLAMA_TOKEN_NULL) {
        throw std::runtime_error("model has no mask token");
    }
    common_json options = common_json::array();
    for (size_t i = 0; i < question.option_count; ++i) {
        const rac_decision_option_t& option = question.options[i];
        common_json row = common_json::object();
        row["key"] = option.key != nullptr ? option.key : "";
        row["description"] = option.description != nullptr ? option.description : nullptr;
        options.push_back(row);
    }
    common_json input = common_json::object();
    input["id"] = question.id != nullptr ? question.id : "";
    input["type"] = type_name(question.type);
    input["instructions"] = question.instructions != nullptr ? question.instructions : "";
    input["state"] = state != nullptr ? state : "";
    input["options"] = std::move(options);
    input["audio"] = false;
    input["sep"] = "<<d1omni:sep>>";
    input["mark_state"] = "<<d1omni:state>>";
    input["mark_question"] = "<<d1omni:question>>";
    input["mark_option"] = "<<d1omni:option>>";

    const std::string prompt = render_template(model, input);
    const std::string sep = "<<d1omni:sep>>";
    std::vector<llama_token> tokens;
    size_t at = 0;
    bool first = true;
    while (at <= prompt.size()) {
        const size_t next = prompt.find(sep, at);
        std::string piece = prompt.substr(at, next == std::string::npos ? std::string::npos : next - at);
        if (!first) {
            const char* marks[] = {"<<d1omni:state>>", "<<d1omni:question>>", "<<d1omni:option>>"};
            for (const char* mark : marks) {
                const size_t n = std::strlen(mark);
                if (piece.compare(0, n, mark) == 0) {
                    piece = piece.substr(n);
                    break;
                }
            }
        }
        first = false;
        const std::vector<llama_token> piece_tokens = common_tokenize(vocab, piece, false, true);
        tokens.insert(tokens.end(), piece_tokens.begin(), piece_tokens.end());
        if (next == std::string::npos) {
            break;
        }
        at = next + sep.size();
    }
    *token_count += static_cast<int32_t>(tokens.size());
    std::vector<int32_t> markers;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i] == mask) {
            markers.push_back(static_cast<int32_t>(i));
        }
    }
    if (markers.size() != question.option_count) {
        throw std::runtime_error("option markers do not match the question");
    }
    llama_memory_clear(llama_get_memory(ctx), true);
    decode_all(ctx, tokens);
    const int column = question.type == RAC_DECISION_QUESTION_CHOICE ? 0
                       : question.type == RAC_DECISION_QUESTION_SCORE ? 1
                                                                      : 2;
    std::vector<float> scores;
    for (const int32_t marker : markers) {
        const float* embedding = llama_get_embeddings_ith(ctx, marker);
        if (embedding == nullptr) {
            throw std::runtime_error("no embedding at mask token");
        }
        scores.push_back(embedding[column]);
    }
    return softmax(scores, temperature);
}

std::vector<float> score_gliner(llama_model* model, llama_context* ctx, const llama_vocab* vocab,
                                const char* state, const rac_decision_question_t& question,
                                float temperature, int32_t* token_count) {
    const std::vector<llama_token> marker = common_tokenize(vocab, "[L]", false, true);
    if (marker.size() != 1) {
        throw std::runtime_error("decision model has no [L] token");
    }
    common_json options = common_json::array();
    for (size_t i = 0; i < question.option_count; ++i) {
        const rac_decision_option_t& option = question.options[i];
        common_json row = common_json::object();
        row["key"] = option.key != nullptr ? option.key : "";
        row["description"] = option.description != nullptr ? option.description : nullptr;
        options.push_back(row);
    }
    common_json input = common_json::object();
    input["id"] = question.id != nullptr ? question.id : "";
    input["type"] = type_name(question.type);
    input["instructions"] = question.instructions != nullptr ? question.instructions : "";
    input["state"] = state != nullptr ? state : "";
    input["options"] = std::move(options);

    const std::vector<llama_token> tokens =
        common_tokenize(vocab, render_template(model, input), false, true);
    *token_count += static_cast<int32_t>(tokens.size());
    std::vector<int32_t> marks;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i] == marker[0]) {
            marks.push_back(static_cast<int32_t>(i));
        }
    }
    if (marks.size() != question.option_count) {
        throw std::runtime_error("option markers do not match the question");
    }
    if (llama_memory_t mem = llama_get_memory(ctx)) {
        llama_memory_clear(mem, true);
    }
    decode_all(ctx, tokens);
    std::vector<float> scores;
    for (const int32_t at : marks) {
        const float* embedding = llama_get_embeddings_ith(ctx, at);
        if (embedding == nullptr) {
            throw std::runtime_error("no score at [L]");
        }
        scores.push_back(embedding[0]);
    }
    return softmax(scores, temperature);
}

// The d3 and Kev references stop here. d3 has trained weights for this many label
// codes; its vocabulary holds more, but those rows are zero.
constexpr size_t kMaxOptions = 255;

// Option order of the d3 and Kev references: as given, "false" before "true".
std::vector<size_t> false_first_order(const rac_decision_question_t& question) {
    if (question.option_count > kMaxOptions) {
        throw std::runtime_error("a question can have at most " + std::to_string(kMaxOptions) +
                                 " options for this model");
    }
    std::vector<size_t> order(question.option_count);
    std::iota(order.begin(), order.end(), size_t{0});
    if (question.type == RAC_DECISION_QUESTION_NOUL) {
        std::stable_partition(order.begin(), order.end(), [&](size_t index) {
            return noul_polarity(question.options[index].key) == 0;
        });
    }
    return order;
}

// The d3 and Kev templates test a yes/no option for exactly "true".
std::string template_key(const rac_decision_question_t& question, size_t index) {
    const char* key = question.options[index].key;
    if (question.type == RAC_DECISION_QUESTION_NOUL) {
        return noul_polarity(key) == 1 ? "true" : "false";
    }
    return key != nullptr ? key : "";
}

// The id stands in for missing instructions, as in the other families. These two
// templates never see the id, so without it such questions would look the same.
std::string template_instructions(const rac_decision_question_t& question) {
    if (question.instructions != nullptr && question.instructions[0] != '\0') {
        return question.instructions;
    }
    return question.id != nullptr ? question.id : "";
}

// The d3 and Kev templates write a score level by its description only, so a level
// without one is described by its key.
const char* template_description(const rac_decision_question_t& question, size_t index) {
    const rac_decision_option_t& option = question.options[index];
    if (question.type != RAC_DECISION_QUESTION_SCORE) {
        return option.description;
    }
    const std::string_view text = option.description != nullptr ? option.description : "";
    return text.find_first_not_of(" \t\r\n") == std::string_view::npos ? option.key
                                                                       : option.description;
}

std::vector<float> in_request_order(const std::vector<float>& probs,
                                    const std::vector<size_t>& order) {
    std::vector<float> out(probs.size());
    for (size_t slot = 0; slot < order.size(); ++slot) {
        out[order[slot]] = probs[slot];
    }
    return out;
}

struct LabelCode {
    std::string text;
    llama_token token;
};

// A..Z then AA..ZZ, only the codes this vocabulary holds as one token.
std::vector<LabelCode> label_codes(const llama_vocab* vocab, size_t count) {
    std::vector<LabelCode> codes;
    const auto add = [&](const std::string& text) {
        const std::vector<llama_token> toks = common_tokenize(vocab, text, false, false);
        if (toks.size() == 1 && codes.size() < count) {
            codes.push_back({text, toks[0]});
        }
    };
    for (char a = 'A'; a <= 'Z'; ++a) {
        add(std::string(1, a));
    }
    for (char a = 'A'; a <= 'Z' && codes.size() < count; ++a) {
        for (char b = 'A'; b <= 'Z'; ++b) {
            add({a, b});
        }
    }
    if (codes.size() < count) {
        throw std::runtime_error("the question has more options than the model has label codes");
    }
    return codes;
}

std::vector<float> score_d3(llama_model* model, llama_context* ctx, const llama_vocab* vocab,
                            const char* state, const rac_decision_question_t& question,
                            float temperature, int32_t* token_count) {
    const std::vector<size_t> order = false_first_order(question);
    const std::vector<LabelCode> codes = label_codes(vocab, order.size());
    common_json options = common_json::array();
    for (size_t slot = 0; slot < order.size(); ++slot) {
        const char* description = template_description(question, order[slot]);
        common_json row = common_json::object();
        row["key"] = template_key(question, order[slot]);
        row["description"] = description != nullptr ? common_json(description) : common_json(nullptr);
        row["label"] = codes[slot].text;
        options.push_back(row);
    }
    common_json input = common_json::object();
    input["type"] = type_name(question.type);
    input["instructions"] = template_instructions(question);
    input["state"] = state != nullptr ? state : "";
    input["options"] = std::move(options);
    input["images"] = common_json::array();

    const std::vector<llama_token> tokens =
        common_tokenize(vocab, render_template(model, input), false, true);
    *token_count += static_cast<int32_t>(tokens.size());
    llama_memory_clear(llama_get_memory(ctx), true);
    decode_all(ctx, tokens);
    const float* logits = llama_get_logits_ith(ctx, -1);
    if (logits == nullptr) {
        throw std::runtime_error("no logits");
    }
    std::vector<float> scores;
    for (const LabelCode& code : codes) {
        scores.push_back(logits[code.token]);
    }
    return in_request_order(softmax(scores, temperature), order);
}

// Writes "<|name|>" with U+00A6 for "|", so request text never becomes a marker.
std::string escape_special_tokens(const std::string& text) {
    const auto is_name = [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; };
    std::string out;
    size_t done = 0;
    for (size_t open = text.find("<|"); open != std::string::npos; open = text.find("<|", open + 1)) {
        size_t end = open + 2;
        while (end < text.size() && is_name(static_cast<unsigned char>(text[end]))) {
            ++end;
        }
        if (end == open + 2 || text.compare(end, 2, "|>") != 0) {
            continue;
        }
        out.append(text, done, open - done);
        out += "<\xC2\xA6" + text.substr(open + 2, end - open - 2) + "\xC2\xA6>";
        done = end + 2;
    }
    return out.append(text, done, std::string::npos);
}

std::vector<float> score_kev(llama_model* model, llama_context* ctx, const llama_vocab* vocab,
                             const char* state, const rac_decision_question_t& question,
                             float temperature, int32_t* token_count) {
    const std::vector<llama_token> option_end = common_tokenize(vocab, "<|box_end|>", false, true);
    if (option_end.size() != 1) {
        throw std::runtime_error("decision model has no <|box_end|> token");
    }
    const std::vector<size_t> order = false_first_order(question);
    common_json options = common_json::array();
    for (const size_t index : order) {
        const char* description = template_description(question, index);
        common_json row = common_json::object();
        row["key"] = escape_special_tokens(template_key(question, index));
        row["description"] = description != nullptr
                                 ? common_json(escape_special_tokens(description))
                                 : common_json(nullptr);
        options.push_back(row);
    }
    common_json input = common_json::object();
    input["type"] = type_name(question.type);
    input["instructions"] =
        escape_special_tokens(template_instructions(question));
    input["state"] = escape_special_tokens(state != nullptr ? state : "");
    input["options"] = std::move(options);

    const std::vector<llama_token> tokens =
        common_tokenize(vocab, render_template(model, input), false, true);
    *token_count += static_cast<int32_t>(tokens.size());
    std::vector<int32_t> markers;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i] == option_end[0]) {
            markers.push_back(static_cast<int32_t>(i));
        }
    }
    if (markers.size() != question.option_count) {
        throw std::runtime_error("option markers do not match the question");
    }
    llama_memory_clear(llama_get_memory(ctx), true);
    decode_all(ctx, tokens);

    // Each output holds the question vector, then the option vector.
    const int32_t width = llama_model_n_embd_out(model) / 2;
    const float* asked = llama_get_embeddings_ith(ctx, static_cast<int32_t>(tokens.size()) - 1);
    std::vector<float> scores;
    for (const int32_t marker : markers) {
        const float* option = llama_get_embeddings_ith(ctx, marker);
        if (asked == nullptr || option == nullptr || width <= 0) {
            throw std::runtime_error("no embedding for the question or an option");
        }
        const float dot = std::inner_product(asked, asked + width, option + width, 0.0f);
        scores.push_back(dot / std::sqrt(static_cast<float>(width)));
    }
    return in_request_order(softmax(scores, temperature), order);
}

// A list the converter stores as a JSON string, since llama.cpp leaves array
// keys out of the model metadata. Empty when the key is missing or malformed.
std::vector<std::string> meta_str_list(const llama_model* model, const std::string& key) {
    const int32_t n = llama_model_meta_val_str(model, key.c_str(), nullptr, 0);
    if (n < 0) {
        return {};
    }
    std::string value(static_cast<size_t>(n) + 1, '\0');
    llama_model_meta_val_str(model, key.c_str(), value.data(), value.size());
    value.resize(static_cast<size_t>(n));
    return rac_llamacpp_pplx_parse_string_list(value);
}

// One sequence of a pplx-decider-joint request: the questions it carries, in
// request order, and their tokens.
struct PplxSequence {
    std::vector<size_t> questions;
    std::vector<llama_token> tokens;
    std::vector<int32_t> markers;
};

class PplxJoint {
   public:
    PplxJoint(llama_model* model, const llama_vocab* vocab) : model_(model), vocab_(vocab) {
        const std::string arch = meta_str(model, "general.architecture");
        marker_text_ = meta_str(model, arch + ".decision.marker");
        codes_ = meta_str_list(model, arch + ".decision.codes");
        escapes_ = meta_str_list(model, arch + ".decision.escapes");
        const std::vector<llama_token> marker = common_tokenize(vocab, marker_text_, false, true);
        if (marker_text_.empty() || marker.size() != 1) {
            throw std::runtime_error("pplx-decider marker is not one token");
        }
        marker_ = marker[0];
        if (codes_.empty() || codes_.size() > 255) {
            throw std::runtime_error("pplx-decider needs 1 to 255 answer codes");
        }
        for (const std::string& code : codes_) {
            const std::vector<llama_token> ids = common_tokenize(vocab, code, false, false);
            if (ids.size() != 1) {
                throw std::runtime_error("pplx-decider answer code is not one token: " + code);
            }
            code_ids_.push_back(ids[0]);
        }
    }

    size_t max_options() const { return codes_.size(); }

    std::string escaped(const std::string& text) const {
        return rac_llamacpp_pplx_escape(text, escapes_);
    }

    PplxSequence encode(const char* state, const rac_decision_question_t* questions,
                        const std::vector<size_t>& indices) const {
        common_json rows = common_json::array();
        for (const size_t index : indices) {
            const rac_decision_question_t& question = questions[index];
            std::vector<std::string> texts;
            std::vector<size_t> order;
            rac_llamacpp_pplx_option_rows(question, &texts, &order);
            common_json options = common_json::array();
            for (size_t slot = 0; slot < texts.size(); ++slot) {
                common_json option = common_json::object();
                option["label"] = codes_[slot];
                option["description"] = escaped(texts[slot]);
                options.push_back(option);
            }
            common_json row = common_json::object();
            row["instructions"] = question.instructions != nullptr
                                      ? common_json(escaped(question.instructions))
                                      : common_json();
            row["options"] = std::move(options);
            rows.push_back(std::move(row));
        }
        common_json input = common_json::object();
        input["state"] = escaped(state != nullptr ? state : "");
        input["questions"] = std::move(rows);

        PplxSequence sequence;
        sequence.questions = indices;
        sequence.tokens = common_tokenize(vocab_, render_template(model_, input), false, true);
        for (size_t i = 0; i < sequence.tokens.size(); ++i) {
            if (sequence.tokens[i] == marker_) {
                sequence.markers.push_back(static_cast<int32_t>(i));
            }
        }
        if (sequence.markers.size() != indices.size()) {
            throw std::runtime_error("pplx-decider markers do not match the questions");
        }
        return sequence;
    }

    // Raw code logits at each marker, one row per question of the sequence.
    std::vector<std::vector<float>> logits(llama_context* ctx, const PplxSequence& sequence) const {
        // Not llama_batch_init: it does not report a failed allocation.
        const size_t count = sequence.tokens.size();
        std::vector<llama_token> tokens = sequence.tokens;
        std::vector<llama_pos> positions(count);
        std::iota(positions.begin(), positions.end(), 0);
        std::vector<int32_t> sequence_counts(count, 1);
        llama_seq_id sequence_id = 0;
        std::vector<llama_seq_id*> sequence_ids(count, &sequence_id);
        std::vector<int8_t> wants_logits(count, 0);
        for (const int32_t marker : sequence.markers) {
            wants_logits[static_cast<size_t>(marker)] = 1;
        }
        llama_batch batch{};
        batch.n_tokens = static_cast<int32_t>(count);
        batch.token = tokens.data();
        batch.pos = positions.data();
        batch.n_seq_id = sequence_counts.data();
        batch.seq_id = sequence_ids.data();
        batch.logits = wants_logits.data();
        llama_memory_clear(llama_get_memory(ctx), true);
        if (llama_decode(ctx, batch) != 0) {
            throw std::runtime_error("llama_decode failed");
        }
        std::vector<std::vector<float>> rows;
        for (const int32_t marker : sequence.markers) {
            const float* row = llama_get_logits_ith(ctx, marker);
            if (row == nullptr) {
                throw std::runtime_error("no logits at the pplx-decider marker");
            }
            std::vector<float> codes;
            for (const llama_token id : code_ids_) {
                if (!std::isfinite(row[id])) {
                    throw std::runtime_error("pplx-decider logit is not finite");
                }
                codes.push_back(row[id]);
            }
            rows.push_back(std::move(codes));
        }
        return rows;
    }

   private:
    llama_model* model_;
    const llama_vocab* vocab_;
    std::string marker_text_;
    llama_token marker_ = LLAMA_TOKEN_NULL;
    std::vector<std::string> codes_;
    std::vector<llama_token> code_ids_;
    std::vector<std::string> escapes_;
};

void validate_pplx(const rac_decision_question_t* questions, size_t question_count,
                   size_t max_options) {
    std::vector<std::string> ids;
    for (size_t i = 0; i < question_count; ++i) {
        const rac_decision_question_t& question = questions[i];
        const std::string id = question.id != nullptr ? question.id : "";
        if (id.empty() || std::find(ids.begin(), ids.end(), id) != ids.end()) {
            throw std::invalid_argument("question ids must be nonempty and unique");
        }
        ids.push_back(id);
        if (question.option_count < 1 || question.option_count > max_options) {
            throw std::invalid_argument("question '" + id + "': 1 to " +
                                        std::to_string(max_options) + " options are supported");
        }
        if (question.type == RAC_DECISION_QUESTION_SCORE && question.option_count < 2) {
            throw std::invalid_argument("question '" + id + "': a score needs at least two levels");
        }
        if (question.type == RAC_DECISION_QUESTION_NOUL) {
            const int first =
                question.option_count == 2 ? noul_polarity(question.options[0].key) : -1;
            const int second = first < 0 ? -1 : noul_polarity(question.options[1].key);
            if (second < 0 || first == second) {
                throw std::invalid_argument("question '" + id +
                                            "': yes/no needs one true/yes and one false/no option");
            }
        }
        if (question.type == RAC_DECISION_QUESTION_CHOICE) {
            std::vector<std::string> keys;
            for (size_t j = 0; j < question.option_count; ++j) {
                const std::string key =
                    question.options[j].key != nullptr ? question.options[j].key : "";
                if (std::find(keys.begin(), keys.end(), key) != keys.end()) {
                    throw std::invalid_argument("question '" + id +
                                                "': option keys must be unique");
                }
                keys.push_back(key);
            }
        }
    }
}

// Probabilities of every question, parallel to the request options. Each
// question runs in its own sequence unless joint grouping is asked for; a
// joint sequence over the context is split in halves, as the reference does.
std::vector<std::vector<float>>
score_pplx(llama_model* model, llama_context* ctx, const llama_vocab* vocab, const char* state,
           const rac_decision_question_t* questions, size_t question_count,
           const rac_decision_options_t* options, int32_t* token_count) {
    const PplxJoint joint(model, vocab);
    validate_pplx(questions, question_count, joint.max_options());
    const size_t limit = decode_limit(ctx);
    const bool grouped = options != nullptr && options->grouping == RAC_DECISION_GROUPING_JOINT;
    std::vector<std::vector<size_t>> groups;
    if (grouped) {
        groups.emplace_back();
        for (size_t i = 0; i < question_count; ++i) {
            groups.back().push_back(i);
        }
    } else {
        for (size_t i = 0; i < question_count; ++i) {
            groups.push_back({i});
        }
    }

    std::vector<PplxSequence> sequences;
    while (!groups.empty()) {
        std::vector<size_t> group = std::move(groups.back());
        groups.pop_back();
        PplxSequence sequence = joint.encode(state, questions, group);
        if (sequence.tokens.size() <= limit && group.size() <= kRacLlamacppPplxMaxMarkers) {
            sequences.push_back(std::move(sequence));
            continue;
        }
        if (group.size() == 1) {
            throw prompt_too_long("question '" + std::string(questions[group[0]].id) + "' needs " +
                                  std::to_string(sequence.tokens.size()) + " tokens, over the " +
                                  std::to_string(limit) + "-token context");
        }
        const auto middle = group.begin() + static_cast<std::ptrdiff_t>(group.size() / 2);
        groups.emplace_back(middle, group.end());
        groups.emplace_back(group.begin(), middle);
    }

    std::vector<std::vector<float>> probs(question_count);
    for (const PplxSequence& sequence : sequences) {
        *token_count += static_cast<int32_t>(sequence.tokens.size());
        const std::vector<std::vector<float>> rows = joint.logits(ctx, sequence);
        for (size_t row = 0; row < rows.size(); ++row) {
            const size_t index = sequence.questions[row];
            const rac_decision_question_t& question = questions[index];
            std::vector<std::string> texts;
            std::vector<size_t> order;
            rac_llamacpp_pplx_option_rows(question, &texts, &order);
            const std::vector<float> scores(
                rows[row].begin(), rows[row].begin() + static_cast<std::ptrdiff_t>(order.size()));
            const std::vector<float> prompt_probs = softmax(
                scores, temperature_for(model, question.type, question.option_count, options));
            probs[index].assign(question.option_count, 0.0f);
            for (size_t slot = 0; slot < order.size(); ++slot) {
                probs[index][order[slot]] = prompt_probs[slot];
            }
        }
    }
    return probs;
}

}  // namespace

std::string rac_llamacpp_d1_break(const std::string& text,
                                  const std::vector<std::string>& spellings) {
    if (text.empty() || spellings.empty()) {
        return text;
    }
    std::string first_bytes;
    for (const std::string& spelling : spellings) {
        if (!spelling.empty() && first_bytes.find(spelling[0]) == std::string::npos) {
            first_bytes += spelling[0];
        }
    }
    static const std::string zwsp = "\xE2\x80\x8B";
    std::string cur = text;
    for (bool changed = true; changed;) {
        changed = false;
        std::string out;
        for (size_t i = 0; i < cur.size();) {
            const std::string* hit = nullptr;
            if (first_bytes.find(cur[i]) != std::string::npos) {
                for (const std::string& spelling : spellings) {
                    if (!spelling.empty() &&
                        cur.compare(i, spelling.size(), spelling) == 0) {
                        hit = &spelling;
                        break;
                    }
                }
            }
            if (hit == nullptr) {
                out += cur[i++];
                continue;
            }
            const unsigned char c = static_cast<unsigned char>((*hit)[0]);
            const size_t first_len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            out += hit->substr(0, first_len) + zwsp + hit->substr(first_len);
            i += hit->size();
            changed = true;
        }
        cur = std::move(out);
    }
    return cur;
}

std::string rac_llamacpp_d1_option_key(rac_decision_question_type_t type,
                                       const std::string& key, size_t index) {
    return type == RAC_DECISION_QUESTION_SCORE ? std::to_string(index) : key;
}

std::string rac_llamacpp_pplx_escape(const std::string& text,
                                     const std::vector<std::string>& escapes) {
    std::string out = text;
    for (const std::string& token : escapes) {
        if (token.empty()) {
            continue;
        }
        std::string replacement;
        for (const char c : token) {
            replacement += c == '<'   ? "\xEF\xBC\x9C"
                           : c == '>' ? "\xEF\xBC\x9E"
                                      : std::string(1, c);
        }
        std::string next;
        size_t at = 0;
        for (size_t found; (found = out.find(token, at)) != std::string::npos;
             at = found + token.size()) {
            next.append(out, at, found - at);
            next += replacement;
        }
        next.append(out, at, std::string::npos);
        out = std::move(next);
    }
    return out;
}

std::vector<std::string> rac_llamacpp_pplx_parse_string_list(const std::string& json) {
    const common_json parsed = common_json::parse_no_throw(json);
    std::vector<std::string> out;
    if (parsed.is_discarded() || !parsed.is_array()) {
        return out;
    }
    for (const auto& item : parsed) {
        if (!item.is_string()) {
            return {};
        }
        out.push_back(item.get<std::string>());
    }
    return out;
}

void rac_llamacpp_pplx_option_rows(const rac_decision_question_t& question,
                                   std::vector<std::string>* texts, std::vector<size_t>* order) {
    texts->clear();
    order->clear();
    if (question.type == RAC_DECISION_QUESTION_NOUL) {
        for (const int polarity : {0, 1}) {
            for (size_t i = 0; i < question.option_count; ++i) {
                if (noul_polarity(question.options[i].key) != polarity) {
                    continue;
                }
                const char* description = question.options[i].description;
                const bool described = description != nullptr && description[0] != '\0';
                texts->push_back(described       ? description
                                 : polarity == 1 ? "Yes / true"
                                                 : "No / false");
                order->push_back(i);
            }
        }
        return;
    }
    for (size_t i = 0; i < question.option_count; ++i) {
        const rac_decision_option_t& option = question.options[i];
        const std::string key = option.key != nullptr ? option.key : "";
        if (question.type == RAC_DECISION_QUESTION_CHOICE) {
            texts->push_back(option.description != nullptr ? key + ": " + option.description : key);
        } else {
            const char* level = template_description(question, i);
            texts->push_back(level != nullptr ? level : "");
        }
        order->push_back(i);
    }
}

rac_llamacpp_d1_kind rac_llamacpp_d1_kind_of(const llama_model* model) {
    const std::string key = meta_str(model, "general.architecture") + ".decision.type";
    const std::string type = meta_str(model, key);
    if (type == "lfm2-d1") {
        return rac_llamacpp_d1_kind::lfm2;
    }
    if (type == "lfm3-d1" || type == "lfm3-d1-omni") {
        return rac_llamacpp_d1_kind::lfm3;
    }
    if (type == "lfm2-d1-omni") {
        return rac_llamacpp_d1_kind::omni;
    }
    if (type == "gliner") {
        return rac_llamacpp_d1_kind::gliner;
    }
    if (type == "vllm-d3") {
        return rac_llamacpp_d1_kind::d3;
    }
    if (type == "kev") {
        return rac_llamacpp_d1_kind::kev;
    }
    if (type == "pplx-decider-joint") {
        return rac_llamacpp_d1_kind::pplx_joint;
    }
    return rac_llamacpp_d1_kind::none;
}

bool rac_llamacpp_d1_reads_logits(rac_llamacpp_d1_kind kind) {
    return kind == rac_llamacpp_d1_kind::lfm2 || kind == rac_llamacpp_d1_kind::lfm3 ||
           kind == rac_llamacpp_d1_kind::d3 || kind == rac_llamacpp_d1_kind::pplx_joint;
}

rac_result_t rac_llamacpp_d1_decide(llama_model* model, llama_context* ctx, rac_llamacpp_d1_kind kind,
                                    const char* state, const rac_decision_question_t* questions,
                                    size_t question_count, const rac_decision_options_t* options,
                                    rac_decision_result_t* output, const char* model_id) {
    const auto started = std::chrono::steady_clock::now();
    output->answers =
        static_cast<rac_decision_answer_t*>(std::calloc(question_count, sizeof(rac_decision_answer_t)));
    if (output->answers == nullptr) {
        return RAC_ERROR_OUT_OF_MEMORY;
    }
    output->answer_count = question_count;
    const llama_vocab* vocab = llama_model_get_vocab(model);
    int32_t n_tokens = 0;
    try {
        std::vector<std::vector<float>> pplx_probs;
        if (kind == rac_llamacpp_d1_kind::pplx_joint) {
            pplx_probs =
                score_pplx(model, ctx, vocab, state, questions, question_count, options, &n_tokens);
        }
        for (size_t i = 0; i < question_count; ++i) {
            const rac_decision_question_t& question = questions[i];
            auto& answer = output->answers[i];
            answer.id = question.id != nullptr ? strdup(question.id) : strdup("");
            answer.type = question.type;
            answer.probability_count = question.option_count;
            answer.probabilities = static_cast<float*>(
                std::calloc(question.option_count > 0 ? question.option_count : 1, sizeof(float)));
            if (answer.id == nullptr || answer.probabilities == nullptr) {
                rac_decision_result_free(output);
                return RAC_ERROR_OUT_OF_MEMORY;
            }
            if (question.option_count == 0) {
                continue;
            }
            if (question.type == RAC_DECISION_QUESTION_NOUL) {
                if (question.option_count != 2) {
                    throw std::runtime_error("a yes/no decision needs two options");
                }
                int yes = 0;
                int no = 0;
                for (size_t j = 0; j < question.option_count; ++j) {
                    const int polarity = noul_polarity(question.options[j].key);
                    if (polarity == 1) {
                        ++yes;
                    } else if (polarity == 0) {
                        ++no;
                    } else {
                        throw std::runtime_error("yes/no options must be true/false or yes/no");
                    }
                }
                if (yes != 1 || no != 1) {
                    throw std::runtime_error("yes/no options must name both sides once");
                }
            }
            const float temperature = temperature_for(model, question.type, question.option_count, options);
            std::vector<float> probs;
            if (kind == rac_llamacpp_d1_kind::pplx_joint) {
                probs = std::move(pplx_probs[i]);
            } else if (kind == rac_llamacpp_d1_kind::omni) {
                probs = score_omni(model, ctx, vocab, state, question, temperature, &n_tokens);
            } else if (kind == rac_llamacpp_d1_kind::gliner) {
                probs = score_gliner(model, ctx, vocab, state, question, temperature, &n_tokens);
            } else if (kind == rac_llamacpp_d1_kind::d3) {
                probs = score_d3(model, ctx, vocab, state, question, temperature, &n_tokens);
            } else if (kind == rac_llamacpp_d1_kind::kev) {
                probs = score_kev(model, ctx, vocab, state, question, temperature, &n_tokens);
            } else if (kind == rac_llamacpp_d1_kind::lfm3) {
                probs = score_lfm2(model, ctx, vocab, state, question, temperature, true,
                                   &n_tokens);
            } else {
                probs = score_lfm2(model, ctx, vocab, state, question, temperature, false,
                                   &n_tokens);
            }
            if (!std::all_of(probs.begin(), probs.end(), [](float p) { return std::isfinite(p); })) {
                throw std::runtime_error("the model returned a score that is not a number");
            }
            std::memcpy(answer.probabilities, probs.data(), probs.size() * sizeof(float));
            switch (question.type) {
                case RAC_DECISION_QUESTION_CHOICE: {
                    const size_t best = static_cast<size_t>(
                        std::max_element(probs.begin(), probs.end()) - probs.begin());
                    answer.choice = strdup(question.options[best].key != nullptr ? question.options[best].key : "");
                    if (answer.choice == nullptr) {
                        rac_decision_result_free(output);
                        return RAC_ERROR_OUT_OF_MEMORY;
                    }
                    answer.confidence = confidence_of(kind, question.type, probs);
                    break;
                }
                case RAC_DECISION_QUESTION_NOUL: {
                    size_t true_index = probs.size();
                    for (size_t j = 0; j < probs.size(); ++j) {
                        if (noul_polarity(question.options[j].key) == 1) {
                            true_index = j;
                            break;
                        }
                    }
                    if (true_index >= probs.size()) {
                        throw std::runtime_error("yes/no options must be true/false or yes/no");
                    }
                    answer.noul = probs[true_index];
                    answer.confidence = confidence_of(kind, question.type, probs);
                    break;
                }
                case RAC_DECISION_QUESTION_SCORE: {
                    double expected = 0.0;
                    for (size_t j = 0; j < probs.size(); ++j) {
                        expected += static_cast<double>(j) * probs[j];
                    }
                    answer.score = static_cast<float>(expected);
                    answer.confidence = confidence_of(kind, question.type, probs);
                    break;
                }
                default:
                    break;
            }
        }
    } catch (const std::invalid_argument& error) {
        rac_error_set_details(error.what());
        rac_decision_result_free(output);
        return RAC_ERROR_INVALID_ARGUMENT;
    } catch (const prompt_too_long& error) {
        RAC_LOG_ERROR(kLogCategory, "%s", error.what());
        rac_error_set_details(error.what());
        rac_decision_result_free(output);
        return RAC_ERROR_TEXT_TOO_LONG;
    } catch (const std::bad_alloc&) {
        rac_decision_result_free(output);
        return RAC_ERROR_OUT_OF_MEMORY;
    } catch (const std::exception&) {
        rac_decision_result_free(output);
        return RAC_ERROR_INFERENCE_FAILED;
    }
    output->processing_time_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
            .count();
    output->model_id = model_id != nullptr ? strdup(model_id) : strdup("");
    output->input_tokens = n_tokens;
    if (output->model_id == nullptr) {
        rac_decision_result_free(output);
        return RAC_ERROR_OUT_OF_MEMORY;
    }
    return RAC_SUCCESS;
}

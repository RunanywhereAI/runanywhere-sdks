// SPDX-License-Identifier: Apache-2.0
//
// config_loader.cpp — T4.7 proto-bytes + minimal YAML loaders.
//
// YAML subset supported
// ---------------------
// The parser deliberately implements a small subset of YAML that is
// nonetheless sufficient for every field in pipeline.proto and
// solutions.proto. Supported features:
//
//   * Block mappings — `key: value` per line, deeper indent implies a
//     nested mapping.
//   * Block sequences — `- item` per line, deeper indent implies a
//     nested mapping as the sequence element.
//   * Scalar values — bare or single/double-quoted strings, integers,
//     floats, booleans (`true` / `false`).
//   * Comments — from `#` to end of line.
//
// Unsupported (and intentionally so, to keep the parser ~250 LoC):
//   * Flow style, except inline [] for empty lists and {} for empty settings
//     (unsupported examples: `{a: 1, b: 2}`, `[1, 2]`)
//   * Anchors/aliases, folded/literal block scalars, tags.
//   * Multi-document streams.
//
// The parser emits a generic YamlNode tree (scalar / sequence /
// mapping) which the translation layer below maps into the proto
// fields we care about. Unknown keys are ignored with a warning-style
// detail message so frontends can evolve without breaking the loader.

#include "rac/solutions/config_loader.hpp"

#include "pipeline.pb.h"
#include "solutions.pb.h"

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <locale>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "pipeline_limits.hpp"
#include "rac/core/rac_error.h"
#include "yaml_text.hpp"

namespace rac::solutions {

namespace {

// ===========================================================================
// YAML NODE MODEL
// ===========================================================================

enum class YamlDocument { Unknown, Pipeline, Solution };

YamlDocument document_for_key(std::string_view key) {
    if (key == "operators" || key == "edges" || key == "options")
        return YamlDocument::Pipeline;
    if (key == "voice_agent" || key == "rag" || key == "agent_loop" || key == "time_series")
        return YamlDocument::Solution;
    return YamlDocument::Unknown;
}

struct YamlNode;
using YamlNodePtr = std::shared_ptr<YamlNode>;

struct YamlNode {
    enum class Kind { Scalar, Sequence, Mapping, FlowCollection };
    Kind kind = Kind::Scalar;
    YamlDocument document = YamlDocument::Unknown;

    std::string scalar;
    std::vector<YamlNodePtr> sequence;
    std::vector<std::pair<std::string, YamlNodePtr>> mapping;

    static YamlNodePtr make_scalar(std::string v) {
        auto n = std::make_shared<YamlNode>();
        n->kind = Kind::Scalar;
        n->scalar = std::move(v);
        return n;
    }
    static YamlNodePtr make_sequence() {
        auto n = std::make_shared<YamlNode>();
        n->kind = Kind::Sequence;
        return n;
    }
    static YamlNodePtr make_mapping() {
        auto n = std::make_shared<YamlNode>();
        n->kind = Kind::Mapping;
        return n;
    }

    YamlNodePtr find(std::string_view key) const {
        if (kind != Kind::Mapping)
            return nullptr;
        for (const auto& [k, v] : mapping) {
            if (k == key)
                return v;
        }
        return nullptr;
    }
};

// ===========================================================================
// YAML PARSER
// ===========================================================================

class YamlParser {
   public:
    explicit YamlParser(const std::string& text) {
        // Split into raw lines, stripping comments and trailing WS.
        std::istringstream in(text);
        in.ignore(yaml_content_offset(text));
        std::string line;
        while (std::getline(in, line)) {
            // Strip comments (outside of quotes). Tracking quote state
            // keeps us honest for strings containing '#'.
            std::string clean;
            bool in_sq = false, in_dq = false;
            char last_token_char = '\0';
            size_t last_token_pos = 0;
            const size_t first_token_pos = line.find_first_not_of(" \t");
            bool after_ws = true;
            for (size_t i = 0; i < line.size(); ++i) {
                const char c = line[i];
                if (i > 0) {
                    const char prev = line[i - 1];
                    after_ws = prev == ' ' || prev == '\t';
                    if (!after_ws) {
                        last_token_char = prev;
                        last_token_pos = i - 1;
                    }
                }
                const bool can_open =
                    last_token_char == '\0' ||
                    (after_ws && (last_token_char == ':' ||
                                  (last_token_char == '-' && last_token_pos == first_token_pos)));
                if ((in_sq && c == '\'' && i + 1 < line.size() && line[i + 1] == '\'') ||
                    (in_dq && c == '\\' && i + 1 < line.size())) {
                    clean.push_back(c);
                    clean.push_back(line[++i]);
                    continue;
                }
                if (!in_dq && c == '\'') {
                    if (in_sq || can_open)
                        in_sq = !in_sq;
                    clean.push_back(c);
                    continue;
                }
                if (!in_sq && c == '"') {
                    if (in_dq || can_open)
                        in_dq = !in_dq;
                    clean.push_back(c);
                    continue;
                }
                if (!in_sq && !in_dq && c == '#' && after_ws)
                    break;
                clean.push_back(c);
            }
            // Trim trailing WS.
            while (!clean.empty() &&
                   (clean.back() == ' ' || clean.back() == '\t' || clean.back() == '\r')) {
                clean.pop_back();
            }
            // Child lookahead needs the next content line to determine indentation.
            if (!clean.empty())
                lines_.push_back(std::move(clean));
        }
    }

    YamlNodePtr parse(std::string* err) {
        size_t idx = 0;
        // Blanks and comments have already been removed. Accept one YAML document.
        if (idx < lines_.size() && lines_[idx] == "---")
            ++idx;
        if (idx >= lines_.size())
            return YamlNode::make_mapping();
        const int base_indent = leading_spaces(lines_[idx]);
        auto root = parse_block(idx, base_indent, err, {}, true);
        if (idx < lines_.size() && lines_[idx] == "...")
            ++idx;
        if (idx < lines_.size() && err && err->empty()) {
            *err = "unexpected trailing content after YAML root block";
        }
        return root;
    }

   private:
    std::vector<std::string> lines_;

    static bool is_blank(const std::string& s) {
        for (char c : s) {
            if (c != ' ' && c != '\t')
                return false;
        }
        return true;
    }

    static int leading_spaces(const std::string& s) {
        int n = 0;
        for (char c : s) {
            if (c == ' ')
                ++n;
            else if (c == '\t')
                n += 2;  // tolerate tabs as 2 spaces
            else
                break;
        }
        return n;
    }

    static std::string strip(const std::string& s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == ' ' || s[a] == '\t'))
            ++a;
        size_t b = s.size();
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t'))
            --b;
        return s.substr(a, b - a);
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    static std::string unquote(const std::string& s) {
        if (s.size() < 2 || s.front() != s.back() || (s.front() != '"' && s.front() != '\'')) {
            return s;
        }
        const std::string_view body(s.data() + 1, s.size() - 2);
        std::string out;
        out.reserve(body.size());
        if (s.front() == '\'') {
            for (size_t i = 0; i < body.size(); ++i) {
                out.push_back(body[i]);
                if (body[i] == '\'' && i + 1 < body.size() && body[i + 1] == '\'')
                    ++i;
            }
            return out;
        }
        constexpr std::string_view kEscapes = "0abt\tnvfre \"/\\";
        constexpr std::string_view kDecoded("\0\a\b\t\t\n\v\f\r\x1b \"/\\", kEscapes.size());
        constexpr std::string_view kNamed = "N_LP";
        constexpr uint32_t kNamedCodePoints[] = {0x85, 0xA0, 0x2028, 0x2029};
        for (size_t i = 0; i < body.size(); ++i) {
            if (body[i] != '\\' || i + 1 == body.size()) {
                out.push_back(body[i]);
                continue;
            }
            const char e = body[++i];
            if (const size_t k = kEscapes.find(e); k != std::string_view::npos) {
                out.push_back(kDecoded[k]);
                continue;
            }
            if (const size_t k = kNamed.find(e); k != std::string_view::npos) {
                append_utf8(out, kNamedCodePoints[k]);
                continue;
            }
            const size_t digits = e == 'x' ? 2 : (e == 'u' ? 4 : (e == 'U' ? 8 : 0));
            uint32_t cp = 0;
            const char* first = body.data() + i + 1;
            if (digits != 0 && i + digits < body.size() &&
                std::from_chars(first, first + digits, cp, 16).ptr == first + digits &&
                cp <= 0x10FFFF && (cp < 0xD800 || cp > 0xDFFF)) {
                append_utf8(out, cp);
                i += digits;
                continue;
            }
            out.push_back('\\');
            out.push_back(e);
        }
        return out;
    }

    // Distinguish inline [] and {} from quoted scalars before unquoting.
    static YamlNodePtr parse_value(const std::string& value) {
        auto node = YamlNode::make_scalar(unquote(value));
        if (value.starts_with('[') || value.starts_with('{'))
            node->kind = YamlNode::Kind::FlowCollection;
        return node;
    }

    /// Parse the block starting at `idx` whose first line has indent
    /// >= base_indent. Advances idx past the consumed region.
    YamlNodePtr parse_block(size_t& idx, int base_indent, std::string* err,
                            std::string_view key = {}, bool root = false) {
        // Skip blank lines.
        while (idx < lines_.size() && is_blank(lines_[idx]))
            ++idx;
        if (idx >= lines_.size())
            return YamlNode::make_mapping();

        const std::string& first = lines_[idx];
        const int indent = leading_spaces(first);
        if (indent < base_indent)
            return YamlNode::make_mapping();

        const std::string trimmed = strip(first);
        if (trimmed.starts_with("- ") || trimmed == "-") {
            return parse_sequence(idx, indent, err, key);
        }
        return parse_mapping(idx, indent, err, root);
    }

    // A sequence can start at its key's column. A mapping there is a sibling.
    YamlNodePtr parse_key_child(size_t& idx, int key_indent, std::string* err,
                                std::string_view key) {
        if (idx < lines_.size()) {
            const int indent = leading_spaces(lines_[idx]);
            const auto next = strip(lines_[idx]);
            if (indent > key_indent ||
                (indent == key_indent && (next.starts_with("- ") || next == "-"))) {
                return parse_block(idx, indent, err, key);
            }
        }
        return YamlNode::make_mapping();
    }

    // In block YAML a mapping colon must be followed by whitespace or end of line.
    // Skip the opening quoted token so even ": " inside a scalar stays literal.
    static size_t mapping_colon(std::string_view text, std::string* err) {
        // A colon inside a flow collection cannot introduce a block mapping.
        if (text.starts_with('{') || text.starts_with('[')) {
            if (err)
                *err = "unsupported flow collection, use a block mapping or sequence";
            return std::string_view::npos;
        }
        const char quote = text.empty() ? '\0' : text.front();
        bool quoted = quote == '"' || quote == '\'';
        for (size_t i = quoted ? 1 : 0; i < text.size(); ++i) {
            const char c = text[i];
            if (quoted) {
                if ((quote == '"' && c == '\\') ||
                    (quote == '\'' && c == '\'' && i + 1 < text.size() && text[i + 1] == '\'')) {
                    ++i;
                } else if (c == quote) {
                    quoted = false;
                }
            } else if (c == ':' &&
                       (i + 1 == text.size() || text[i + 1] == ' ' || text[i + 1] == '\t')) {
                return i;
            }
        }
        return std::string_view::npos;
    }

    YamlNodePtr parse_sequence(size_t& idx, int indent, std::string* err,
                               std::string_view key_name) {
        auto node = YamlNode::make_sequence();
        while (idx < lines_.size() && (!err || err->empty())) {
            if (is_blank(lines_[idx])) {
                ++idx;
                continue;
            }
            const int line_indent = leading_spaces(lines_[idx]);
            if (line_indent < indent)
                break;
            if (line_indent > indent)
                break;  // shouldn't happen at this level

            const std::string trimmed = strip(lines_[idx]);
            if (!trimmed.starts_with("- ") && trimmed != "-")
                break;

            std::string after = trimmed.size() > 1 ? strip(trimmed.substr(1)) : std::string();
            ++idx;

            // Three flavours: "- scalar", "- key: value" (inline map
            // starting element), or "-" followed by indented block.
            if (!after.empty()) {
                const auto colon = mapping_colon(after, err);
                if (colon != std::string::npos) {
                    // The first key sets the column for the rest of this item.
                    const int key_indent = indent + 1 + leading_spaces(trimmed.substr(1));
                    auto map = YamlNode::make_mapping();
                    std::string key = unquote(strip(after.substr(0, colon)));
                    std::string val = strip(after.substr(colon + 1));
                    if (val.empty()) {
                        map->mapping.emplace_back(std::move(key),
                                                  parse_key_child(idx, key_indent, err, key));
                    } else {
                        map->mapping.emplace_back(std::move(key), parse_value(val));
                    }
                    // parse_key_child already consumed any valid nested block.
                    while (idx < lines_.size() && (!err || err->empty())) {
                        if (is_blank(lines_[idx])) {
                            ++idx;
                            continue;
                        }
                        const int ii = leading_spaces(lines_[idx]);
                        if (ii <= indent)
                            break;
                        if (ii != key_indent) {
                            if (err)
                                *err = "unexpected indentation";
                            return node;
                        }
                        const std::string tt = strip(lines_[idx]);
                        if (tt.starts_with("- ") || tt == "-") {
                            break;
                        }
                        // Sub-key of the same element.
                        auto cc = mapping_colon(tt, err);
                        if (cc == std::string::npos)
                            break;
                        std::string k2 = unquote(strip(tt.substr(0, cc)));
                        std::string v2 = strip(tt.substr(cc + 1));
                        ++idx;
                        if (v2.empty()) {
                            map->mapping.emplace_back(std::move(k2),
                                                      parse_key_child(idx, ii, err, k2));
                        } else {
                            map->mapping.emplace_back(std::move(k2), parse_value(v2));
                        }
                    }
                    node->sequence.push_back(std::move(map));
                } else {
                    node->sequence.push_back(YamlNode::make_scalar(unquote(after)));
                }
            } else {
                // Bare "-"; child block below.
                if (idx < lines_.size() && !is_blank(lines_[idx]) &&
                    leading_spaces(lines_[idx]) > indent) {
                    const auto child = strip(lines_[idx]);
                    if (!child.starts_with("- ") && child != "-" &&
                        mapping_colon(child, err) == std::string::npos) {
                        node->sequence.push_back(YamlNode::make_scalar(unquote(child)));
                        ++idx;
                    } else {
                        node->sequence.push_back(
                            parse_block(idx, leading_spaces(lines_[idx]), err));
                    }
                } else {
                    node->sequence.push_back(YamlNode::make_scalar(""));
                }
            }
            if (node->sequence.back()->kind == YamlNode::Kind::Scalar && idx < lines_.size() &&
                leading_spaces(lines_[idx]) > indent) {
                if (err)
                    *err = std::string(key_name) + "[" + std::to_string(node->sequence.size() - 1) +
                           "]: unexpected content after scalar sequence item";
                return node;
            }
        }
        return node;
    }

    YamlNodePtr parse_mapping(size_t& idx, int indent, std::string* err, bool root) {
        auto node = YamlNode::make_mapping();
        while (idx < lines_.size() && (!err || err->empty())) {
            if (is_blank(lines_[idx])) {
                ++idx;
                continue;
            }
            const int line_indent = leading_spaces(lines_[idx]);
            if (line_indent < indent)
                break;
            if (line_indent > indent) {
                // Orphan indentation — bail out; caller handles.
                if (err)
                    *err = "unexpected indentation";
                return node;
            }
            const std::string trimmed = strip(lines_[idx]);
            if (trimmed.starts_with("- ") || trimmed == "-")
                break;
            auto colon = mapping_colon(trimmed, err);
            if (colon == std::string::npos)
                break;
            std::string key = unquote(strip(trimmed.substr(0, colon)));
            // Quoted wrappers select the same graph as plain wrappers. For other keys
            // retain the plain-tag rule so e.g. 'operators' cannot mask a wrapper.
            if (root && node->document == YamlDocument::Unknown) {
                const auto tag = std::string_view(trimmed).substr(0, colon);
                const bool quoted_wrapper = (tag.starts_with('"') || tag.starts_with('\'')) &&
                                            (key == "rag" || key == "voice_agent");
                node->document = document_for_key(quoted_wrapper ? std::string_view(key) : tag);
            }
            std::string val = strip(trimmed.substr(colon + 1));
            ++idx;
            if (!val.empty()) {
                node->mapping.emplace_back(std::move(key), parse_value(val));
            } else {
                node->mapping.emplace_back(std::move(key), parse_key_child(idx, indent, err, key));
            }
        }
        return node;
    }
};

// ===========================================================================
// YAML → PROTO MAPPING
// ===========================================================================

static int to_int(const std::string& s, int fallback = 0) {
    try {
        return std::stoi(s);
    } catch (...) {
        return fallback;
    }
}
static float to_float(const std::string& s, float fallback = 0.0f) {
    try {
        return std::stof(s);
    } catch (...) {
        return fallback;
    }
}
static std::optional<bool> parse_bool(const std::string& s) {
    std::string lower;
    lower.reserve(s.size());
    for (unsigned char c : s)
        lower.push_back(static_cast<char>(std::tolower(c)));
    if (lower == "true" || lower == "yes" || lower == "1" || lower == "on")
        return true;
    if (lower == "false" || lower == "no" || lower == "0" || lower == "off")
        return false;
    return std::nullopt;
}

static std::optional<int32_t> parse_nonnegative_int(std::string_view text) {
    if (text.starts_with('+') && text.size() > 1 && text[1] != '-')
        text.remove_prefix(1);
    int32_t value = 0;
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end || value < 0)
        return std::nullopt;
    return value;
}

static std::optional<float> parse_temperature(const std::string& text) {
    // YAML uses a decimal point even when the host locale uses a comma.
    std::istringstream stream(text);
    stream.imbue(std::locale::classic());
    // Check the range before narrowing to the protobuf float.
    double value = 0;
    if (!(stream >> std::noskipws >> value) || !stream.eof() || !std::isfinite(value) ||
        value < 0 || value > 2)
        return std::nullopt;
    // Narrowing to float can round a nonzero temperature to zero and select greedy decoding.
    const auto temperature = static_cast<float>(value);
    if (temperature == 0 &&
        std::string_view(text).substr(0, text.find_first_of("eE")).find_first_of("123456789") !=
            std::string_view::npos)
        return std::nullopt;
    return temperature;
}

runanywhere::v1::DeviceAffinity parse_device(const std::string& s) {
    using runanywhere::v1::DeviceAffinity;
    std::string lower;
    for (unsigned char c : s)
        lower.push_back(static_cast<char>(std::tolower(c)));
    if (lower == "cpu")
        return DeviceAffinity::DEVICE_AFFINITY_CPU;
    if (lower == "gpu")
        return DeviceAffinity::DEVICE_AFFINITY_GPU;
    if (lower == "ane" || lower == "npu")
        return DeviceAffinity::DEVICE_AFFINITY_NPU;
    if (lower == "any")
        return DeviceAffinity::DEVICE_AFFINITY_ANY;
    return DeviceAffinity::DEVICE_AFFINITY_UNSPECIFIED;
}

runanywhere::v1::EdgePolicy parse_policy(const std::string& s) {
    using runanywhere::v1::EdgePolicy;
    if (s == "block")
        return EdgePolicy::EDGE_POLICY_BLOCK;
    if (s == "drop_oldest")
        return EdgePolicy::EDGE_POLICY_DROP_OLDEST;
    if (s == "drop_newest")
        return EdgePolicy::EDGE_POLICY_DROP_NEWEST;
    return EdgePolicy::EDGE_POLICY_UNSPECIFIED;
}

std::optional<uint32_t> parse_capacity(std::string_view text) {
    if (text.starts_with('+'))
        text.remove_prefix(1);
    uint32_t capacity = 0;
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, capacity);
    if (result.ec != std::errc{} || result.ptr != end || capacity > kMaxEdgeCapacity)
        return std::nullopt;
    return capacity;
}

bool validate_typed_fields(const YamlNode& item, const std::string& key, size_t index) {
    std::unordered_set<std::string_view> seen;
    for (const auto& [field, value] : item.mapping) {
        std::string error;
        const bool string_field =
            (key == "operators" && (field == "name" || field == "type" ||
                                    field == "pinned_engine" || field == "model_id")) ||
            (key == "edges" && (field == "from" || field == "to"));
        if (string_field && value->kind != YamlNode::Kind::Scalar) {
            error = " must be a scalar";
        } else if (key == "operators" && field == "device") {
            if (parse_device(value->scalar) == runanywhere::v1::DEVICE_AFFINITY_UNSPECIFIED)
                error = " must be cpu, gpu, ane, npu or any";
        } else if (key == "edges" && field == "policy") {
            if (parse_policy(value->scalar) == runanywhere::v1::EDGE_POLICY_UNSPECIFIED)
                error = " must be block, drop_oldest or drop_newest";
        } else if (key == "edges" && field == "capacity") {
            if (!parse_capacity(value->scalar))
                error = " must be an integer between 0 and " + std::to_string(kMaxEdgeCapacity);
        } else {
            continue;
        }
        if (!error.empty() || !seen.insert(field).second) {
            const auto path = key + "[" + std::to_string(index) + "]." + field;
            rac_error_set_details(
                (error.empty() ? "duplicate setting: " + path : path + error).c_str());
            return false;
        }
    }
    return true;
}

void populate_operator(const YamlNode& node, runanywhere::v1::OperatorSpec* op) {
    if (auto n = node.find("name"))
        op->set_name(n->scalar);
    if (auto n = node.find("type"))
        op->set_type(n->scalar);
    if (auto n = node.find("pinned_engine"))
        op->set_pinned_engine(n->scalar);
    if (auto n = node.find("model_id"))
        op->set_model_id(n->scalar);
    if (auto n = node.find("device"))
        op->set_device(parse_device(n->scalar));
    if (auto params = node.find("params")) {
        for (const auto& [k, v] : params->mapping)
            (*op->mutable_params())[k] = v->scalar;
    }
}

void populate_edge(const YamlNode& node, runanywhere::v1::EdgeSpec* edge) {
    if (auto n = node.find("from"))
        edge->set_from(n->scalar);
    if (auto n = node.find("to"))
        edge->set_to(n->scalar);
    if (auto n = node.find("capacity"))
        edge->set_capacity(parse_capacity(n->scalar).value());
    if (auto n = node.find("policy"))
        edge->set_policy(parse_policy(n->scalar));
}

bool parse_options(const YamlNode& node, runanywhere::v1::PipelineOptions* opts) {
    for (const auto& [key, value] : node.mapping) {
        const auto& text = value->scalar;
        if (key == "latency_budget_ms") {
            const auto budget = parse_nonnegative_int(text);
            if (!budget) {
                rac_error_set_details("options.latency_budget_ms must be a non-negative integer");
                return false;
            }
            opts->set_latency_budget_ms(*budget);
        } else if (key == "emit_metrics" || key == "strict_validation") {
            const auto flag = parse_bool(text);
            if (!flag) {
                rac_error_set_details(("options." + key + " must be a boolean").c_str());
                return false;
            }
            if (key == "emit_metrics")
                opts->set_emit_metrics(*flag);
            else
                opts->set_strict_validation(*flag);
        }
    }
    return true;
}

bool validate_settings(const YamlNode& settings, const std::string& path) {
    if (settings.kind == YamlNode::Kind::FlowCollection && settings.scalar == "{}")
        return true;
    if (settings.kind != YamlNode::Kind::Mapping) {
        rac_error_set_details((path + " must be a block mapping").c_str());
        return false;
    }
    std::unordered_set<std::string_view> seen;
    for (const auto& [key, value] : settings.mapping) {
        if (!seen.insert(key).second) {
            rac_error_set_details(("duplicate setting: " + path + "." + key).c_str());
            return false;
        }
        if (value->kind != YamlNode::Kind::Scalar) {
            rac_error_set_details((path + "." + key + " must be a scalar").c_str());
            return false;
        }
    }
    return true;
}

rac_result_t populate_pipeline(const YamlNode& root, runanywhere::v1::PipelineSpec* spec) {
    if (root.kind != YamlNode::Kind::Mapping) {
        rac_error_set_details("YAML root must be a mapping");
        return RAC_ERROR_INVALID_FORMAT;
    }
    // Validate all structured fields before writing any part of the pipeline.
    std::unordered_set<std::string_view> seen;
    runanywhere::v1::PipelineOptions options;
    for (const auto& [key, list] : root.mapping) {
        if (!seen.insert(key).second) {
            rac_error_set_details(("duplicate pipeline key: " + key).c_str());
            return RAC_ERROR_INVALID_FORMAT;
        }
        if (key == "name" && list->kind != YamlNode::Kind::Scalar) {
            rac_error_set_details("name must be a scalar");
            return RAC_ERROR_INVALID_FORMAT;
        }
        if (key == "options") {
            if (!validate_settings(*list, key) || !parse_options(*list, &options))
                return RAC_ERROR_INVALID_FORMAT;
            continue;
        }
        if (key != "operators" && key != "edges")
            continue;
        if (list->kind == YamlNode::Kind::FlowCollection && list->scalar == "[]")
            continue;
        if (list->kind != YamlNode::Kind::Sequence) {
            rac_error_set_details((key + " must be a block sequence of mappings").c_str());
            return RAC_ERROR_INVALID_FORMAT;
        }
        for (size_t i = 0; i < list->sequence.size(); ++i) {
            const auto& item = list->sequence[i];
            if (!item || item->kind != YamlNode::Kind::Mapping) {
                rac_error_set_details(
                    (key + "[" + std::to_string(i) + "] must be a mapping").c_str());
                return RAC_ERROR_INVALID_FORMAT;
            }
            if (!validate_typed_fields(*item, key, i))
                return RAC_ERROR_INVALID_FORMAT;
            if (key == "operators") {
                bool has_params = false;
                for (const auto& [field, value] : item->mapping) {
                    if (field != "params")
                        continue;
                    const std::string path = "operators[" + std::to_string(i) + "].params";
                    if (has_params) {
                        rac_error_set_details(("duplicate setting: " + path).c_str());
                        return RAC_ERROR_INVALID_FORMAT;
                    }
                    if (!validate_settings(*value, path))
                        return RAC_ERROR_INVALID_FORMAT;
                    has_params = true;
                }
            }
        }
    }
    if (auto n = root.find("name"))
        spec->set_name(n->scalar);
    if (auto operators = root.find("operators")) {
        for (const auto& item : operators->sequence)
            populate_operator(*item, spec->add_operators());
    }
    if (auto edges = root.find("edges")) {
        for (const auto& item : edges->sequence)
            populate_edge(*item, spec->add_edges());
    }
    if (seen.contains("options"))
        *spec->mutable_options() = std::move(options);
    return RAC_SUCCESS;
}

// ---------------------------------------------------------------------------
// Solution-specific populators. Each mirrors the fields declared in
// solutions.proto for the corresponding oneof arm.
// ---------------------------------------------------------------------------

runanywhere::v1::AudioSource parse_audio_source(const std::string& s) {
    using runanywhere::v1::AudioSource;
    if (s == "microphone" || s == "mic")
        return AudioSource::AUDIO_SOURCE_MICROPHONE;
    if (s == "file")
        return AudioSource::AUDIO_SOURCE_FILE;
    if (s == "callback")
        return AudioSource::AUDIO_SOURCE_CALLBACK;
    return AudioSource::AUDIO_SOURCE_UNSPECIFIED;
}

rac_result_t populate_voice_agent(const YamlNode& node, runanywhere::v1::SolutionConfig* out) {
    runanywhere::v1::VoiceAgentConfig cfg;
    std::unordered_set<std::string_view> seen;
    for (const auto& [key, value] : node.mapping) {
        const auto& text = value->scalar;
        auto invalid = [&](const char* reason) {
            rac_error_set_details(("voice_agent." + key + " " + reason).c_str());
            return RAC_ERROR_INVALID_FORMAT;
        };
        if (key == "sample_rate_hz" || key == "chunk_ms" || key == "barge_in_threshold_ms" ||
            key == "max_context_tokens") {
            const auto number = parse_nonnegative_int(text);
            if (!number)
                return invalid("must be a non-negative integer");
            if (key == "sample_rate_hz")
                cfg.set_sample_rate_hz(*number);
            else if (key == "chunk_ms")
                cfg.set_chunk_ms(*number);
            else if (key == "barge_in_threshold_ms")
                cfg.set_barge_in_threshold_ms(*number);
            else
                cfg.set_max_context_tokens(*number);
        } else if (key == "enable_barge_in" || key == "emit_partials" || key == "emit_thoughts") {
            const auto flag = parse_bool(text);
            if (!flag)
                return invalid("must be a boolean");
            if (key == "enable_barge_in")
                cfg.set_enable_barge_in(*flag);
            else if (key == "emit_partials")
                cfg.set_emit_partials(*flag);
            else
                cfg.mutable_generation()->mutable_reasoning()->set_include_in_output(*flag);
        } else if (key == "temperature") {
            const auto temperature = parse_temperature(text);
            if (!temperature)
                return invalid("must be a number between 0 and 2");
            cfg.mutable_generation()->set_temperature(*temperature);
        } else if (key == "audio_source") {
            const auto source = parse_audio_source(text);
            if (source == runanywhere::v1::AUDIO_SOURCE_UNSPECIFIED)
                return invalid("must be microphone, mic, file or callback");
            cfg.set_audio_source(source);
        } else {
            continue;
        }
        if (!seen.insert(key).second)
            return invalid("is duplicated");
    }

    if (auto n = node.find("llm_model_id"))
        cfg.set_llm_model_id(n->scalar);
    if (auto n = node.find("stt_model_id"))
        cfg.set_stt_model_id(n->scalar);
    if (auto n = node.find("tts_model_id"))
        cfg.set_tts_model_id(n->scalar);
    if (auto n = node.find("vad_model_id"))
        cfg.set_vad_model_id(n->scalar);
    if (auto n = node.find("audio_file_path"))
        cfg.set_audio_file_path(n->scalar);
    if (auto n = node.find("system_prompt"))
        cfg.mutable_generation()->set_system_prompt(n->scalar);
    *out->mutable_voice_agent() = std::move(cfg);
    return RAC_SUCCESS;
}

// Maps the YAML token to its enum. An unrecognised token is an error, not UNSPECIFIED: a typo
// like `usearchh` would otherwise look exactly like the key being absent.
bool parse_vector_store(const std::string& s, runanywhere::v1::VectorStore* out) {
    using runanywhere::v1::VectorStore;
    if (s == "usearch") {
        *out = VectorStore::VECTOR_STORE_USEARCH;
        return true;
    }
    if (s == "pgvector") {
        *out = VectorStore::VECTOR_STORE_PGVECTOR;
        return true;
    }
    return false;
}

// Strict numeric parse for the retrieval tuning keys: the whole scalar must be a finite
// number in the classic "C" locale. to_float()/to_int() fall back to 0 on garbage, which
// would now be forwarded as an explicit 0 (and bm25_b = 0 is a legal value).
bool parse_tuning_float(const std::string& s, float* out) {
    std::istringstream stream(s);
    stream.imbue(std::locale::classic());
    float value = 0.0f;
    if (!(stream >> value) || stream.peek() != std::char_traits<char>::eof() ||
        !std::isfinite(value)) {
        return false;
    }
    *out = value;
    return true;
}

bool parse_tuning_int(const std::string& s, int32_t* out) {
    std::istringstream stream(s);
    stream.imbue(std::locale::classic());
    int32_t value = 0;
    if (!(stream >> value) || stream.peek() != std::char_traits<char>::eof()) {
        return false;
    }
    *out = value;
    return true;
}

rac_result_t reject_tuning_value(const char* key, const std::string& scalar) {
    rac_error_set_details(
        ("rag." + std::string(key) + " must be a number, got '" + scalar + "'").c_str());
    return RAC_ERROR_INVALID_FORMAT;
}

rac_result_t populate_rag(const YamlNode& node, runanywhere::v1::RAGConfig* cfg) {
    if (auto n = node.find("embed_model_id"))
        cfg->set_embed_model_id(n->scalar);
    if (auto n = node.find("rerank_model_id"))
        cfg->set_rerank_model_id(n->scalar);
    if (auto n = node.find("llm_model_id"))
        cfg->set_llm_model_id(n->scalar);
    if (auto n = node.find("vector_store")) {
        runanywhere::v1::VectorStore store = runanywhere::v1::VECTOR_STORE_UNSPECIFIED;
        if (!parse_vector_store(n->scalar, &store)) {
            rac_error_set_details(("rag.vector_store must be one of: usearch, pgvector, got '" +
                                   n->scalar + "'")
                                      .c_str());
            return RAC_ERROR_INVALID_FORMAT;
        }
        cfg->set_vector_store(store);
    }
    if (auto n = node.find("vector_store_path"))
        cfg->set_vector_store_path(n->scalar);
    if (auto n = node.find("retrieve_k"))
        cfg->set_retrieve_k(to_int(n->scalar));
    if (auto n = node.find("rerank_top"))
        cfg->set_rerank_top(to_int(n->scalar));
    if (auto n = node.find("bm25_k1")) {
        float value = 0.0f;
        if (!parse_tuning_float(n->scalar, &value))
            return reject_tuning_value("bm25_k1", n->scalar);
        cfg->set_bm25_k1(value);
    }
    if (auto n = node.find("bm25_b")) {
        float value = 0.0f;
        if (!parse_tuning_float(n->scalar, &value))
            return reject_tuning_value("bm25_b", n->scalar);
        cfg->set_bm25_b(value);
    }
    if (auto n = node.find("rrf_k")) {
        int32_t value = 0;
        if (!parse_tuning_int(n->scalar, &value))
            return reject_tuning_value("rrf_k", n->scalar);
        cfg->set_rrf_k(value);
    }
    if (auto n = node.find("prompt_template"))
        cfg->set_prompt_template(n->scalar);
    return RAC_SUCCESS;
}

rac_result_t populate_solution(const YamlNode& root, runanywhere::v1::SolutionConfig* cfg) {
    if (root.kind != YamlNode::Kind::Mapping) {
        rac_error_set_details("YAML root must be a mapping");
        return RAC_ERROR_INVALID_FORMAT;
    }
    if (auto n = root.find("voice_agent"); n && n->kind == YamlNode::Kind::Mapping) {
        return populate_voice_agent(*n, cfg);
    }
    if (auto n = root.find("rag"); n && n->kind == YamlNode::Kind::Mapping) {
        return populate_rag(*n, cfg->mutable_rag());
    }
    // As before, unsupported siblings do not invalidate a supported mapping.
    for (const auto* key : {"agent_loop", "time_series"}) {
        if (root.find(key)) {
            rac_error_set_details((std::string("Unsupported SolutionConfig YAML key: ") + key +
                                   "; expected voice_agent or rag")
                                      .c_str());
            return RAC_ERROR_INVALID_FORMAT;
        }
    }
    rac_error_set_details("SolutionConfig YAML must declare one of: voice_agent, rag");
    return RAC_ERROR_INVALID_FORMAT;
}

YamlNodePtr parse_yaml(const std::string& yaml) {
    YamlParser parser(yaml);
    std::string err;
    auto root = parser.parse(&err);
    if (!err.empty()) {
        rac_error_set_details(("YAML parse error: " + err).c_str());
        return nullptr;
    }
    if (!root) {
        rac_error_set_details("YAML parse produced null root");
        return nullptr;
    }
    return root;
}

}  // namespace

rac_result_t load_yaml_config(const std::string& yaml, YamlConfig& config) {
    auto root = parse_yaml(yaml);
    if (!root)
        return RAC_ERROR_INVALID_FORMAT;

    // With no plain tag, accept decoded pipeline keys unless a wrapper is present.
    auto document = root->document;
    if (document == YamlDocument::Unknown) {
        for (const auto& entry : root->mapping) {
            const auto kind = document_for_key(entry.first);
            if (kind != YamlDocument::Unknown)
                document = kind;
            if (document == YamlDocument::Solution)
                break;
        }
    }
    if (document == YamlDocument::Pipeline) {
        return populate_pipeline(*root, &config.emplace<runanywhere::v1::PipelineSpec>());
    }
    return populate_solution(*root, &config.emplace<runanywhere::v1::SolutionConfig>());
}

// ===========================================================================
// PUBLIC API
// ===========================================================================

rac_result_t load_pipeline_from_proto_bytes(const void* data, size_t len,
                                            runanywhere::v1::PipelineSpec* out_spec) {
    if (!out_spec)
        return RAC_ERROR_INVALID_ARGUMENT;
    if (!data && len > 0)
        return RAC_ERROR_INVALID_ARGUMENT;
    out_spec->Clear();
    if (!out_spec->ParseFromArray(data, static_cast<int>(len))) {
        rac_error_set_details("failed to decode PipelineSpec proto bytes");
        return RAC_ERROR_DECODING_ERROR;
    }
    return RAC_SUCCESS;
}

rac_result_t load_solution_from_proto_bytes(const void* data, size_t len,
                                            runanywhere::v1::SolutionConfig* out_config) {
    if (!out_config)
        return RAC_ERROR_INVALID_ARGUMENT;
    if (!data && len > 0)
        return RAC_ERROR_INVALID_ARGUMENT;
    out_config->Clear();
    if (!out_config->ParseFromArray(data, static_cast<int>(len))) {
        rac_error_set_details("failed to decode SolutionConfig proto bytes");
        return RAC_ERROR_DECODING_ERROR;
    }
    return RAC_SUCCESS;
}

rac_result_t load_pipeline_from_yaml(const std::string& yaml,
                                     runanywhere::v1::PipelineSpec* out_spec) {
    if (!out_spec)
        return RAC_ERROR_INVALID_ARGUMENT;
    out_spec->Clear();
    auto root = parse_yaml(yaml);
    return root ? populate_pipeline(*root, out_spec) : RAC_ERROR_INVALID_FORMAT;
}

rac_result_t load_solution_from_yaml(const std::string& yaml,
                                     runanywhere::v1::SolutionConfig* out_config) {
    if (!out_config)
        return RAC_ERROR_INVALID_ARGUMENT;
    out_config->Clear();
    auto root = parse_yaml(yaml);
    return root ? populate_solution(*root, out_config) : RAC_ERROR_INVALID_FORMAT;
}

}  // namespace rac::solutions

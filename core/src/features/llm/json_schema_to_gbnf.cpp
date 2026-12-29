/**
 * @file json_schema_to_gbnf.cpp
 * @brief JSON Schema → GBNF compiler (commons-owned).
 *
 * Port of bindings/python/runanywhere/grammar.py /
 * bindings/electron/src/grammar.ts so platform SDKs pass schema and
 * commons constrains decoding. Deterministic output matching those ports.
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "features/llm/json_schema_to_gbnf_internal.h"

namespace rac::llm {
namespace {

using nlohmann::json;

const char* kPrimitiveWs = "ws ::= [ \\t\\n]*";
// Strict JSON string: no raw control characters, and \uXXXX escapes where a surrogate only appears
// as a high/low pair, since the JSON parser rejects a lone one.
const char* kPrimitiveString =
    "string ::= \"\\\"\" ( [^\"\\\\\\x00-\\x1f] | \"\\\\\" ( [\"\\\\/bfnrt] | \"u\" ( "
    "( [0-9a-cA-CefEF] [0-9a-fA-F] | [dD] [0-7] ) [0-9a-fA-F] [0-9a-fA-F] | "
    "[dD] [89abAB] [0-9a-fA-F] [0-9a-fA-F] \"\\\\u\" [dD] [c-fC-F] [0-9a-fA-F] [0-9a-fA-F] "
    ") ) )* \"\\\"\"";
const char* kPrimitiveInteger = "integer ::= \"-\"? ( \"0\" | [1-9] [0-9]* )";
const char* kPrimitiveNumber =
    "number ::= \"-\"? ( \"0\" | [1-9] [0-9]* ) ( \".\" [0-9]+ )? ( [eE] [-+]? [0-9]+ )?";
const char* kPrimitiveBoolean = "boolean ::= \"true\" | \"false\"";

std::string lit(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

// Match JS JSON.stringify for scalar const/enum values: integer-valued floats
// render without ".0", and non-ASCII is not escaped.
std::string json_stringify_scalar(const json& v) {
    if (v.is_number_float()) {
        const double d = v.get<double>();
        if (std::isfinite(d) && std::floor(d) == d) {
            return json(static_cast<std::int64_t>(d)).dump();
        }
    }
    return v.dump(-1, ' ', false, json::error_handler_t::replace);
}

struct Builder {
    std::vector<std::string> rules;
    // Insertion-ordered membership (mirrors JS Set / Python dict).
    std::map<std::string, int> used_order;
    int used_seq = 0;
    int counter = 0;
    int array_item_rules = 0;
    std::string error;

    void mark_used(const char* name) {
        if (used_order.find(name) == used_order.end()) {
            used_order.emplace(name, used_seq++);
        }
    }

    std::string build(const json& s) {
        if (!s.is_object()) {
            mark_used("string");
            return "string";
        }
        if (s.contains("anyOf") && s["anyOf"].is_array() && !s["anyOf"].empty()) {
            const std::string name = "any" + std::to_string(counter++);
            std::ostringstream rhs;
            bool first = true;
            for (const auto& sub : s["anyOf"]) {
                if (!first) {
                    rhs << " | ";
                }
                first = false;
                rhs << build(sub);
                if (!error.empty()) {
                    return {};
                }
            }
            rules.push_back(name + " ::= " + rhs.str());
            return name;
        }
        if (s.contains("const")) {
            const std::string name = "const" + std::to_string(counter++);
            rules.push_back(name + " ::= " + lit(json_stringify_scalar(s["const"])));
            return name;
        }
        if (s.contains("enum") && s["enum"].is_array() && !s["enum"].empty()) {
            const std::string name = "enum" + std::to_string(counter++);
            std::ostringstream rhs;
            bool first = true;
            for (const auto& v : s["enum"]) {
                if (!first) {
                    rhs << " | ";
                }
                first = false;
                rhs << lit(json_stringify_scalar(v));
            }
            rules.push_back(name + " ::= " + rhs.str());
            return name;
        }

        const std::string type = s.value("type", "");
        if (type == "object") {
            json props = json::object();
            if (s.contains("properties") && s["properties"].is_object()) {
                props = s["properties"];
            }
            const std::string name = "obj" + std::to_string(counter++);
            mark_used("ws");
            if (props.empty()) {
                rules.push_back(name + " ::= \"{\" ws \"}\"");
                return name;
            }
            std::ostringstream parts;
            bool first = true;
            for (auto it = props.begin(); it != props.end(); ++it) {
                if (!first) {
                    parts << " ws \",\" ws ";
                }
                first = false;
                // The key as JSON text, so a quote, backslash or control character is escaped.
                parts << lit(json_stringify_scalar(it.key())) << " ws \":\" ws "
                      << build(it.value());
                if (!error.empty()) {
                    return {};
                }
            }
            rules.push_back(name + " ::= \"{\" ws " + parts.str() + " ws \"}\"");
            return name;
        }

        if (type == "array") {
            int max_items = -1;
            if (s.contains("maxItems") && s["maxItems"].is_number()) {
                const double floored = std::floor(s["maxItems"].get<double>());
                if (!std::isfinite(floored) ||
                    floored < static_cast<double>(std::numeric_limits<int>::min())) {
                    error = "maxItems " + s["maxItems"].dump() +
                            " is out of the supported int range";
                    return {};
                }
                if (floored > kMaxArrayItemRules) {
                    error = "maxItems " + s["maxItems"].dump() +
                            " exceeds the supported maximum of " +
                            std::to_string(kMaxArrayItemRules);
                    return {};
                }
                max_items = static_cast<int>(floored);
                if (max_items > 0) {
                    if (array_item_rules + max_items > kMaxArrayItemRules) {
                        error = "maxItems values across arrays exceed the supported maximum of " +
                                std::to_string(kMaxArrayItemRules);
                        return {};
                    }
                    array_item_rules += max_items;
                }
            }

            std::string item = "string";
            if (s.contains("items")) {
                item = build(s["items"]);
                if (!error.empty()) {
                    return {};
                }
            } else {
                mark_used("string");
            }
            const std::string name = "arr" + std::to_string(counter++);
            mark_used("ws");

            if (max_items < 0) {
                rules.push_back(name + " ::= \"[\" ws ( " + item + " ( ws \",\" ws " + item +
                                " )* )? ws \"]\"");
            } else if (max_items <= 0) {
                rules.push_back(name + " ::= \"[\" ws \"]\"");
            } else {
                std::string prev;
                for (int k = 1; k <= max_items; ++k) {
                    const std::string tn = name + "t" + std::to_string(k);
                    if (k == 1) {
                        rules.push_back(tn + " ::= " + item);
                    } else {
                        rules.push_back(tn + " ::= " + item + " ( ws \",\" ws " + prev + " )?");
                    }
                    prev = tn;
                }
                rules.push_back(name + " ::= \"[\" ws ( " + prev + " )? ws \"]\"");
            }
            return name;
        }

        if (type == "integer") {
            mark_used("integer");
            return "integer";
        }
        if (type == "number") {
            mark_used("number");
            return "number";
        }
        if (type == "boolean") {
            mark_used("boolean");
            return "boolean";
        }
        if (type == "null") {
            return "\"null\"";
        }
        mark_used("string");
        return "string";
    }

    std::string finish(const std::string& root) {
        std::ostringstream out;
        out << "root ::= " << root;
        for (const auto& rule : rules) {
            out << '\n' << rule;
        }
        std::vector<std::pair<int, std::string>> ordered;
        ordered.reserve(used_order.size());
        for (const auto& kv : used_order) {
            ordered.emplace_back(kv.second, kv.first);
        }
        std::sort(ordered.begin(), ordered.end());
        for (const auto& kv : ordered) {
            out << '\n';
            if (kv.second == "ws") {
                out << kPrimitiveWs;
            } else if (kv.second == "string") {
                out << kPrimitiveString;
            } else if (kv.second == "integer") {
                out << kPrimitiveInteger;
            } else if (kv.second == "number") {
                out << kPrimitiveNumber;
            } else if (kv.second == "boolean") {
                out << kPrimitiveBoolean;
            }
        }
        return out.str();
    }
};

}  // namespace

bool json_schema_to_gbnf(const std::string& schema_json, std::string* out_grammar,
                         std::string* out_error) {
    if (!out_grammar) {
        if (out_error) {
            *out_error = "out_grammar is null";
        }
        return false;
    }
    json schema = json::parse(schema_json, nullptr, false);
    if (schema.is_discarded()) {
        if (out_error) {
            *out_error = "schema is not valid JSON";
        }
        return false;
    }
    try {
        Builder b;
        const std::string root = b.build(schema);
        if (!b.error.empty()) {
            if (out_error) {
                *out_error = b.error;
            }
            return false;
        }
        *out_grammar = b.finish(root);
        return true;
    } catch (const json::type_error& error) {
        if (out_error) {
            *out_error = std::string("unsupported schema value type: ") + error.what();
        }
        return false;
    }
}

std::string structured_output_repair_prompt(const std::string& original_prompt,
                                            const std::string& invalid_output,
                                            const std::string& schema_json) {
    return original_prompt +
           "\n\nYour previous answer did not match the required JSON schema. "
           "Reply again with ONLY JSON that satisfies this schema.\n\nSchema: " +
           schema_json + "\nPrevious invalid answer: " + invalid_output;
}

}  // namespace rac::llm

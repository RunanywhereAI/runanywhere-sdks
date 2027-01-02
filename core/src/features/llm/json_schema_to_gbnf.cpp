/**
 * @file json_schema_to_gbnf.cpp
 * @brief JSON Schema → GBNF compiler (commons-owned).
 *
 * Platform SDKs pass a schema and commons constrains decoding. Output is
 * deterministic for a given schema. The supported subset is documented in
 * json_schema_to_gbnf_internal.h.
 */

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "features/llm/json_schema_to_gbnf_internal.h"

namespace rac::llm {
namespace {

using nlohmann::json;

const char* kPrimitiveWs = "ws ::= [ \\t\\n]*";
// JSON forbids raw control characters in strings, and allows four-digit unicode escapes.
const char* kPrimitiveString =
    "string ::= \"\\\"\" ( [^\"\\\\\\x00-\\x1F] | \"\\\\\" ( [\"\\\\/bfnrt] | \"u\" [0-9a-fA-F] "
    "[0-9a-fA-F] [0-9a-fA-F] [0-9a-fA-F] ) )* \"\\\"\"";
const char* kPrimitiveInteger = "integer ::= \"-\"? ( \"0\" | [1-9] [0-9]* )";
const char* kPrimitiveNumber =
    "number ::= \"-\"? ( \"0\" | [1-9] [0-9]* ) ( \".\" [0-9]+ )? ( [eE] [-+]? [0-9]+ )?";
const char* kPrimitiveBoolean = "boolean ::= \"true\" | \"false\"";
// Any JSON value, for `{}`, `true` and arrays without `items`.
const char* kPrimitiveValue =
    "jvalue ::= jobject | jarray | string | number | boolean | \"null\"\n"
    "jobject ::= \"{\" ws ( string ws \":\" ws jvalue ( ws \",\" ws string ws \":\" ws jvalue )* "
    ")? "
    "ws \"}\"\n"
    "jarray ::= \"[\" ws ( jvalue ( ws \",\" ws jvalue )* )? ws \"]\"";

// Bounds recursion through nested schemas, which a reference memo cannot.
constexpr int kMaxSchemaDepth = 128;
// Bounds grammar size when references with sibling constraints are expanded
// in place rather than shared.
constexpr size_t kMaxGrammarRules = 4096;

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

// Keywords that describe a schema without constraining its values.
bool is_annotation_key(const std::string& key) {
    static const std::set<std::string> kAnnotations = {
        "$schema",     "$id",      "$comment", "$defs",      "definitions", "title",
        "description", "examples", "default",  "deprecated", "readOnly",    "writeOnly"};
    return kAnnotations.count(key) != 0;
}

// Keywords that change the grammar. Everything else only narrows values,
// which the grammar leaves to the validator.
bool is_grammar_key(const std::string& key) {
    static const std::set<std::string> kGrammarKeys = {"$ref",  "allOf",   "anyOf", "oneOf",
                                                       "const", "enum",    "type",  "properties",
                                                       "items", "maxItems"};
    return kGrammarKeys.count(key) != 0;
}

bool has_grammar_keys_besides(const json& s, const char* keyword) {
    for (auto it = s.begin(); it != s.end(); ++it) {
        if (it.key() != keyword && is_grammar_key(it.key())) {
            return true;
        }
    }
    return false;
}

// RFC 6901 section 6: a JSON pointer in a URI fragment is percent-encoded.
bool percent_decode(const std::string& text, std::string* out) {
    out->clear();
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%') {
            out->push_back(text[i]);
            continue;
        }
        if (i + 2 >= text.size() || !std::isxdigit(static_cast<unsigned char>(text[i + 1])) ||
            !std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
            return false;
        }
        out->push_back(static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16)));
        i += 2;
    }
    return true;
}

bool has_constraints_besides(const json& s, const char* keyword) {
    for (auto it = s.begin(); it != s.end(); ++it) {
        if (it.key() != keyword && !is_annotation_key(it.key())) {
            return true;
        }
    }
    return false;
}

// Local references only: "#" or a "#/..." JSON pointer into `document`.
const json* resolve_local_ref(const json& document, const json& ref, std::string* error) {
    if (!ref.is_string()) {
        *error = "$ref must be a string, got " + ref.dump();
        return nullptr;
    }
    const auto& text = ref.get_ref<const std::string&>();
    if (text != "#" && text.compare(0, 2, "#/") != 0) {
        *error = "$ref \"" + text + "\" is not a local reference";
        return nullptr;
    }
    std::string pointer;
    if (!percent_decode(text.substr(1), &pointer)) {
        *error = "$ref \"" + text + "\" has an invalid percent escape";
        return nullptr;
    }
    try {
        return &document.at(json::json_pointer(pointer));
    } catch (const json::exception&) {
        *error = "$ref \"" + text + "\" does not resolve to a schema in this document";
        return nullptr;
    }
}

bool is_known_type(const std::string& type) {
    return type == "object" || type == "array" || type == "string" || type == "integer" ||
           type == "number" || type == "boolean" || type == "null";
}

bool matches_type(const json& v, const std::string& type) {
    if (type == "integer") {
        if (v.is_number_integer()) {
            return true;
        }
        if (!v.is_number_float()) {
            return false;
        }
        const double d = v.get<double>();
        return std::isfinite(d) && std::floor(d) == d;
    }
    return (type == "string" && v.is_string()) || (type == "number" && v.is_number()) ||
           (type == "boolean" && v.is_boolean()) || (type == "null" && v.is_null()) ||
           (type == "object" && v.is_object()) || (type == "array" && v.is_array());
}

struct DepthGuard {
    explicit DepthGuard(int& depth) : depth_(depth) { ++depth_; }
    ~DepthGuard() { --depth_; }
    DepthGuard(const DepthGuard&) = delete;
    DepthGuard& operator=(const DepthGuard&) = delete;

   private:
    int& depth_;
};

struct Builder {
    explicit Builder(const json& doc) : document(doc) {}

    const json& document;
    std::vector<std::string> rules;
    // Insertion-ordered membership (mirrors JS Set / Python dict).
    std::map<std::string, int> used_order;
    int used_seq = 0;
    int counter = 0;
    int array_item_rules = 0;
    int depth = 0;
    std::string error;
    // Set with `error` when the failing schema admits no value at all (as
    // opposed to one the compiler cannot express), so an anyOf/oneOf branch
    // that fails this way can be dropped like a `false` branch.
    bool unsatisfiable = false;
    // Parallel to `rules`, and the reference targets in memo order, so a
    // dropped branch can take back the rules it added.
    std::vector<std::string> rule_names;
    std::vector<const json*> ref_log;
    // One rule per reference target, so repeated and recursive references
    // stay linear in size and recursion becomes a recursive rule.
    std::map<const json*, std::string> ref_rules;
    // Per generated rule: the symbols each alternative requires, and the
    // symbols that can come first (before any input is consumed). Symbols
    // that are not generated rules (primitives, literals) always terminate.
    std::map<std::string, std::vector<std::vector<std::string>>> rule_alternatives;
    std::map<std::string, std::vector<std::string>> rule_first;

    struct Checkpoint {
        size_t rules;
        size_t refs;
        int array_item_rules;
    };

    Checkpoint checkpoint() const { return {rules.size(), ref_log.size(), array_item_rules}; }

    void rollback(const Checkpoint& c) {
        for (size_t i = c.rules; i < rule_names.size(); ++i) {
            rule_alternatives.erase(rule_names[i]);
            rule_first.erase(rule_names[i]);
        }
        rules.resize(c.rules);
        rule_names.resize(c.rules);
        for (size_t i = c.refs; i < ref_log.size(); ++i) {
            ref_rules.erase(ref_log[i]);
        }
        ref_log.resize(c.refs);
        array_item_rules = c.array_item_rules;
        error.clear();
        unsatisfiable = false;
    }

    void fail_unsatisfiable(std::string reason) {
        error = std::move(reason);
        unsatisfiable = true;
    }

    void mark_used(const char* name) {
        if (used_order.find(name) == used_order.end()) {
            used_order.emplace(name, used_seq++);
        }
    }

    std::string use_value() {
        mark_used("value");
        mark_used("ws");
        mark_used("string");
        mark_used("number");
        mark_used("boolean");
        return "jvalue";
    }

    void add_rule(const std::string& name, const std::string& rhs,
                  std::vector<std::vector<std::string>> alternatives,
                  std::vector<std::string> first = {}) {
        if (rules.size() >= kMaxGrammarRules) {
            error = "schema needs more than " + std::to_string(kMaxGrammarRules) + " grammar rules";
            return;
        }
        rules.push_back(name + " ::= " + rhs);
        rule_names.push_back(name);
        rule_alternatives[name] = std::move(alternatives);
        rule_first[name] = std::move(first);
    }

    std::string build(const json& s) {
        const DepthGuard guard(depth);
        if (depth > kMaxSchemaDepth) {
            error =
                "schema nesting exceeds the supported depth of " + std::to_string(kMaxSchemaDepth);
            return {};
        }
        if (s.is_boolean()) {
            if (s.get<bool>()) {
                return use_value();
            }
            fail_unsatisfiable("the false schema admits no value");
            return {};
        }
        if (!s.is_object()) {
            error = "schema must be an object or a boolean, got " + s.dump();
            return {};
        }
        if (s.contains("$ref")) {
            // Sibling constraints narrow the referenced schema (draft 2019-09+).
            // Siblings the grammar ignores keep the shared, memoized rule.
            return has_grammar_keys_besides(s, "$ref") ? build_all_of(s) : build_ref(s["$ref"]);
        }
        if (s.contains("allOf")) {
            return build_all_of(s);
        }
        // A grammar cannot require exactly one match, so oneOf compiles to the
        // same alternation as anyOf and the validator checks exclusivity.
        for (const char* key : {"anyOf", "oneOf"}) {
            if (!s.contains(key)) {
                continue;
            }
            const json& branches = s[key];
            if (!branches.is_array() || branches.empty()) {
                error = std::string(key) + " requires a nonempty array";
                return {};
            }
            const char* prefix = key[0] == 'a' ? "any" : "one";
            if (!has_grammar_keys_besides(s, key)) {
                return build_alternatives(prefix, branches, nullptr);
            }
            // Siblings that shape the value (type, properties, the other
            // composition keyword, ...) apply to every branch.
            json rest = s;
            rest.erase(key);
            return build_alternatives(prefix, branches, &rest);
        }
        if (s.contains("const") || s.contains("enum")) {
            return build_values(s);
        }

        std::string type;
        const bool has_type = s.contains("type");
        if (has_type) {
            // A non-string type (e.g. ["string","null"]) throws json::type_error,
            // reported by json_schema_to_gbnf with its existing message.
            type = s["type"].get<std::string>();
        } else if (s.contains("properties")) {
            type = "object";
        } else if (s.contains("items")) {
            type = "array";
        }

        if (type == "object") {
            return build_object(s);
        }
        if (type == "array") {
            return build_array(s);
        }
        if (type == "string") {
            mark_used("string");
            return "string";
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
        if (type.empty() && !has_type) {
            // No shape keyword: any JSON value. Value-only keywords such as
            // pattern or minimum are left to the validator.
            return use_value();
        }
        error = "unsupported type \"" + type + "\"";
        return {};
    }

    std::string build_object(const json& s) {
        json props = json::object();
        if (s.contains("properties") && s["properties"].is_object()) {
            props = s["properties"];
        }
        const std::string name = "obj" + std::to_string(counter++);
        mark_used("ws");
        if (props.empty()) {
            add_rule(name, "\"{\" ws \"}\"", {{}});
            return name;
        }
        std::ostringstream parts;
        std::vector<std::string> required;
        bool first = true;
        for (auto it = props.begin(); it != props.end(); ++it) {
            if (!first) {
                parts << " ws \",\" ws ";
            }
            first = false;
            const std::string value = build(it.value());
            if (!error.empty()) {
                return {};
            }
            parts << lit(std::string("\"") + it.key() + "\"") << " ws \":\" ws " << value;
            required.push_back(value);
        }
        add_rule(name, "\"{\" ws " + parts.str() + " ws \"}\"", {std::move(required)});
        return name;
    }

    std::string build_array(const json& s) {
        int max_items = -1;
        if (s.contains("maxItems") && s["maxItems"].is_number()) {
            const double floored = std::floor(s["maxItems"].get<double>());
            if (!std::isfinite(floored) ||
                floored < static_cast<double>(std::numeric_limits<int>::min())) {
                error = "maxItems " + s["maxItems"].dump() + " is out of the supported int range";
                return {};
            }
            if (floored > kMaxArrayItemRules) {
                error = "maxItems " + s["maxItems"].dump() + " exceeds the supported maximum of " +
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

        std::string item;
        if (s.contains("items")) {
            item = build(s["items"]);
            if (!error.empty()) {
                return {};
            }
        } else {
            item = use_value();
        }
        const std::string name = "arr" + std::to_string(counter++);
        mark_used("ws");

        // Items are optional in every form below, so an array always terminates.
        if (max_items < 0) {
            add_rule(name, "\"[\" ws ( " + item + " ( ws \",\" ws " + item + " )* )? ws \"]\"",
                     {{}});
        } else if (max_items <= 0) {
            add_rule(name, "\"[\" ws \"]\"", {{}});
        } else {
            std::string prev;
            for (int k = 1; k <= max_items; ++k) {
                const std::string tn = name + "t" + std::to_string(k);
                if (k == 1) {
                    add_rule(tn, item, {{item}}, {item});
                } else {
                    add_rule(tn, item + " ( ws \",\" ws " + prev + " )?", {{item}}, {item});
                }
                prev = tn;
            }
            add_rule(name, "\"[\" ws ( " + prev + " )? ws \"]\"", {{}});
        }
        return name;
    }

    // const and enum, narrowed by each other and by a sibling type.
    std::string build_values(const json& s) {
        std::vector<json> values;
        if (s.contains("const")) {
            values.push_back(s["const"]);
        }
        if (s.contains("enum")) {
            const json& options = s["enum"];
            if (!options.is_array()) {
                error = "enum must be an array";
                return {};
            }
            if (values.empty()) {
                values.assign(options.begin(), options.end());
            } else if (std::find(options.begin(), options.end(), values.front()) == options.end()) {
                values.clear();
            }
        }
        if (s.contains("type") && s["type"].is_string()) {
            const std::string type = s["type"].get<std::string>();
            if (!is_known_type(type)) {
                error = "unsupported type \"" + type + "\"";
                return {};
            }
            values.erase(std::remove_if(values.begin(), values.end(),
                                        [&](const json& v) { return !matches_type(v, type); }),
                         values.end());
        }
        if (values.empty()) {
            fail_unsatisfiable("no value satisfies the schema's const, enum and type together");
            return {};
        }
        const std::string name =
            (s.contains("const") ? "const" : "enum") + std::to_string(counter++);
        std::ostringstream rhs;
        for (size_t i = 0; i < values.size(); ++i) {
            rhs << (i == 0 ? "" : " | ") << lit(json_stringify_scalar(values[i]));
        }
        add_rule(name, rhs.str(), {{}});
        return name;
    }

    // One alternative per branch. With `rest`, each branch is compiled as
    // allOf [rest, branch]. Branches that admit no value are dropped.
    std::string build_alternatives(const char* prefix, const json& branches, const json* rest) {
        const std::string name = prefix + std::to_string(counter++);
        std::ostringstream rhs;
        std::vector<std::vector<std::string>> alternatives;
        std::vector<std::string> first_symbols;
        bool first = true;
        for (const auto& sub : branches) {
            if (sub.is_boolean() && !sub.get<bool>()) {
                continue;  // A false branch never matches; it adds no alternative.
            }
            const Checkpoint before = checkpoint();
            const std::string branch =
                rest ? build(json{{"allOf", json::array({*rest, sub})}}) : build(sub);
            if (!error.empty()) {
                if (!unsatisfiable) {
                    return {};
                }
                rollback(before);
                continue;
            }
            if (!first) {
                rhs << " | ";
            }
            first = false;
            rhs << branch;
            alternatives.push_back({branch});
            first_symbols.push_back(branch);
        }
        if (alternatives.empty()) {
            unsatisfiable = true;
            error = std::string(prefix == std::string("one") ? "oneOf" : "anyOf") +
                    " has no branch that admits a value";
            return {};
        }
        add_rule(name, rhs.str(), std::move(alternatives), std::move(first_symbols));
        return name;
    }

    const json* resolve_ref(const json& ref) { return resolve_local_ref(document, ref, &error); }

    std::string build_ref(const json& ref) {
        const json* target = resolve_ref(ref);
        if (!target) {
            return {};
        }
        const auto known = ref_rules.find(target);
        if (known != ref_rules.end()) {
            return known->second;
        }
        const std::string name = "ref" + std::to_string(counter++);
        ref_rules.emplace(target, name);
        ref_log.push_back(target);
        const std::string body = build(*target);
        if (!error.empty()) {
            return {};
        }
        add_rule(name, body, {{body}}, {body});
        return name;
    }

    // Flatten allOf branches and references into the schemas they combine.
    // A target already collected adds nothing (A and A is A), which keeps
    // repeated references linear instead of exponential.
    bool collect_all_of(const json& s, std::vector<json>* parts,
                        std::vector<const json*>* active_refs, std::set<const json*>* done_refs) {
        const DepthGuard guard(depth);
        if (depth > kMaxSchemaDepth) {
            error =
                "schema nesting exceeds the supported depth of " + std::to_string(kMaxSchemaDepth);
            return false;
        }
        if (s.is_boolean()) {
            if (s.get<bool>()) {
                return true;
            }
            fail_unsatisfiable("the false schema admits no value");
            return false;
        }
        if (!s.is_object()) {
            error = "schema must be an object or a boolean, got " + s.dump();
            return false;
        }
        json rest = s;
        if (s.contains("$ref")) {
            const json* target = resolve_ref(s["$ref"]);
            if (!target) {
                return false;
            }
            if (std::find(active_refs->begin(), active_refs->end(), target) != active_refs->end()) {
                error = "allOf reference cycle through \"" + s["$ref"].get<std::string>() + "\"";
                return false;
            }
            if (done_refs->count(target) == 0) {
                active_refs->push_back(target);
                const bool ok = collect_all_of(*target, parts, active_refs, done_refs);
                active_refs->pop_back();
                if (!ok) {
                    return false;
                }
                done_refs->insert(target);
            }
            rest.erase("$ref");
        }
        if (s.contains("allOf")) {
            if (!s["allOf"].is_array() || s["allOf"].empty()) {
                error = "allOf requires a nonempty array";
                return false;
            }
            for (const auto& branch : s["allOf"]) {
                if (!collect_all_of(branch, parts, active_refs, done_refs)) {
                    return false;
                }
            }
            rest.erase("allOf");
        }
        if (has_constraints_besides(rest, "")) {
            parts->push_back(std::move(rest));
        }
        return true;
    }

    // Intersect flattened allOf parts into one schema. Keywords the grammar
    // reads must agree or combine; the rest keep their first value for the
    // validator to check.
    bool merge_all_of(const std::vector<json>& parts, json* merged) {
        json out = json::object();
        for (const auto& part : parts) {
            for (auto it = part.begin(); it != part.end(); ++it) {
                const std::string& key = it.key();
                const json& value = it.value();
                if (is_annotation_key(key)) {
                    continue;
                }
                if (key == "properties") {
                    if (!value.is_object()) {
                        error = "properties must be an object";
                        return false;
                    }
                    json& props = out["properties"];
                    if (!props.is_object()) {
                        props = json::object();
                    }
                    for (auto p = value.begin(); p != value.end(); ++p) {
                        if (!props.contains(p.key())) {
                            props[p.key()] = p.value();
                        } else if (props[p.key()] != p.value()) {
                            props[p.key()] =
                                json{{"allOf", json::array({props[p.key()], p.value()})}};
                        }
                    }
                    continue;
                }
                if (key == "required" && value.is_array()) {
                    json& required = out["required"];
                    if (!required.is_array()) {
                        required = json::array();
                    }
                    for (const auto& name : value) {
                        if (std::find(required.begin(), required.end(), name) == required.end()) {
                            required.push_back(name);
                        }
                    }
                    continue;
                }
                if (!out.contains(key) || out[key] == value) {
                    out[key] = value;
                    continue;
                }
                if (key == "type" && value.is_string() && out[key].is_string() &&
                    ((value == "integer" && out[key] == "number") ||
                     (value == "number" && out[key] == "integer"))) {
                    out[key] = "integer";
                    continue;
                }
                if (key == "items") {
                    out[key] = json{{"allOf", json::array({out[key], value})}};
                    continue;
                }
                if (key == "maxItems" && value.is_number() && out[key].is_number()) {
                    if (value < out[key]) {
                        out[key] = value;
                    }
                    continue;
                }
                if (key == "enum" && value.is_array() && out[key].is_array()) {
                    json common = json::array();
                    for (const auto& v : out[key]) {
                        if (std::find(value.begin(), value.end(), v) != value.end()) {
                            common.push_back(v);
                        }
                    }
                    out[key] = std::move(common);  // build_values reports an empty one.
                    continue;
                }
                if ((key == "anyOf" || key == "oneOf") && value.is_array() && out[key].is_array()) {
                    // Both alternations hold: one alternative per pair of branches.
                    if (out[key].size() * value.size() > kMaxGrammarRules) {
                        error = "allOf combines " + key + " lists into more than " +
                                std::to_string(kMaxGrammarRules) + " alternatives";
                        return false;
                    }
                    json pairs = json::array();
                    for (const auto& a : out[key]) {
                        for (const auto& b : value) {
                            pairs.push_back(json{{"allOf", json::array({a, b})}});
                        }
                    }
                    out[key] = std::move(pairs);
                    continue;
                }
                if (key == "type" && (!value.is_string() || !out[key].is_string())) {
                    error =
                        "allOf combines type lists, which the grammar compiler cannot intersect";
                    return false;
                }
                if (key == "type" || key == "const") {
                    fail_unsatisfiable("allOf combines different \"" + key +
                                       "\" values, so no value satisfies it");
                    return false;
                }
                if (key == "enum" || key == "anyOf" || key == "oneOf") {
                    error = key + " must be an array";
                    return false;
                }
                // Value-only keywords: the grammar ignores them either way.
            }
        }
        *merged = std::move(out);
        return true;
    }

    std::string build_all_of(const json& s) {
        std::vector<json> parts;
        std::vector<const json*> active_refs;
        std::set<const json*> done_refs;
        if (!collect_all_of(s, &parts, &active_refs, &done_refs)) {
            return {};
        }
        json merged;
        if (!merge_all_of(parts, &merged)) {
            return {};
        }
        return build(merged);
    }

    // Reject grammars a decoder cannot finish: a cycle of rules that consumes
    // no input (llama.cpp rejects left recursion), or a root with no finite
    // derivation (e.g. an object whose mandatory property refers back to it).
    bool check_terminates(const std::string& root) {
        std::map<std::string, int> state;  // 1 = on the DFS stack, 2 = done
        const std::function<bool(const std::string&)> visit = [&](const std::string& name) {
            const auto it = rule_first.find(name);
            if (it == rule_first.end()) {
                return true;
            }
            int& mark = state[name];
            if (mark == 2) {
                return true;
            }
            if (mark == 1) {
                return false;
            }
            mark = 1;
            for (const auto& next : it->second) {
                if (!visit(next)) {
                    return false;
                }
            }
            state[name] = 2;
            return true;
        };
        for (const auto& kv : rule_first) {
            if (!visit(kv.first)) {
                error = "schema has a reference cycle that consumes no input";
                return false;
            }
        }

        std::set<std::string> productive;
        const auto terminates = [&](const std::string& symbol) {
            return rule_alternatives.count(symbol) == 0 || productive.count(symbol) != 0;
        };
        bool changed = true;
        while (changed) {
            changed = false;
            for (const auto& kv : rule_alternatives) {
                if (productive.count(kv.first) != 0) {
                    continue;
                }
                for (const auto& alternative : kv.second) {
                    if (std::all_of(alternative.begin(), alternative.end(), terminates)) {
                        productive.insert(kv.first);
                        changed = true;
                        break;
                    }
                }
            }
        }
        if (!terminates(root)) {
            error = "schema recursion has no finite instance";
            return false;
        }
        return true;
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
            } else if (kv.second == "value") {
                out << kPrimitiveValue;
            }
        }
        return out.str();
    }
};

}  // namespace

const json& json_schema_root(const json& document) {
    const json* schema = &document;
    for (int i = 0; i < kMaxSchemaDepth; ++i) {
        if (!schema->is_object() || !schema->contains("$ref") ||
            has_grammar_keys_besides(*schema, "$ref")) {
            break;
        }
        std::string error;
        const json* target = resolve_local_ref(document, (*schema)["$ref"], &error);
        if (!target) {
            break;
        }
        schema = target;
    }
    return *schema;
}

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
        Builder b(schema);
        const std::string root = b.build(schema);
        if (!b.error.empty() || !b.check_terminates(root)) {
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

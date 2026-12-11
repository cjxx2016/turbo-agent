#include "structured_output.h"

#include <cctype>
#include <string>

namespace core {
namespace {

std::string trim(const std::string & s) {
    size_t b = 0;
    while (b < s.size() && std::isspace((unsigned char) s[b])) ++b;
    size_t e = s.size();
    while (e > b && std::isspace((unsigned char) s[e - 1])) --e;
    return s.substr(b, e - b);
}

// Find the first balanced {...} or [...] value, ignoring braces inside strings.
bool find_json_span(const std::string & text, size_t & begin, size_t & end) {
    begin = std::string::npos;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '{' || text[i] == '[') {
            begin = i;
            break;
        }
    }
    if (begin == std::string::npos) {
        return false;
    }
    const char open = text[begin];
    const char close = open == '{' ? '}' : ']';
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (size_t i = begin; i < text.size(); ++i) {
        const char c = text[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == open) {
            ++depth;
        } else if (c == close) {
            --depth;
            if (depth == 0) {
                end = i + 1;
                return true;
            }
        }
    }
    return false;
}

bool type_matches(const nlohmann::json & value, const std::string & type) {
    if (type == "object") return value.is_object();
    if (type == "array") return value.is_array();
    if (type == "string") return value.is_string();
    if (type == "boolean") return value.is_boolean();
    if (type == "null") return value.is_null();
    if (type == "number") return value.is_number();
    if (type == "integer") return value.is_number_integer() || value.is_number_unsigned();
    return true; // unknown type names are ignored, not rejected
}

bool validate_type(const nlohmann::json & value, const nlohmann::json & type,
                   std::string & err) {
    if (type.is_string()) {
        if (!type_matches(value, type.get<std::string>())) {
            err = "expected type " + type.get<std::string>();
            return false;
        }
        return true;
    }
    if (type.is_array()) {
        for (const auto & t : type) {
            if (t.is_string() && type_matches(value, t.get<std::string>())) {
                return true;
            }
        }
        err = "value does not match any allowed type";
        return false;
    }
    return true;
}

} // namespace

bool extract_json(const std::string & text, nlohmann::json & out, std::string & err) {
    std::string body = trim(text);
    // Strip a leading ```json / ``` fence and a trailing ``` if present.
    if (body.rfind("```", 0) == 0) {
        const size_t nl = body.find('\n');
        if (nl != std::string::npos) {
            body = body.substr(nl + 1);
        }
        const size_t fence = body.rfind("```");
        if (fence != std::string::npos) {
            body = body.substr(0, fence);
        }
    }
    size_t begin = 0;
    size_t end = 0;
    if (!find_json_span(body, begin, end)) {
        err = "no JSON object or array found in model output";
        return false;
    }
    out = nlohmann::json::parse(body.substr(begin, end - begin), nullptr, false);
    if (out.is_discarded()) {
        err = "model output contains invalid JSON";
        return false;
    }
    err.clear();
    return true;
}

bool validate_json(const nlohmann::json & value, const nlohmann::json & schema,
                   std::string & err) {
    if (schema.is_null() || (schema.is_object() && schema.empty())) {
        err.clear();
        return true;
    }
    if (!schema.is_object()) {
        err = "schema must be a JSON object";
        return false;
    }

    if (schema.contains("enum") && schema["enum"].is_array()) {
        bool found = false;
        for (const auto & allowed : schema["enum"]) {
            if (value == allowed) {
                found = true;
                break;
            }
        }
        if (!found) {
            err = "value is not in the allowed enum";
            return false;
        }
    }

    if (schema.contains("type")) {
        std::string type_err;
        if (!validate_type(value, schema["type"], type_err)) {
            err = type_err;
            return false;
        }
    }

    if (value.is_object()) {
        if (schema.contains("required") && schema["required"].is_array()) {
            for (const auto & key : schema["required"]) {
                if (!key.is_string()) continue;
                const std::string name = key.get<std::string>();
                if (!value.contains(name)) {
                    err = "missing required property '" + name + "'";
                    return false;
                }
            }
        }
        if (schema.contains("properties") && schema["properties"].is_object()) {
            for (auto it = value.begin(); it != value.end(); ++it) {
                const auto prop = schema["properties"].find(it.key());
                if (prop == schema["properties"].end()) {
                    if (schema.contains("additionalProperties") &&
                        schema["additionalProperties"].is_boolean() &&
                        !schema["additionalProperties"].get<bool>()) {
                        err = "unexpected property '" + it.key() + "'";
                        return false;
                    }
                    continue;
                }
                std::string prop_err;
                if (!validate_json(*it, *prop, prop_err)) {
                    err = "property '" + it.key() + "': " + prop_err;
                    return false;
                }
            }
        }
    }

    if (value.is_array() && schema.contains("items")) {
        for (size_t i = 0; i < value.size(); ++i) {
            std::string item_err;
            if (!validate_json(value[i], schema["items"], item_err)) {
                err = "array item " + std::to_string(i) + ": " + item_err;
                return false;
            }
        }
    }

    if (value.is_string() && schema.contains("minLength") &&
        schema["minLength"].is_number_integer()) {
        if ((int) value.get<std::string>().size() < schema["minLength"].get<int>()) {
            err = "string is shorter than minLength";
            return false;
        }
    }
    if (value.is_number() && schema.contains("minimum") &&
        schema["minimum"].is_number()) {
        if (value.get<double>() < schema["minimum"].get<double>()) {
            err = "number is below minimum";
            return false;
        }
    }
    if (value.is_number() && schema.contains("maximum") &&
        schema["maximum"].is_number()) {
        if (value.get<double>() > schema["maximum"].get<double>()) {
            err = "number is above maximum";
            return false;
        }
    }

    err.clear();
    return true;
}

bool parse_structured_output(const std::string & text, const nlohmann::json & schema,
                             nlohmann::json & out, std::string & err) {
    nlohmann::json parsed;
    std::string parse_err;
    if (!extract_json(text, parsed, parse_err)) {
        err = parse_err;
        out = nlohmann::json();
        return false;
    }
    std::string validate_err;
    if (!validate_json(parsed, schema, validate_err)) {
        err = validate_err;
        out = nlohmann::json();
        return false;
    }
    out = std::move(parsed);
    err.clear();
    return true;
}

} // namespace core

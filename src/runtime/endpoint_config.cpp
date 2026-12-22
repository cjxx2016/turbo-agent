#include "endpoint_config.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <utility>

namespace runtime {
namespace {

std::string jstr(const nlohmann::json & j, const char * key,
                 const std::string & dflt = std::string()) {
    if (!j.is_object() || !j.contains(key)) return dflt;
    const auto & v = j[key];
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    return dflt;
}

bool jint(const nlohmann::json & j, const char * key, int & out) {
    if (!j.is_object() || !j.contains(key)) return false;
    const auto & v = j[key];
    if (v.is_number_integer()) {
        out = v.get<int>();
        return true;
    }
    if (v.is_number_unsigned()) {
        out = (int) v.get<unsigned>();
        return true;
    }
    if (v.is_number_float()) {
        out = (int) v.get<double>();
        return true;
    }
    if (v.is_string()) {
        try {
            out = std::stoi(v.get<std::string>());
            return true;
        } catch (...) {
            return false;
        }
    }
    return false;
}

bool jbool(const nlohmann::json & j, const char * key, bool & out) {
    if (!j.is_object() || !j.contains(key)) return false;
    const auto & v = j[key];
    if (v.is_boolean()) {
        out = v.get<bool>();
        return true;
    }
    if (v.is_number_integer()) {
        out = v.get<int>() != 0;
        return true;
    }
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        if (s == "true" || s == "1" || s == "yes" || s == "on") {
            out = true;
            return true;
        }
        if (s == "false" || s == "0" || s == "no" || s == "off") {
            out = false;
            return true;
        }
    }
    return false;
}

std::string trim_trailing_slashes(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

bool parse_url_into(const std::string & url, EndpointSpec & out,
                    std::string & err) {
    std::string rest;
    if (url.rfind("https://", 0) == 0) {
        out.scheme = "https";
        rest = url.substr(8);
    } else if (url.rfind("http://", 0) == 0) {
        out.scheme = "http";
        rest = url.substr(7);
    } else {
        err = "base_url/url must start with http:// or https://";
        return false;
    }
    const size_t slash = rest.find('/');
    std::string hostport =
        slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string path =
        slash == std::string::npos ? std::string() : rest.substr(slash);
    if (hostport.empty()) {
        err = "url has no host";
        return false;
    }
    const size_t colon = hostport.rfind(':');
    if (colon != std::string::npos && hostport.find(']') == std::string::npos) {
        try {
            out.port = std::stoi(hostport.substr(colon + 1));
        } catch (...) {
            err = "url has an invalid port";
            return false;
        }
        hostport = hostport.substr(0, colon);
    }
    out.host = hostport;
    out.base_path = trim_trailing_slashes(path);
    return true;
}

std::string expand_env_value(const std::string & raw) {
    // Support "${VAR}" / "$VAR" inside api_key values.
    std::string out;
    size_t i = 0;
    while (i < raw.size()) {
        if (raw[i] == '$' && i + 1 < raw.size()) {
            if (raw[i + 1] == '{') {
                const size_t end = raw.find('}', i + 2);
                if (end != std::string::npos) {
                    const std::string name = raw.substr(i + 2, end - i - 2);
                    const char * v = name.empty() ? nullptr : std::getenv(name.c_str());
                    if (v) out += v;
                    i = end + 1;
                    continue;
                }
            } else {
                size_t j = i + 1;
                while (j < raw.size() &&
                       (std::isalnum(static_cast<unsigned char>(raw[j])) ||
                        raw[j] == '_')) {
                    ++j;
                }
                if (j > i + 1) {
                    const std::string name = raw.substr(i + 1, j - i - 1);
                    const char * v = std::getenv(name.c_str());
                    if (v) out += v;
                    i = j;
                    continue;
                }
            }
        }
        out += raw[i++];
    }
    return out;
}

} // namespace

bool endpoint_spec_from_json(const nlohmann::json & j,
                             const std::string & default_kind,
                             EndpointSpec & out, std::string & err) {
    if (!j.is_object()) {
        err = "endpoint entry must be a JSON object";
        return false;
    }
    out = EndpointSpec{};
    out.id = jstr(j, "id");
    out.kind = jstr(j, "kind", default_kind);
    if (out.kind == "remote" || out.kind == "network") out.kind = "api";
    if (out.kind == "local_server" || out.kind == "native") out.kind = "local";
    out.label = jstr(j, "label", out.id);
    jbool(j, "enabled", out.enabled);
    if (j.contains("enabled") && !out.enabled && j["enabled"].is_string()) {
        out.enabled = jstr(j, "enabled") != "false";
    }

    out.protocol = jstr(j, "protocol", "openai");
    out.scheme = jstr(j, "scheme", out.kind == "local" ? "http" : "https");
    const std::string url = jstr(j, "base_url", jstr(j, "url"));
    if (!url.empty()) {
        if (!parse_url_into(url, out, err)) return false;
    }
    out.host = jstr(j, "host", out.host.empty() ? "127.0.0.1" : out.host);
    jint(j, "port", out.port);
    if (j.contains("base_path")) out.base_path = jstr(j, "base_path");
    out.model = jstr(j, "model");
    out.reasoning_effort = jstr(j, "reasoning_effort");
    if (j.contains("temperature") && j["temperature"].is_number()) {
        out.temperature = j["temperature"].get<double>();
    }
    if (j.contains("temperature") && j["temperature"].is_string()) {
        try {
            out.temperature = std::stod(j["temperature"].get<std::string>());
        } catch (...) {
        }
    }

    out.api_key = expand_env_value(jstr(j, "api_key"));
    out.api_key_env = jstr(j, "api_key_env");
    if (out.api_key.empty() && !out.api_key_env.empty()) {
        const char * env = std::getenv(out.api_key_env.c_str());
        if (env && *env) out.api_key = env;
    }

    int slots = out.slots;
    if (jint(j, "slots", slots) || jint(j, "slot_count", slots) ||
        jint(j, "available_slots", slots) || jint(j, "parallel", slots)) {
        out.slots = slots;
    }
    if (j.contains("tier")) {
        out.tier = parse_tier(j["tier"], kTierStandard);
    } else if (j.contains("capability")) {
        out.tier = parse_tier(j["capability"], kTierStandard);
    } else if (j.contains("level")) {
        out.tier = parse_tier(j["level"], kTierStandard);
    } else if (j.contains("capability_tier")) {
        out.tier = parse_tier(j["capability_tier"], kTierStandard);
    }
    int num = 0;
    if (jint(j, "context", num) || jint(j, "client_context", num) ||
        jint(j, "max_context", num) || jint(j, "client_max_context", num)) {
        out.context = num;
    }
    if (jint(j, "server_context", num) ||
        jint(j, "server_max_context", num)) {
        out.server_context = num;
    }
    if (jint(j, "max_output", num) || jint(j, "max_tokens", num)) {
        out.max_output = num;
    }
    bool b = out.tools;
    if (jbool(j, "tools", b)) out.tools = b;
    b = out.vision;
    if (jbool(j, "vision", b)) out.vision = b;
    jint(j, "priority", out.priority);
    if (j.contains("tags") && j["tags"].is_array()) {
        for (const auto & t : j["tags"]) {
            if (t.is_string()) out.tags.push_back(t.get<std::string>());
        }
    }
    if (j.contains("control") && j["control"].is_object()) {
        out.control = j["control"];
    }
    if (out.id.empty()) {
        err = "endpoint entry is missing 'id'";
        return false;
    }
    if (out.label.empty()) out.label = out.id;
    err.clear();
    return true;
}

nlohmann::json endpoint_spec_to_config_json(const EndpointSpec & s) {
    nlohmann::json j = {
        {"id", s.id},
        {"kind", s.kind},
        {"label", s.label},
        {"enabled", s.enabled},
        {"protocol", s.protocol},
        {"scheme", s.scheme},
        {"host", s.host},
        {"port", s.port},
        {"base_path", s.base_path},
        {"model", s.model},
        {"reasoning_effort", s.reasoning_effort},
        {"temperature", s.temperature},
        {"slots", s.slots},
        {"tier", s.tier},
        {"context", s.context},
        {"server_context", s.server_context},
        {"max_output", s.max_output},
        {"tools", s.tools},
        {"vision", s.vision},
        {"priority", s.priority},
        {"tags", s.tags},
        {"api_key_env", s.api_key_env},
        {"control", s.control},
    };
    return j;
}

bool parse_endpoint_config(const nlohmann::json & doc,
                           std::vector<EndpointSpec> & specs,
                           std::string & err) {
    specs.clear();
    if (!doc.is_object()) {
        err = "endpoint config root must be a JSON object";
        return false;
    }
    int local_count = 0;
    if (doc.contains("local") && !doc["local"].is_null()) {
        if (!doc["local"].is_object()) {
            err = "'local' must be an object";
            return false;
        }
        EndpointSpec s;
        if (!endpoint_spec_from_json(doc["local"], "local", s, err)) {
            return false;
        }
        s.kind = "local";
        ++local_count;
        specs.push_back(std::move(s));
    }
    const char * array_keys[] = {"endpoints", "apis", "remotes"};
    for (const char * key : array_keys) {
        if (!doc.contains(key)) continue;
        if (doc[key].is_null()) continue;
        if (!doc[key].is_array()) {
            err = std::string("'") + key + "' must be an array";
            return false;
        }
        for (size_t i = 0; i < doc[key].size(); ++i) {
            const auto & item = doc[key][i];
            EndpointSpec s;
            std::string sub_err;
            if (!endpoint_spec_from_json(item, "api", s, sub_err)) {
                err = std::string(key) + "[" + std::to_string(i) +
                      "]: " + sub_err;
                return false;
            }
            if (s.is_local()) {
                // A local entry inside endpoints is allowed, but still only
                // one local server overall.
                ++local_count;
            }
            specs.push_back(std::move(s));
        }
        break;
    }
    if (local_count > 1) {
        err = "only one local controllable endpoint is allowed";
        return false;
    }
    if (specs.empty()) {
        err = "endpoint config defines neither 'local' nor 'endpoints'";
        return false;
    }
    err.clear();
    return true;
}

bool read_endpoint_config_doc(const std::string & path, nlohmann::json & doc,
                              std::string & err) {
    std::error_code ec;
    if (path.empty() || !std::filesystem::exists(std::filesystem::u8path(path), ec)) {
        err = "endpoint config not found: " + path;
        return false;
    }
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in) {
        err = "cannot read endpoint config: " + path;
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    doc = nlohmann::json::parse(text, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        err = "endpoint config is not a valid JSON object: " + path;
        return false;
    }
    err.clear();
    return true;
}

bool write_endpoint_config_doc(const std::string & path,
                               const nlohmann::json & doc,
                               std::string & err) {
    if (path.empty()) {
        err = "endpoint config path is empty";
        return false;
    }
    const auto target = std::filesystem::u8path(path);
    std::error_code ec;
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
    }
    const auto tmp = std::filesystem::u8path(path + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            err = "cannot write endpoint config: " + path;
            return false;
        }
        out << doc.dump(2) << "\n";
        if (!out.good()) {
            err = "failed while writing endpoint config: " + path;
            return false;
        }
    }
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        std::error_code ec2;
        std::filesystem::remove(target, ec2);
        std::filesystem::rename(tmp, target, ec);
        if (ec) {
            std::error_code ec3;
            std::filesystem::remove(tmp, ec3);
            err = "cannot replace endpoint config: " + path + " (" +
                  ec.message() + ")";
            return false;
        }
    }
    err.clear();
    return true;
}

bool load_endpoint_config(const std::string & path, SlotManager & mgr,
                          std::string & err) {
    nlohmann::json doc;
    if (!read_endpoint_config_doc(path, doc, err)) return false;
    std::vector<EndpointSpec> specs;
    if (!parse_endpoint_config(doc, specs, err)) return false;
    if (!mgr.replace_all(specs, err)) return false;
    err.clear();
    return true;
}

} // namespace runtime

#include "endpoint_runtime.h"

#include "../http.h"
#include "../runtime/endpoint_config.h"
#include "../server_control.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <utility>

#include <windows.h>

namespace app {
namespace {

std::string trim(std::string s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' ||
                     s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

bool file_exists(const std::string & path) {
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::u8path(path), ec);
}

std::string exe_dir() {
    wchar_t buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    if (n == 0 || n >= 4096) return {};
    return std::filesystem::path(std::wstring(buf, n)).parent_path().u8string();
}

std::string env_value(const char * name) {
    const char * v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

ApiOptions api_options_for_spec(const runtime::EndpointSpec & spec) {
    ApiOptions o;
    o.scheme = spec.scheme;
    o.host = spec.host;
    o.port = spec.port;
    o.protocol = spec.protocol;
    o.base_path = spec.base_path;
    o.api_key = spec.api_key;
    o.remote = !spec.is_local();
    return o;
}

std::vector<runtime::EndpointSpec> current_specs(const runtime::SlotManager & mgr) {
    std::vector<runtime::EndpointSpec> out;
    for (const auto & info : mgr.list()) out.push_back(info.spec);
    return out;
}

nlohmann::json doc_from_manager(const runtime::SlotManager & mgr) {
    nlohmann::json doc = {{"version", 1},
                          {"local", nullptr},
                          {"endpoints", nlohmann::json::array()}};
    for (const auto & info : mgr.list()) {
        nlohmann::json entry =
            runtime::endpoint_spec_to_config_json(info.spec);
        if (info.spec.is_local()) {
            doc["local"] = entry;
        } else {
            doc["endpoints"].push_back(entry);
        }
    }
    return doc;
}

void normalize_doc(nlohmann::json & doc) {
    if (!doc.is_object()) doc = nlohmann::json::object();
    if (!doc.contains("version")) doc["version"] = 1;
    if (!doc.contains("endpoints") || !doc["endpoints"].is_array()) {
        if (doc.contains("apis") && doc["apis"].is_array()) {
            doc["endpoints"] = doc["apis"];
            doc.erase("apis");
        } else if (doc.contains("remotes") && doc["remotes"].is_array()) {
            doc["endpoints"] = doc["remotes"];
            doc.erase("remotes");
        } else {
            doc["endpoints"] = nlohmann::json::array();
        }
    }
}

} // namespace

std::string resolve_endpoint_config_path(const std::string & explicit_path,
                                         const std::string & repo_dir) {
    if (!explicit_path.empty()) return explicit_path;
    const std::string env = env_value("TURBO_AGENT_ENDPOINTS");
    if (!env.empty()) return env;
    std::vector<std::string> candidates;
    if (!repo_dir.empty()) {
        candidates.push_back(
            (std::filesystem::u8path(repo_dir) / ".turbo-agent" /
             "endpoints.json")
                .u8string());
    }
    std::error_code ec;
    const auto cwd = std::filesystem::current_path(ec);
    if (!ec) {
        candidates.push_back(
            (cwd / ".turbo-agent" / "endpoints.json").u8string());
        candidates.push_back((cwd / "endpoints.json").u8string());
    }
    const std::string ed = exe_dir();
    if (!ed.empty()) {
        candidates.push_back(
            (std::filesystem::u8path(ed) / "endpoints.json").u8string());
    }
    for (const auto & c : candidates) {
        if (file_exists(c)) return c;
    }
    return {};
}

bool probe_endpoint(runtime::SlotManager & mgr, const std::string & id,
                    runtime::EndpointInfo & out, std::string & err) {
    runtime::EndpointInfo info;
    if (!mgr.get(id, info)) {
        err = "unknown endpoint: " + id;
        return false;
    }
    const runtime::EndpointSpec & spec = info.spec;
    if (!spec.is_local() && !spec.api_key_env.empty() &&
        spec.api_key.empty()) {
        const std::string msg =
            "missing api key: environment variable " + spec.api_key_env +
            " is not set";
        mgr.update_probe(id, false, 0, 0, msg);
        mgr.get(id, out);
        err = msg;
        return false;
    }
    const ApiOptions opt = api_options_for_spec(spec);
    try {
        ApiClient client(opt);
        if (spec.is_local()) {
            const ServerCaps caps = client.get_caps();
            bool healthy = caps.n_ctx > 0 || client.health();
            std::string perr;
            if (!healthy) perr = "local endpoint is not healthy";
            mgr.update_probe(id, healthy, caps.n_ctx, caps.total_slots, perr);
            mgr.get(id, out);
            err = perr;
            return healthy;
        }
        const bool healthy = client.health();
        const std::string perr =
            healthy ? std::string()
                    : "API health probe failed (GET /models)";
        mgr.update_probe(id, healthy, 0, 0, perr);
        mgr.get(id, out);
        err = perr;
        return healthy;
    } catch (const std::exception & e) {
        const std::string msg = e.what();
        mgr.update_probe(id, false, 0, 0, msg);
        mgr.get(id, out);
        err = msg;
        return false;
    }
}

void probe_endpoints_async(std::shared_ptr<runtime::SlotManager> mgr,
                           bool local_sync) {
    if (!mgr) return;
    const auto infos = mgr->list();
    for (const auto & info : infos) {
        if (!info.spec.enabled) continue;
        if (info.spec.is_local()) {
            if (local_sync) {
                runtime::EndpointInfo out;
                std::string err;
                probe_endpoint(*mgr, info.spec.id, out, err);
            } else {
                std::thread([mgr, id = info.spec.id]() {
                    runtime::EndpointInfo out;
                    std::string err;
                    probe_endpoint(*mgr, id, out, err);
                }).detach();
            }
        } else {
            std::thread([mgr, id = info.spec.id]() {
                runtime::EndpointInfo out;
                std::string err;
                probe_endpoint(*mgr, id, out, err);
            }).detach();
        }
    }
}

bool init_endpoint_runtime(EndpointRuntime & out,
                           const std::string & explicit_path,
                           const std::string & repo_dir,
                           const AgentConfig & base_cfg,
                           int fallback_slots, std::string & err) {
    out = EndpointRuntime{};
    out.manager = std::make_shared<runtime::SlotManager>();
    const std::string path =
        resolve_endpoint_config_path(explicit_path, repo_dir);
    if (!explicit_path.empty() && !file_exists(explicit_path)) {
        err = "endpoint config not found: " + explicit_path;
        return false;
    }
    if (!path.empty() && file_exists(path)) {
        if (!runtime::load_endpoint_config(path, *out.manager, err)) {
            return false;
        }
        out.config_path = path;
        out.has_config_file = true;
    } else {
        runtime::EndpointSpec s;
        s.id = "local";
        s.kind = "local";
        s.label = "本地服务";
        s.enabled = true;
        s.protocol = base_cfg.protocol.empty() ? "openai" : base_cfg.protocol;
        s.scheme = base_cfg.scheme.empty() ? "http" : base_cfg.scheme;
        s.host = base_cfg.host.empty() ? "127.0.0.1" : base_cfg.host;
        s.port = base_cfg.port;
        s.base_path = base_cfg.base_path;
        s.api_key = base_cfg.api_key;
        s.model = base_cfg.model;
        s.reasoning_effort = base_cfg.reasoning_effort;
        s.temperature = base_cfg.temperature;
        s.slots = fallback_slots > 0 ? fallback_slots : 1;
        s.tier = runtime::kTierAdvanced;
        s.context = base_cfg.n_ctx > 0 ? base_cfg.n_ctx : 0;
        s.server_context = base_cfg.n_ctx > 0 ? base_cfg.n_ctx : 0;
        s.max_output =
            base_cfg.max_tokens_explicit ? base_cfg.max_tokens : 0;
        s.tools = base_cfg.tools_enabled;
        s.vision = base_cfg.caps.vision;
        s.tags = {"local"};
        if (!out.manager->add(s, err)) return false;
        if (!repo_dir.empty()) {
            out.config_path =
                (std::filesystem::u8path(repo_dir) / ".turbo-agent" /
                 "endpoints.json")
                    .u8string();
        } else {
            std::error_code ec;
            const auto cwd = std::filesystem::current_path(ec);
            out.config_path =
                ((ec ? std::filesystem::path(".") : cwd) / ".turbo-agent" /
                 "endpoints.json")
                    .u8string();
        }
        out.has_config_file = false;
    }
    // Probe the local endpoint synchronously (the caller needs its context
    // immediately); remote endpoints are probed in the background.
    runtime::EndpointInfo local_info;
    if (out.manager->local(local_info) && local_info.spec.enabled) {
        runtime::EndpointInfo probed;
        std::string perr;
        probe_endpoint(*out.manager, local_info.spec.id, probed, perr);
    }
    for (const auto & info : out.manager->list()) {
        if (!info.spec.is_local() && info.spec.enabled) {
            const auto mgr = out.manager;
            const std::string id = info.spec.id;
            std::thread([mgr, id]() {
                runtime::EndpointInfo probed;
                std::string perr;
                probe_endpoint(*mgr, id, probed, perr);
            }).detach();
        }
    }
    err.clear();
    return true;
}

AgentConfig agent_config_for_endpoint(const AgentConfig & base,
                                      const runtime::EndpointInfo & info) {
    AgentConfig cfg = base;
    const runtime::EndpointSpec & spec = info.spec;
    cfg.endpoint_id = spec.id;
    cfg.protocol = spec.protocol;
    cfg.scheme = spec.scheme;
    cfg.host = spec.host;
    cfg.port = spec.port;
    cfg.base_path = spec.base_path;
    cfg.api_key = spec.api_key;
    cfg.remote_api = !spec.is_local();
    if (!spec.model.empty()) cfg.model = spec.model;
    cfg.reasoning_effort = spec.reasoning_effort;
    if (spec.is_local() && spec.reasoning_effort.empty()) {
        cfg.reasoning_effort = base.reasoning_effort;
    }
    if (spec.temperature >= 0) cfg.temperature = spec.temperature;
    if (!spec.is_local()) {
        cfg.fast_host.clear();
        cfg.fast_port = 0;
    }
    int eff = info.effective_context;
    if (eff <= 0) eff = spec.effective_context();
    if (eff > 0) {
        cfg.n_ctx = eff;
        if (!cfg.max_tokens_explicit) {
            int out = spec.max_output > 0 ? spec.max_output : eff / 8;
            if (out > 32768) out = 32768;
            if (out < 1024) out = std::min(1024, eff / 2);
            if (out > eff / 2) out = std::max(256, eff / 2);
            cfg.max_tokens = out;
        }
        if (!cfg.token_budget_explicit) {
            const int quarter = std::max(1024, eff / 4);
            int b = eff - cfg.max_tokens - 1024;
            if (b < quarter) b = quarter;
            if (b > eff) b = std::max(1024, eff - cfg.max_tokens);
            cfg.token_budget = b;
        }
    }
    cfg.caps.tools = spec.tools;
    cfg.caps.vision = spec.vision;
    cfg.caps.total_slots = info.slots_total;
    cfg.caps.n_ctx = cfg.n_ctx;
    cfg.tools_enabled = spec.tools;
    return cfg;
}

const runtime::EndpointInfo * select_endpoint(const runtime::SlotManager & mgr,
                                              const std::string & id,
                                              runtime::EndpointInfo & storage) {
    const auto infos = mgr.list();
    if (infos.empty()) return nullptr;
    if (!id.empty()) {
        for (const auto & info : infos) {
            if (info.spec.id == id) {
                storage = info;
                return &storage;
            }
        }
        return nullptr;
    }
    for (const auto & info : infos) {
        if (info.spec.is_local() && info.spec.enabled) {
            storage = info;
            return &storage;
        }
    }
    for (const auto & info : infos) {
        if (info.spec.enabled) {
            storage = info;
            return &storage;
        }
    }
    storage = infos.front();
    return &storage;
}

nlohmann::json save_endpoint_from_ui(EndpointRuntime & rt,
                                     const nlohmann::json & req) {
    if (!rt.manager) {
        return {{"ok", false}, {"error", "slot manager is not initialized"}};
    }
    nlohmann::json ep = req;
    if (req.is_object() && req.contains("endpoint") &&
        req["endpoint"].is_object()) {
        ep = req["endpoint"];
    }
    if (!ep.is_object()) {
        return {{"ok", false}, {"error", "endpoint payload must be an object"}};
    }
    const std::string id = ep.value("id", std::string());
    if (id.empty()) {
        return {{"ok", false}, {"error", "endpoint id is required"}};
    }
    nlohmann::json doc;
    std::string err;
    if (rt.has_config_file && file_exists(rt.config_path)) {
        if (!runtime::read_endpoint_config_doc(rt.config_path, doc, err)) {
            return {{"ok", false}, {"error", err}};
        }
    } else {
        doc = doc_from_manager(*rt.manager);
    }
    normalize_doc(doc);

    const std::string local_id = rt.manager->local_id();
    bool is_local = false;
    if (!local_id.empty() && id == local_id) is_local = true;
    if (doc.contains("local") && doc["local"].is_object() &&
        doc["local"].value("id", std::string()) == id) {
        is_local = true;
    }
    const std::string posted_kind = ep.value("kind", std::string());
    if (!is_local && posted_kind == "local") {
        if (!local_id.empty() && id != local_id) {
            return {{"ok", false},
                    {"error", "only one local controllable endpoint is allowed (already '" +
                                  local_id + "')"}};
        }
        is_local = true;
    }
    if (is_local && !local_id.empty() && id != local_id) {
        return {{"ok", false},
                {"error", "only one local controllable endpoint is allowed (already '" +
                              local_id + "')"}};
    }
    if (is_local && id != "local" && local_id.empty()) {
        // custom local id is fine
    }

    // Start from the stored raw entry so untouched fields (secrets, control)
    // survive the edit.
    nlohmann::json merged = nlohmann::json::object();
    bool found = false;
    if (is_local && doc.contains("local") && doc["local"].is_object()) {
        merged = doc["local"];
        found = true;
    } else if (!is_local) {
        for (const auto & item : doc["endpoints"]) {
            if (item.is_object() && item.value("id", std::string()) == id) {
                merged = item;
                found = true;
                break;
            }
        }
    }
    static const char * kKeys[] = {
        "label",       "enabled",       "protocol",    "scheme",
        "host",        "port",          "base_path",   "base_url",
        "url",         "model",         "reasoning_effort",
        "temperature", "slots",         "slot_count",  "tier",
        "capability",  "capability_tier", "level",     "context",
        "client_context", "max_context", "client_max_context",
        "server_context", "server_max_context", "max_output",
        "max_tokens",  "tools",         "vision",      "priority",
        "tags",        "api_key_env",   "control",
    };
    for (const char * key : kKeys) {
        if (ep.contains(key)) merged[key] = ep[key];
    }
    if (found) {
        if (ep.contains("id") && ep["id"].is_string()) {
            merged["id"] = id;
        }
    } else {
        merged["id"] = id;
    }
    merged["kind"] = is_local ? "local" : "api";
    if (!is_local && id == "local") {
        return {{"ok", false},
                {"error", "'local' is reserved for the local controllable endpoint"}};
    }
    if (merged.contains("url") || merged.contains("base_url")) {
        // Let base_url/url win over the old host/port/base_path on update.
        if (ep.contains("url") || ep.contains("base_url")) {
            merged.erase("host");
            merged.erase("port");
            merged.erase("base_path");
        } else if (ep.contains("host") || ep.contains("port") ||
                   ep.contains("base_path") || ep.contains("scheme")) {
            // The editor edited the individual fields: stale base_url/url in
            // the stored entry must not override them on re-parse.
            merged.erase("url");
            merged.erase("base_url");
        }
    }
    if (ep.contains("api_key") && ep["api_key"].is_string() &&
        !ep["api_key"].get<std::string>().empty()) {
        merged["api_key"] = ep["api_key"];
    }
    if (ep.contains("clear_api_key") && ep["clear_api_key"].is_boolean() &&
        ep["clear_api_key"].get<bool>()) {
        merged.erase("api_key");
    }
    if (ep.contains("api_key_env") && ep["api_key_env"].is_string() &&
        !(ep.contains("api_key") && ep["api_key"].is_string() &&
          !ep["api_key"].get<std::string>().empty())) {
        // Switching to an env var source drops any previously stored inline
        // secret from the config file.
        const bool has_old_env = merged.contains("api_key_env") &&
                                 merged["api_key_env"].is_string();
        const std::string old_env =
            has_old_env ? merged["api_key_env"].get<std::string>() : "";
        if (!has_old_env ||
            old_env != ep["api_key_env"].get<std::string>()) {
            merged.erase("api_key");
            merged["api_key_env"] = ep["api_key_env"];
        }
    }
    runtime::EndpointSpec spec;
    if (!runtime::endpoint_spec_from_json(
            merged, is_local ? "local" : "api", spec, err)) {
        return {{"ok", false}, {"error", err}};
    }
    if (is_local) spec.kind = "local";

    if (is_local) {
        if (doc.contains("local") && doc["local"].is_object() &&
            doc["local"].value("id", std::string()) != id &&
            doc["local"].value("id", std::string()) != std::string()) {
            return {{"ok", false},
                    {"error", "only one local controllable endpoint is allowed"}};
        }
        doc["local"] = merged;
    } else {
        bool replaced = false;
        for (auto & item : doc["endpoints"]) {
            if (item.is_object() && item.value("id", std::string()) == id) {
                item = merged;
                replaced = true;
                break;
            }
        }
        if (!replaced) doc["endpoints"].push_back(merged);
    }
    std::vector<runtime::EndpointSpec> specs;
    if (!runtime::parse_endpoint_config(doc, specs, err)) {
        return {{"ok", false}, {"error", err}};
    }
    const auto old_specs = current_specs(*rt.manager);
    if (!rt.manager->replace_all(specs, err)) {
        return {{"ok", false}, {"error", err}};
    }
    if (!runtime::write_endpoint_config_doc(rt.config_path, doc, err)) {
        std::string ignore;
        rt.manager->replace_all(old_specs, ignore);
        return {{"ok", false}, {"error", err}};
    }
    rt.has_config_file = true;
    runtime::EndpointInfo probed;
    std::string perr;
    if (spec.enabled) {
        probe_endpoint(*rt.manager, spec.id, probed, perr);
    } else if (!rt.manager->get(spec.id, probed)) {
        probed.spec = spec;
    }
    return {{"ok", true},
            {"error", ""},
            {"id", spec.id},
            {"endpoint", probed.to_json()},
            {"endpoints", rt.manager->to_json()},
            {"config_path", rt.config_path}};
}

nlohmann::json delete_endpoint_from_ui(EndpointRuntime & rt,
                                       const std::string & id) {
    if (!rt.manager) {
        return {{"ok", false}, {"error", "slot manager is not initialized"}};
    }
    if (id.empty()) {
        return {{"ok", false}, {"error", "endpoint id is required"}};
    }
    const std::string local_id = rt.manager->local_id();
    if (!local_id.empty() && id == local_id) {
        return {{"ok", false},
                {"error", "the local endpoint cannot be deleted; disable it instead"}};
    }
    nlohmann::json doc;
    std::string err;
    if (rt.has_config_file && file_exists(rt.config_path)) {
        if (!runtime::read_endpoint_config_doc(rt.config_path, doc, err)) {
            return {{"ok", false}, {"error", err}};
        }
    } else {
        doc = doc_from_manager(*rt.manager);
    }
    normalize_doc(doc);
    bool removed = false;
    nlohmann::json kept = nlohmann::json::array();
    for (const auto & item : doc["endpoints"]) {
        if (item.is_object() && item.value("id", std::string()) == id) {
            removed = true;
            continue;
        }
        kept.push_back(item);
    }
    if (!removed) {
        return {{"ok", false}, {"error", "unknown API endpoint: " + id}};
    }
    doc["endpoints"] = kept;
    std::vector<runtime::EndpointSpec> specs;
    if (!runtime::parse_endpoint_config(doc, specs, err)) {
        return {{"ok", false}, {"error", err}};
    }
    const auto old_specs = current_specs(*rt.manager);
    if (!rt.manager->replace_all(specs, err)) {
        return {{"ok", false}, {"error", err}};
    }
    if (!runtime::write_endpoint_config_doc(rt.config_path, doc, err)) {
        std::string ignore;
        rt.manager->replace_all(old_specs, ignore);
        return {{"ok", false}, {"error", err}};
    }
    return {{"ok", true}, {"error", ""}, {"endpoints", rt.manager->to_json()}};
}

nlohmann::json probe_endpoints_for_ui(EndpointRuntime & rt,
                                      const nlohmann::json & req) {
    if (!rt.manager) {
        return {{"ok", false}, {"error", "slot manager is not initialized"}};
    }
    const std::string id = req.is_object()
                               ? req.value("id", std::string())
                               : std::string();
    if (!id.empty()) {
        runtime::EndpointInfo info;
        std::string err;
        const bool healthy = probe_endpoint(*rt.manager, id, info, err);
        return {{"ok", true},
                {"healthy", healthy},
                {"error", healthy ? std::string() : err},
                {"endpoint", info.to_json()},
                {"endpoints", rt.manager->to_json()}};
    }
    std::vector<std::string> ids;
    for (const auto & info : rt.manager->list()) {
        if (info.spec.enabled) ids.push_back(info.spec.id);
    }
    for (const auto & eid : ids) {
        runtime::EndpointInfo info;
        std::string err;
        probe_endpoint(*rt.manager, eid, info, err);
    }
    return {{"ok", true}, {"error", ""}, {"endpoints", rt.manager->to_json()}};
}

nlohmann::json local_control_for_ui(EndpointRuntime & rt,
                                    const nlohmann::json & req) {
    if (!rt.manager) {
        return {{"ok", false}, {"error", "slot manager is not initialized"}};
    }
    runtime::EndpointInfo local;
    if (!rt.manager->local(local)) {
        return {{"ok", false}, {"error", "no local endpoint is configured"}};
    }
    const runtime::EndpointSpec & spec = local.spec;
    const std::string id = spec.id;
    const std::string action =
        req.is_object() ? req.value("action", std::string("restart"))
                        : std::string("restart");
    const nlohmann::json control =
        spec.control.is_object() ? spec.control : nlohmann::json::object();
    if (action == "probe") {
        return probe_endpoints_for_ui(rt, {{"id", id}});
    }
    const std::string mode = req.is_object()
                                 ? req.value("mode", control.value("mode", std::string("duel")))
                                 : control.value("mode", std::string("duel"));
    const int vision = req.is_object() && req.contains("vision") &&
                               req["vision"].is_number_integer()
                           ? req["vision"].get<int>()
                           : -1;
    const int timeout_sec = std::max(
        10, std::min(1800, control.value("timeout_sec", 240)));
    std::string err;
    bool ok = false;
    if (action == "stop") {
        std::string script = control.value("stop_script", std::string());
        if (script.empty()) script = control.value("stop", std::string());
        if (!script.empty()) {
            std::string args;
            if (control.value("stop_arg", std::string()) == "port") {
                args = std::to_string(spec.port);
            } else {
                args = control.value("stop_args", std::string());
            }
            ok = server_control::run_script(script, args, 30000, err);
        } else {
            ok = server_control::stop_server(spec.host, spec.port, err);
        }
        // Wait briefly for the health endpoint to go away.
        if (ok) {
            const ApiOptions opt = api_options_for_spec(spec);
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(20);
            while (std::chrono::steady_clock::now() < deadline) {
                ApiClient client(opt);
                if (!client.health()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
            }
        }
    } else {
        // restart
        std::string script = control.value("restart_script", std::string());
        if (script.empty()) script = control.value("restart", std::string());
        if (!script.empty()) {
            std::string args;
            if (control.value("pass_mode", true)) {
                args = mode;
                if (vision >= 0) args += " " + std::to_string(vision);
            } else if (control.contains("args") && control["args"].is_string()) {
                args = control["args"].get<std::string>();
            }
            ok = server_control::run_script(script, trim(args), 30000, err);
            if (ok) {
                const ApiOptions opt = api_options_for_spec(spec);
                const auto started = std::chrono::steady_clock::now();
                const auto deadline =
                    started + std::chrono::seconds(timeout_sec);
                bool was_down = false;
                bool healthy = false;
                while (std::chrono::steady_clock::now() < deadline) {
                    ApiClient client(opt);
                    const bool h = client.health();
                    if (!h) was_down = true;
                    if (h && (was_down ||
                              std::chrono::steady_clock::now() - started >=
                                  std::chrono::seconds(3))) {
                        healthy = true;
                        break;
                    }
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(500));
                }
                if (!healthy) {
                    ok = false;
                    err = "local server did not become healthy within " +
                          std::to_string(timeout_sec) + "s after restart";
                }
            }
        } else {
            ok = server_control::switch_mode(mode, vision, spec.host,
                                             spec.port, err);
        }
    }
    runtime::EndpointInfo probed;
    std::string perr;
    const bool healthy = probe_endpoint(*rt.manager, id, probed, perr);
    if (!ok && err.empty()) err = perr;
    return {{"ok", ok && healthy},
            {"error", ok && healthy ? std::string() : err},
            {"healthy", healthy},
            {"endpoint", probed.to_json()},
            {"endpoints", rt.manager->to_json()}};
}

} // namespace app

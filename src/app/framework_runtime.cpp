#include "framework_runtime.h"

#include "../runtime/http_agent_endpoint.h"
#include "../runtime/local_slot.h"
#include "../runtime/process_agent_endpoint.h"

#include <filesystem>
#include <fstream>
#include <sstream>

namespace app {
namespace {

core::ToolPolicy parse_tool_policy(const nlohmann::json & j) {
    core::ToolPolicy p;
    if (!j.is_object()) return p;
    p.allow_write = j.value("allow_write", p.allow_write);
    p.allow_run = j.value("allow_run", p.allow_run);
    p.allow_web = j.value("allow_web", p.allow_web);
    p.allow_git_write = j.value("allow_git_write", p.allow_git_write);
    if (j.contains("read_roots") && j["read_roots"].is_array()) {
        for (const auto & root : j["read_roots"]) {
            if (root.is_string()) p.read_roots.push_back(root.get<std::string>());
        }
    }
    if (j.contains("write_roots") && j["write_roots"].is_array()) {
        for (const auto & root : j["write_roots"]) {
            if (root.is_string()) p.write_roots.push_back(root.get<std::string>());
        }
    }
    return p;
}

AgentConfig parse_agent_config(const nlohmann::json & j) {
    AgentConfig c;
    c.host = j.value("host", c.host);
    c.port = j.value("port", c.port);
    c.protocol = j.value("protocol", c.protocol);
    c.model = j.value("model", c.model);
    c.temperature = j.value("temperature", c.temperature);
    c.reasoning_effort = j.value("reasoning_effort", c.reasoning_effort);
    c.max_tokens = j.value("max_tokens", c.max_tokens);
    c.max_iters = j.value("max_iters", c.max_iters);
    c.token_budget = j.value("token_budget", c.token_budget);
    c.n_ctx = j.value("n_ctx", c.n_ctx);
    c.tools_enabled = j.value("tools_enabled", c.tools_enabled);
    c.approval_mode = j.value("approval_mode", c.approval_mode);
    c.workspace = j.value("workspace", c.workspace);
    c.sessions_dir = j.value("sessions_dir", c.sessions_dir);
    c.system_prompt_append = j.value("system_prompt_append", c.system_prompt_append);
    c.fast_reply_enabled = j.value("fast_reply_enabled", false);
    c.response_format_enabled = j.value("response_format_enabled", false);
    if (j.contains("tool_policy")) c.tool_policy = parse_tool_policy(j["tool_policy"]);
    return c;
}

} // namespace

bool RuntimeConfig::load_file(const std::string & path, RuntimeConfig & out,
                              std::string & err) {
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in) {
        err = "cannot read runtime config: " + path;
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    nlohmann::json j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        err = "runtime config is not valid JSON: " + path;
        return false;
    }

    out = RuntimeConfig{};
    if (j.contains("agents") && j["agents"].is_array()) {
        for (const auto & a : j["agents"]) {
            if (!a.is_object()) continue;
            RuntimeAgentDef def;
            def.id = a.value("id", "");
            def.context_id = a.value("context_id", "");
            def.config = parse_agent_config(a);
            if (!def.id.empty()) out.agents.push_back(std::move(def));
        }
    }
    if (j.contains("slots") && j["slots"].is_array()) {
        for (const auto & s : j["slots"]) {
            if (!s.is_object()) continue;
            RuntimeSlotDef def;
            def.id = s.value("id", "");
            def.kind = s.value("kind", "local");
            def.role = s.value("role", "worker");
            def.local = parse_agent_config(s);
            def.info.id = def.id;
            def.info.kind = def.kind;
            def.info.role = def.role;
            def.info.capacity = s.value("capacity", 1);
            def.info.caller_workspace = s.value("caller_workspace",
                def.kind == "local");
            def.info.git_capable = s.value("git_capable", def.kind == "local");
            def.info.caps.tools = s.value("tools", def.local.tools_enabled);
            def.info.caps.vision = s.value("vision", def.local.caps.vision);
            def.info.caps.context_limit = s.value("context_limit", def.local.n_ctx);
            def.info.caps.max_output = s.value("max_output", def.local.max_tokens);
            def.info.caps.max_parallel = def.info.capacity;

            if (def.kind == "process") {
                runtime::ProcessEndpointConfig pc;
                pc.id = def.id;
                pc.role = def.role;
                pc.command = s.value("command", "");
                pc.working_dir = s.value("working_dir", "");
                pc.timeout_sec = s.value("timeout_sec", 600);
                pc.caps = def.info.caps;
                if (s.contains("args") && s["args"].is_array()) {
                    for (const auto & arg : s["args"]) {
                        if (arg.is_string()) pc.args.push_back(arg.get<std::string>());
                    }
                }
                def.endpoint = std::make_shared<runtime::ProcessAgentEndpoint>(pc);
                def.info.caller_workspace = false;
                def.info.git_capable = false;
            } else if (def.kind == "http") {
                runtime::HttpEndpointConfig hc;
                hc.id = def.id;
                hc.role = def.role;
                hc.host = s.value("host", hc.host);
                hc.port = s.value("port", hc.port);
                hc.path = s.value("path", hc.path);
                hc.timeout_sec = s.value("timeout_sec", 600);
                hc.caps = def.info.caps;
                def.endpoint = std::make_shared<runtime::HttpAgentEndpoint>(hc);
                def.info.caller_workspace = false;
                def.info.git_capable = false;
            }
            if (!def.id.empty()) out.slots.push_back(std::move(def));
        }
    }
    err.clear();
    return true;
}

bool FrameworkRuntime::build(const RuntimeConfig & config, std::string & err) {
    if (config.agents.empty()) {
        err = "runtime config has no agents";
        return false;
    }
    for (const auto & def : config.agents) {
        std::string session_err;
        if (!sessions_.get_or_create(def.id, def.context_id, def.config,
                                     def.config.sessions_dir, session_err)) {
            err = "cannot create agent session '" + def.id + "': " + session_err;
            return false;
        }
    }
    for (const auto & def : config.slots) {
        if (def.kind == "local") {
            auto slot = std::make_shared<runtime::LocalSlot>(
                def.id, def.role, def.local, sessions_);
            slots_.add(slot, def.info);
        } else {
            if (!def.endpoint) {
                err = "slot '" + def.id + "' has no endpoint";
                return false;
            }
            slots_.add(def.endpoint, def.info);
        }
    }
    if (slots_.size() == 0) {
        err = "runtime config has no execution slots";
        return false;
    }
    err.clear();
    return true;
}

} // namespace app

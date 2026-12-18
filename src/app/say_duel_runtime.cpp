#include "say_duel_runtime.h"

#include "blueprint.h"

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <windows.h>

namespace app {
namespace {

std::string resolve_script_dir(const std::string & configured) {
    const std::filesystem::path path = std::filesystem::u8path(configured);
    std::error_code ec;
    if (std::filesystem::exists(path / "assistant.nl", ec)) {
        return configured;
    }
    if (!path.is_absolute()) {
        wchar_t buf[4096]{};
        const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
        if (n > 0 && n < 4096) {
            const auto candidate =
                std::filesystem::path(std::wstring(buf, n)).parent_path() / path;
            if (std::filesystem::exists(candidate / "assistant.nl", ec)) {
                return candidate.u8string();
            }
        }
    }
    return configured;
}

std::string resolve_web_asset() {
    std::vector<std::filesystem::path> candidates;
    wchar_t buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    if (n > 0 && n < 4096) {
        candidates.push_back(std::filesystem::path(std::wstring(buf, n))
                                 .parent_path() / "web" / "blueprint.html");
    }
    std::error_code ec;
    candidates.push_back(std::filesystem::current_path(ec) / "web" /
                         "blueprint.html");
    for (const auto & candidate : candidates) {
        if (std::filesystem::exists(candidate, ec)) {
            return candidate.u8string();
        }
    }
    return candidates.empty() ? std::string()
                              : candidates.front().u8string();
}

std::string workspace_for_agent_context(DuelProject * project,
                                         const std::string & agent,
                                         const std::string & context) {
    if (!project) return {};
    // Any developer's procedural mainline-merge context edits the staged
    // mainline worktree prepared by project_synthesis_prepare.
    if (context.rfind("mainline-merge-", 0) == 0) {
        return project->synthesis_workspace();
    }
    if (agent == "assistant") {
        if (context.rfind("synthesize", 0) == 0) {
            return project->synthesis_workspace();
        }
        const std::string prefix = "compliance-";
        if (context.rfind(prefix, 0) == 0) {
            std::string rest = context.substr(prefix.size());
            const size_t dash = rest.find('-');
            const std::string candidate =
                dash == std::string::npos ? rest : rest.substr(0, dash);
            if (candidate == "synthesis") return project->synthesis_workspace();
            if (!candidate.empty()) return project->workspace_for(candidate);
        }
    }
    return project->workspace_for(agent);
}

} // namespace

struct SayDuelRuntime::Impl {
    SayDuelRuntime * owner = nullptr;
    DuelRuntimeConfig config;
    std::unique_ptr<DuelProject> project;
    std::unique_ptr<LocalAgentSlot> local_slot;
    std::vector<std::unique_ptr<LocalAgentSlot>> extra_slots;
    std::unique_ptr<say::Runtime> runtime;
    std::unique_ptr<BlueprintStore> blueprint;
    std::unique_ptr<BlueprintServer> web;
    std::unique_ptr<SayDuelService> service;
    std::function<void(const nlohmann::json &)> sink;
    std::mutex sink_mu;
    std::mutex state_mu;
    std::string last_task;

    bool ensure_web(std::string & err) {
        if (web && web->running()) {
            err.clear();
            return true;
        }
        if (!blueprint) {
            err = "blueprint is not loaded";
            return false;
        }
        if (!web) {
            web = std::make_unique<BlueprintServer>(
                [this]() { return owner ? owner->blueprint_state()
                                        : nlohmann::json::object(); },
                [this](const nlohmann::json & req, std::string & e) {
                    return blueprint->add_node(req, e);
                },
                [this](const std::string & id, const nlohmann::json & req,
                       std::string & e) {
                    return blueprint->update_node(id, req, e);
                },
                [this](const std::string & id, std::string & e) {
                    if (!blueprint->remove_node(id, e)) return false;
                    // The node may not have been materialized yet; if it was,
                    // drain its running task and remove it so a deleted node
                    // does not keep executing silently.
                    if (runtime && runtime->has_agent(id)) {
                        std::string remove_err;
                        runtime->remove_agent(id, true, remove_err);
                    }
                    return true;
                },
                resolve_web_asset());
        }
        return web->start("127.0.0.1", err);
    }
};

SayDuelRuntime::SayDuelRuntime() : impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
}
SayDuelRuntime::~SayDuelRuntime() = default;

bool SayDuelRuntime::start(const DuelRuntimeConfig & config, std::string & err) {
    if (config.repo.empty()) {
        err = "duel repo is required";
        return false;
    }
    impl_->config = config;
    impl_->config.script_dir = resolve_script_dir(impl_->config.script_dir);
    if (impl_->config.mainline_ref.find("refs/") != 0) {
        impl_->config.mainline_ref = "refs/heads/" + impl_->config.mainline_ref;
    }
    if (impl_->config.run_dir.empty()) {
        impl_->config.run_dir = (std::filesystem::u8path(impl_->config.repo) /
                                 ".turbo-agent" / "duel").u8string();
    }
    impl_->blueprint = std::make_unique<BlueprintStore>(
        impl_->config.run_dir, impl_->config.script_dir,
        impl_->config.developer_count);
    std::string blueprint_err;
    if (!impl_->blueprint->load(blueprint_err)) {
        err = "blueprint: " + blueprint_err;
        return false;
    }

    DuelProjectConfig pc;
    pc.repo = impl_->config.repo;
    pc.base_ref = impl_->config.base_ref;
    pc.mainline_ref = impl_->config.mainline_ref;
    pc.worktree_root = impl_->config.worktree_root;
    pc.run_dir = impl_->config.run_dir;
    pc.gate_commands = impl_->config.gate_commands;
    // Bootstrap is an assistant-script responsibility: the project may be an
    // empty directory or a git repo without any commit when the runtime starts.
    impl_->project = std::make_unique<DuelProject>(std::move(pc));

    AgentConfig base = impl_->config.slot_base;
    base.approval_mode = "yolo";
    base.quiet = true;
    base.fast_reply_enabled = false;
    base.tools_enabled = true;
    if (base.sessions_dir.empty()) {
        const std::string run_dir = impl_->config.run_dir.empty()
            ? (std::filesystem::u8path(impl_->config.repo) /
               ".turbo-agent" / "duel").u8string()
            : impl_->config.run_dir;
        base.sessions_dir = (std::filesystem::u8path(run_dir) / "sessions").u8string();
    }
    impl_->local_slot = std::make_unique<LocalAgentSlot>(
        std::move(base), [this](const std::string & agent,
                                const std::string & context) {
            return workspace_for_agent_context(impl_->project.get(), agent,
                                               context);
        });

    impl_->runtime = std::make_unique<say::Runtime>();
    const int slot_count = std::max(1, impl_->config.slot_count);
    for (int i = 0; i < slot_count; ++i) {
        impl_->runtime->add_slot("s" + std::to_string(i), "remote",
            [this](const std::string & agent, const std::string & context,
                   const std::string & prompt, std::string & slot_err) {
                return impl_->local_slot->run(agent, context, prompt, slot_err);
            });
    }

    impl_->runtime->set_event_sink([this](const nlohmann::json & event) {
        std::function<void(const nlohmann::json &)> ui;
        {
            std::lock_guard<std::mutex> lock(impl_->sink_mu);
            ui = impl_->sink;
        }
        if (impl_->web) impl_->web->on_event(event);
        if (ui) ui(event);
    });

    std::string web_err;
    if (!impl_->ensure_web(web_err)) {
        // The duel itself still works; the shortcut can retry later.
        impl_->web.reset();
    }

    impl_->service = std::make_unique<SayDuelService>(
        *impl_->runtime, impl_->config.script_dir, impl_->config.run_dir,
        impl_->config.tick_ms, impl_->project.get(), impl_->blueprint.get());
    impl_->service->set_idle_limit(impl_->config.idle_limit);
    impl_->service->set_max_rounds(impl_->config.max_rounds);
    impl_->service->set_target_promotions(impl_->config.target_promotions);
    impl_->service->set_context_budget(impl_->config.slot_base.token_budget);
    impl_->service->set_slot_factory(
        [this](const nlohmann::json & spec, std::string & err) {
            if (!spec.is_object()) {
                err = "slot spec must be an object";
                return false;
            }
            const std::string id = spec.value("id", "");
            if (id.empty()) {
                err = "slot spec needs an id";
                return false;
            }
            const std::string kind = spec.value("kind", "local");
            if (kind != "local" && kind != "network" && kind != "remote") {
                err = "unsupported slot kind '" + kind +
                      "' (local/network model slots are supported; remote "
                      "agent endpoints need a future factory)";
                return false;
            }
            AgentConfig cfg = impl_->config.slot_base;
            cfg.approval_mode = "yolo";
            cfg.quiet = true;
            cfg.fast_reply_enabled = false;
            auto string_field = [&](const char * key,
                                    std::string & target) {
                if (spec.contains(key) && spec[key].is_string()) {
                    target = spec[key].get<std::string>();
                }
            };
            auto int_field = [&](const char * key, int & target) {
                if (spec.contains(key) && spec[key].is_number_integer()) {
                    target = spec[key].get<int>();
                }
            };
            auto bool_field = [&](const char * key, bool & target) {
                if (spec.contains(key) && spec[key].is_boolean()) {
                    target = spec[key].get<bool>();
                }
            };
            string_field("host", cfg.host);
            int_field("port", cfg.port);
            string_field("protocol", cfg.protocol);
            string_field("model", cfg.model);
            string_field("reasoning_effort", cfg.reasoning_effort);
            int_field("max_tokens", cfg.max_tokens);
            int_field("max_iters", cfg.max_iters);
            int_field("token_budget", cfg.token_budget);
            int_field("n_ctx", cfg.n_ctx);
            bool_field("tools", cfg.tools_enabled);
            string_field("skills_dir", cfg.skills_dir);
            auto slot = std::make_unique<LocalAgentSlot>(
                std::move(cfg), [this](const std::string & agent,
                                       const std::string & context) {
                    return workspace_for_agent_context(impl_->project.get(),
                                                       agent, context);
                });
            LocalAgentSlot * raw = slot.get();
            impl_->extra_slots.push_back(std::move(slot));
            const nlohmann::json caps =
                spec.contains("caps") && spec["caps"].is_object()
                    ? spec["caps"]
                    : nlohmann::json::object();
            impl_->runtime->add_slot(
                id, kind, caps,
                [raw](const std::string & agent, const std::string & context,
                      const std::string & prompt, std::string & slot_err) {
                    return raw->run(agent, context, prompt, slot_err);
                });
            err.clear();
            return true;
        });
    if (!impl_->service->load(err)) {
        return false;
    }
    impl_->service->start();
    err.clear();
    return true;
}

bool SayDuelRuntime::submit(const std::string & input, std::string & out,
                            std::string & err) {
    if (!impl_->service) {
        err = "duel runtime is not started";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->state_mu);
        impl_->last_task = input;
    }
    return impl_->service->submit(input, out, err);
}

std::string SayDuelRuntime::status(std::string & err) {
    if (!impl_->project) {
        err = "duel runtime is not started";
        return {};
    }
    nlohmann::json status = {
        {"agents", impl_->runtime ? impl_->runtime->agents().size() : 0},
        {"slots", impl_->runtime ? impl_->runtime->slots().size() : 0},
    };
    const std::string project_status = impl_->project->status_json(err);
    if (err.empty()) {
        const auto parsed = nlohmann::json::parse(project_status, nullptr, false);
        if (!parsed.is_discarded()) status.update(parsed);
    }
    return status.dump();
}

void SayDuelRuntime::set_event_sink(std::function<void(const nlohmann::json &)> sink) {
    std::lock_guard<std::mutex> lock(impl_->sink_mu);
    impl_->sink = std::move(sink);
}

bool SayDuelRuntime::open_web_console(std::string & url, std::string & err) {
    if (!impl_->ensure_web(err)) return false;
    url = impl_->web->url();
    return true;
}

void SayDuelRuntime::stop_web_console() {
    if (impl_->web) impl_->web->stop();
}

nlohmann::json SayDuelRuntime::blueprint_state() {
    nlohmann::json state = {
        {"mode", "duel"},
        {"repo", impl_->config.repo},
        {"mainline_ref", impl_->config.mainline_ref},
        {"mainline_commit", ""},
        {"nodes", nlohmann::json::array()},
        {"agents", nlohmann::json::array()},
        {"slots", nlohmann::json::array()},
        {"requirements", nlohmann::json::object()},
    };
    if (impl_->project) {
        std::string project_err;
        state["mainline_commit"] = impl_->project->mainline_commit(project_err);
    }
    if (impl_->blueprint) state["nodes"] = impl_->blueprint->nodes_json();
    if (impl_->service) state["requirements"] = impl_->service->requirements_state();
    if (impl_->runtime) {
        state["agents"] = impl_->runtime->agents();
        nlohmann::json slots = nlohmann::json::array();
        for (const auto & slot : impl_->runtime->slot_status()) {
            slots.push_back({{"id", slot.id},
                             {"kind", slot.kind},
                             {"busy", slot.busy},
                             {"owner", slot.owner},
                             {"context", slot.context},
                             {"priority", slot.priority},
                             {"caps", slot.caps}});
        }
        state["slots"] = std::move(slots);
        if (impl_->web && impl_->web->running()) {
            state["web_url"] = impl_->web->url();
        }
    }
    {
        std::lock_guard<std::mutex> lock(impl_->state_mu);
        state["task"] = impl_->last_task;
    }
    return state;
}

void SayDuelRuntime::cancel() {
    if (impl_->runtime) impl_->runtime->cancel();
    if (impl_->service) impl_->service->stop();
}

void SayDuelRuntime::stop() {
    if (impl_->service) impl_->service->stop();
    stop_web_console();
}

} // namespace app

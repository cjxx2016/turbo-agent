#include "say_duel_runtime.h"

#include "blueprint.h"
#include "endpoint_runtime.h"
#include "../runtime/endpoint_config.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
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
    std::shared_ptr<runtime::SlotManager> slot_manager;
    EndpointRuntime endpoint_rt;
    struct EndpointSlotGroup {
        std::string endpoint_id;
        std::string signature;
        std::vector<std::unique_ptr<LocalAgentSlot>> slots;
        std::vector<std::string> slot_ids;
    };
    std::map<std::string, std::unique_ptr<EndpointSlotGroup>> slot_groups;
    std::mutex slots_mu;
    std::vector<std::unique_ptr<LocalAgentSlot>> extra_slots;
    std::unique_ptr<say::Runtime> runtime;
    BlueprintStore * blueprint = nullptr;
    std::unique_ptr<BlueprintStore> owned_blueprint;
    std::unique_ptr<BlueprintServer> web;
    std::unique_ptr<SayDuelService> service;
    std::function<void(const nlohmann::json &)> sink;
    std::mutex sink_mu;
    std::mutex state_mu;
    std::string last_task;

    std::function<std::string(const std::string &, const std::string &)>
    workspace_resolver() {
        return [this](const std::string & agent, const std::string & context) {
            return workspace_for_agent_context(project.get(), agent, context);
        };
    }

    int endpoint_slot_total(const runtime::EndpointInfo & info) const {
        int n = info.slots_total;
        if (n <= 0) n = info.spec.slots;
        if (info.spec.is_local() && config.slot_count > 0) {
            n = std::min(n, config.slot_count);
        }
        if (n > 64) n = 64;
        return std::max(0, n);
    }

    std::string slot_signature(const runtime::EndpointInfo & info,
                               int total) const {
        nlohmann::json j = {
            {"kind", info.spec.kind},
            {"protocol", info.spec.protocol},
            {"scheme", info.spec.scheme},
            {"host", info.spec.host},
            {"port", info.spec.port},
            {"base_path", info.spec.base_path},
            {"model", info.spec.model},
            {"api_key", info.spec.api_key},
            {"tier", info.spec.tier},
            {"context", info.spec.context},
            {"server_context", info.spec.server_context},
            {"effective_context", info.effective_context},
            {"tools", info.spec.tools},
            {"vision", info.spec.vision},
            {"reasoning_effort", info.spec.reasoning_effort},
            {"temperature", info.spec.temperature},
            {"slots", total},
        };
        return j.dump();
    }

    bool create_endpoint_group(const runtime::EndpointInfo & info,
                               std::string & err) {
        const int total = endpoint_slot_total(info);
        if (total <= 0) {
            err.clear();
            return false;
        }
        AgentConfig base =
            agent_config_for_endpoint(config.slot_base, info);
        base.approval_mode = "yolo";
        base.quiet = true;
        base.fast_reply_enabled = false;
        base.tools_enabled = info.spec.tools;
        if (base.sessions_dir.empty()) {
            const std::string run_dir = config.run_dir.empty()
                ? (std::filesystem::u8path(config.repo) / ".turbo-agent" /
                   "duel").u8string()
                : config.run_dir;
            base.sessions_dir =
                (std::filesystem::u8path(run_dir) / "sessions").u8string();
        }
        auto group = std::make_unique<EndpointSlotGroup>();
        group->endpoint_id = info.spec.id;
        group->signature = slot_signature(info, total);
        const bool local = info.spec.is_local();
        for (int i = 0; i < total; ++i) {
            AgentConfig slot_cfg = base;
            if (local) slot_cfg.server_slot = i;
            auto slot = std::make_unique<LocalAgentSlot>(
                slot_cfg, workspace_resolver());
            LocalAgentSlot * raw = slot.get();
            group->slots.push_back(std::move(slot));
            std::string sid =
                local ? ("s" + std::to_string(i))
                      : (info.spec.id + "-" + std::to_string(i));
            nlohmann::json caps = {
                {"tier", info.spec.tier},
                {"endpoint", info.spec.id},
                {"kind", info.spec.kind},
                {"tools", info.spec.tools},
                {"vision", info.spec.vision},
                {"context", info.effective_context},
                {"priority", info.spec.priority},
            };
            auto mgr = slot_manager;
            const std::string want_ep = info.spec.id;
            say::Runtime * rt = runtime.get();
            runtime->add_slot(
                sid, local ? "local" : "api", caps,
                [this, mgr, want_ep, raw, rt](
                    const std::string & agent, const std::string & context,
                    const std::string & prompt, std::string & serr) {
                    runtime::SlotAsk ask;
                    ask.min_tier = runtime::kMinTier;
                    ask.max_tier = runtime::kMaxTier;
                    ask.preferred_id = want_ep;
                    ask.strict_preferred = true;
                    ask.wait_ms = -1;
                    ask.owner = agent +
                                (context.empty() ? std::string()
                                                 : "/" + context);
                    ask.cancelled = [this, rt]() {
                        return (rt && rt->cancelled()) ||
                               (runtime && runtime->cancelled());
                    };
                    runtime::SlotGrant grant;
                    if (!mgr || !mgr->acquire(ask, grant)) {
                        serr = grant.error.empty()
                                   ? "slot manager could not lease endpoint '" +
                                         want_ep + "'"
                                   : grant.error;
                        return std::string();
                    }
                    struct LeaseGuard {
                        runtime::SlotManager * m;
                        runtime::SlotGrant g;
                        ~LeaseGuard() {
                            if (m) m->release(g);
                        }
                    } guard{mgr.get(), grant};
                    return raw->run(agent, context, prompt, serr);
                });
            group->slot_ids.push_back(sid);
        }
        slot_groups[info.spec.id] = std::move(group);
        err.clear();
        return true;
    }

    nlohmann::json sync_endpoint_slots() {
        nlohmann::json warnings = nlohmann::json::array();
        std::lock_guard<std::mutex> lock(slots_mu);
        if (!slot_manager || !runtime) return warnings;
        const auto infos = slot_manager->list();
        std::map<std::string, const runtime::EndpointInfo *> desired;
        std::vector<const runtime::EndpointInfo *> order;
        for (const auto & info : infos) {
            if (!info.spec.enabled) continue;
            if (endpoint_slot_total(info) <= 0) continue;
            desired[info.spec.id] = &info;
            order.push_back(&info);
        }
        for (auto it = slot_groups.begin(); it != slot_groups.end();) {
            EndpointSlotGroup & g = *it->second;
            bool rebuild = false;
            auto dit = desired.find(g.endpoint_id);
            if (dit == desired.end()) {
                rebuild = true;
            } else {
                const int total = endpoint_slot_total(*dit->second);
                if (slot_signature(*dit->second, total) != g.signature) {
                    rebuild = true;
                }
            }
            if (!rebuild) {
                ++it;
                continue;
            }
            bool removed_all = true;
            std::string rerr;
            for (const auto & sid : g.slot_ids) {
                if (!runtime->remove_slot(sid, false, rerr)) {
                    removed_all = false;
                    warnings.push_back("endpoint '" + g.endpoint_id +
                                       "' is busy; slot '" + sid +
                                       "' kept until it is idle");
                    break;
                }
            }
            if (!removed_all) {
                ++it;
                continue;
            }
            it = slot_groups.erase(it);
        }
        for (const auto * info : order) {
            if (slot_groups.count(info->spec.id)) continue;
            std::string cerr;
            if (!create_endpoint_group(*info, cerr) && !cerr.empty()) {
                warnings.push_back("endpoint '" + info->spec.id + "': " +
                                   cerr);
            }
        }
        return warnings;
    }

    bool build_endpoint_slots(std::string & err) {
        std::lock_guard<std::mutex> lock(slots_mu);
        if (!runtime) {
            err = "say runtime is not created";
            return false;
        }
        const auto infos = slot_manager ? slot_manager->list()
                                        : std::vector<runtime::EndpointInfo>{};
        std::vector<const runtime::EndpointInfo *> ordered;
        for (const auto & info : infos) ordered.push_back(&info);
        std::stable_sort(ordered.begin(), ordered.end(),
                         [](const runtime::EndpointInfo * a,
                            const runtime::EndpointInfo * b) {
                             if (a->spec.is_local() != b->spec.is_local()) {
                                 return a->spec.is_local();
                             }
                             if (a->spec.priority != b->spec.priority) {
                                 return a->spec.priority > b->spec.priority;
                             }
                             return a->spec.id < b->spec.id;
                         });
        for (const auto * info : ordered) {
            if (!info->spec.enabled) continue;
            std::string cerr;
            if (!create_endpoint_group(*info, cerr) && !cerr.empty()) {
                err = cerr;
                return false;
            }
        }
        if (slot_groups.empty()) {
            // Legacy fallback: every endpoint is disabled/empty. Build plain
            // local slots from slot_base so the duel still has a model.
            const int n = std::max(
                1, config.slot_count > 0 ? config.slot_count : 3);
            AgentConfig base = config.slot_base;
            base.approval_mode = "yolo";
            base.quiet = true;
            base.fast_reply_enabled = false;
            base.tools_enabled = true;
            if (base.sessions_dir.empty()) {
                const std::string run_dir = config.run_dir.empty()
                    ? (std::filesystem::u8path(config.repo) / ".turbo-agent" /
                       "duel").u8string()
                    : config.run_dir;
                base.sessions_dir =
                    (std::filesystem::u8path(run_dir) / "sessions").u8string();
            }
            auto group = std::make_unique<EndpointSlotGroup>();
            group->endpoint_id = "local";
            for (int i = 0; i < n; ++i) {
                auto slot = std::make_unique<LocalAgentSlot>(
                    base, workspace_resolver());
                LocalAgentSlot * raw = slot.get();
                group->slots.push_back(std::move(slot));
                const std::string sid = "s" + std::to_string(i);
                nlohmann::json caps = {{"tier", runtime::kTierAdvanced},
                                       {"endpoint", "local"},
                                       {"kind", "local"},
                                       {"tools", base.tools_enabled},
                                       {"vision", base.caps.vision},
                                       {"context", base.n_ctx}};
                runtime->add_slot(
                    sid, "local", caps,
                    [raw](const std::string & agent,
                          const std::string & context,
                          const std::string & prompt, std::string & serr) {
                        return raw->run(agent, context, prompt, serr);
                    });
                group->slot_ids.push_back(sid);
            }
            slot_groups["local"] = std::move(group);
        }
        err.clear();
        return true;
    }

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
            web->set_store(blueprint);
            web->set_endpoints_provider([this]() {
                return slot_manager ? slot_manager->to_json()
                                    : nlohmann::json{{"tiers", nlohmann::json::array()},
                                                     {"endpoints", nlohmann::json::array()},
                                                     {"local", ""}};
            });
            web->set_endpoint_save([this](const nlohmann::json & req) {
                nlohmann::json res = save_endpoint_from_ui(endpoint_rt, req);
                if (res.value("ok", false)) {
                    res["warnings"] = sync_endpoint_slots();
                    if (slot_manager) res["endpoints"] = slot_manager->to_json();
                }
                return res;
            });
            web->set_endpoint_delete([this](const nlohmann::json & req) {
                std::string id;
                if (req.is_object() && req.contains("id") &&
                    req["id"].is_string()) {
                    id = req["id"].get<std::string>();
                }
                nlohmann::json res = delete_endpoint_from_ui(endpoint_rt, id);
                if (res.value("ok", false)) {
                    res["warnings"] = sync_endpoint_slots();
                    if (slot_manager) res["endpoints"] = slot_manager->to_json();
                }
                return res;
            });
            web->set_endpoint_probe([this](const nlohmann::json & req) {
                nlohmann::json res = probe_endpoints_for_ui(endpoint_rt, req);
                if (res.value("ok", false) && slot_manager) {
                    res["warnings"] = sync_endpoint_slots();
                    res["endpoints"] = slot_manager->to_json();
                }
                return res;
            });
            web->set_local_control([this](const nlohmann::json & req) {
                nlohmann::json res = local_control_for_ui(endpoint_rt, req);
                if (slot_manager) {
                    res["warnings"] = sync_endpoint_slots();
                    res["endpoints"] = slot_manager->to_json();
                }
                return res;
            });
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
    if (impl_->config.shared_blueprint) {
        impl_->blueprint = impl_->config.shared_blueprint;
        impl_->blueprint->set_developer_count(impl_->config.developer_count);
        std::string blueprint_err;
        if (!impl_->blueprint->load(blueprint_err)) {
            err = "blueprint: " + blueprint_err;
            return false;
        }
    } else {
        impl_->owned_blueprint = std::make_unique<BlueprintStore>(
            impl_->config.run_dir, impl_->config.script_dir,
            impl_->config.developer_count);
        impl_->blueprint = impl_->owned_blueprint.get();
        std::string blueprint_err;
        if (!impl_->blueprint->load(blueprint_err)) {
            err = "blueprint: " + blueprint_err;
            return false;
        }
    }
    impl_->blueprint->set_builtin("repo", impl_->config.repo);
    impl_->blueprint->set_builtin("mainline", impl_->config.mainline_ref);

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

    // Endpoint registry: the single place that owns the local controllable
    // server plus every configured remote API endpoint.
    if (impl_->config.slot_manager) {
        impl_->slot_manager = impl_->config.slot_manager;
        impl_->endpoint_rt.manager = impl_->config.slot_manager;
        impl_->endpoint_rt.config_path = impl_->config.endpoints_config_path;
        if (impl_->endpoint_rt.config_path.empty()) {
            impl_->endpoint_rt.config_path =
                (std::filesystem::u8path(impl_->config.repo) /
                 ".turbo-agent" / "endpoints.json")
                    .u8string();
        }
        std::error_code ec;
        impl_->endpoint_rt.has_config_file = std::filesystem::exists(
            std::filesystem::u8path(impl_->endpoint_rt.config_path), ec);
        runtime::EndpointInfo local_info;
        if (impl_->slot_manager->local(local_info) &&
            local_info.spec.enabled && !local_info.health_known) {
            runtime::EndpointInfo probed;
            std::string perr;
            probe_endpoint(*impl_->slot_manager, local_info.spec.id, probed,
                           perr);
        }
    } else {
        std::string ep_err;
        if (!init_endpoint_runtime(
                impl_->endpoint_rt, impl_->config.endpoints_config_path,
                impl_->config.repo, impl_->config.slot_base,
                impl_->config.slot_count > 0 ? impl_->config.slot_count : 3,
                ep_err)) {
            err = "endpoints: " + ep_err;
            return false;
        }
        impl_->slot_manager = impl_->endpoint_rt.manager;
    }
    {
        // Keep slot_base aligned with the local endpoint (context clamp,
        // budgets, tools/vision) for legacy helpers and slot_factory.
        runtime::EndpointInfo local_info;
        if (impl_->slot_manager->local(local_info)) {
            AgentConfig local_cfg =
                agent_config_for_endpoint(impl_->config.slot_base, local_info);
            local_cfg.approval_mode = "yolo";
            local_cfg.quiet = true;
            local_cfg.fast_reply_enabled = false;
            impl_->config.slot_base = std::move(local_cfg);
        }
    }

    impl_->runtime = std::make_unique<say::Runtime>();
    {
        std::string slot_err;
        if (!impl_->build_endpoint_slots(slot_err)) {
            err = "slots: " + slot_err;
            return false;
        }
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
    // Update built-in {{round}} from the script counter when it advances.
    if (impl_->blueprint) impl_->blueprint->set_builtin("round", "0");

    if (impl_->config.enable_web_console) {
        std::string web_err;
        if (!impl_->ensure_web(web_err)) {
            // The duel itself still works; the shortcut can retry later.
            impl_->web.reset();
        }
    }

    impl_->service = std::make_unique<SayDuelService>(
        *impl_->runtime, impl_->config.script_dir, impl_->config.run_dir,
        impl_->config.tick_ms, impl_->project.get(), impl_->blueprint);
    impl_->service->set_idle_limit(impl_->config.idle_limit);
    impl_->service->set_max_rounds(impl_->config.max_rounds);
    impl_->service->set_target_promotions(impl_->config.target_promotions);
    impl_->service->set_context_budget(impl_->config.slot_base.token_budget);
    impl_->service->set_slot_manager(impl_->slot_manager);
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
    if (impl_->blueprint) impl_->blueprint->set_builtin("task", input);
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
    if (!impl_->config.enable_web_console) {
        err = "web console is hosted by the interactive console session";
        return false;
    }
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
        {"design_nodes", nlohmann::json::array()},
        {"runtime_agents", nlohmann::json::array()},
        {"project", nlohmann::json::object()},
        {"agents", nlohmann::json::array()},
        {"slots", nlohmann::json::array()},
        {"requirements", nlohmann::json::object()},
    };
    nlohmann::json design = nlohmann::json::array();
    if (impl_->blueprint) design = impl_->blueprint->nodes_json();
    state["design_nodes"] = design;
    if (impl_->project) {
        std::string project_err;
        state["mainline_commit"] = impl_->project->mainline_commit(project_err);
        nlohmann::json ws = nlohmann::json::object();
        for (const auto & kv : impl_->project->workspaces_map()) {
            ws[kv.first] = nlohmann::json{{"path", kv.second},
                                          {"branch",
                                           "ta/duel/" + kv.first}};
        }
        state["project"] = nlohmann::json{
            {"repo", impl_->config.repo},
            {"is_git", true},
            {"bootstrapped", impl_->project->bootstrapped()},
            {"mainline_ref", impl_->config.mainline_ref},
            {"mainline_commit", state["mainline_commit"]},
            {"workspaces", ws},
        };
    }
    if (impl_->runtime) {
        const std::vector<std::string> runtime_ids =
            impl_->runtime->agents();
        state["agents"] = runtime_ids;
        state["runtime_agents"] = runtime_ids;
        // Only materialized agents belong to the live architecture graph.
        // Blueprint nodes remain design templates until the assistant script
        // actually creates their agents (agent_create) at task start.
        std::map<std::string, nlohmann::json> by_id;
        for (const auto & item : design) {
            if (item.is_object() && item.contains("id") &&
                item["id"].is_string()) {
                by_id[item["id"].get<std::string>()] = item;
            }
        }
        nlohmann::json live_nodes = nlohmann::json::array();
        for (const auto & id : runtime_ids) {
            if (id == "assistant" || id.empty()) continue;
            nlohmann::json node = nlohmann::json::object();
            const auto it = by_id.find(id);
            if (it != by_id.end() && it->second.is_object()) {
                node = it->second;
            } else {
                node = {{"id", id},
                        {"title", id},
                        {"role", "developer"},
                        {"enabled", true},
                        {"script", ""}};
            }
            node["materialized"] = true;
            node["runtime"] = true;
            live_nodes.push_back(std::move(node));
        }
        state["nodes"] = std::move(live_nodes);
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
    if (impl_->service) state["requirements"] = impl_->service->requirements_state();
    if (impl_->slot_manager) {
        state["endpoints"] = impl_->slot_manager->to_json();
    }
    if (!impl_->endpoint_rt.config_path.empty()) {
        state["endpoint_config"] = impl_->endpoint_rt.config_path;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->state_mu);
        state["task"] = impl_->last_task;
    }
    return state;
}

std::shared_ptr<runtime::SlotManager> SayDuelRuntime::slot_manager() const {
    return impl_->slot_manager;
}

std::string SayDuelRuntime::web_url() const {
    return impl_->web && impl_->web->running() ? impl_->web->url()
                                               : std::string();
}

int SayDuelRuntime::slot_count() const {
    return impl_->runtime ? (int) impl_->runtime->slots().size() : 0;
}

nlohmann::json SayDuelRuntime::sync_endpoint_slots() {
    return impl_->sync_endpoint_slots();
}

void SayDuelRuntime::remove_agent(const std::string & id) {
    if (impl_->runtime && impl_->runtime->has_agent(id)) {
        std::string remove_err;
        impl_->runtime->remove_agent(id, true, remove_err);
    }
}

bool SayDuelRuntime::push_node_message(const std::string & id,
                                       const std::string & text) {
    if (id.empty() || text.empty()) return false;
    if (impl_->service) {
        impl_->service->push_node_message(id, text);
        return true;
    }
    if (impl_->runtime && impl_->runtime->has_agent(id)) {
        // Before the service is constructed there is no inbox consumer yet.
        return false;
    }
    return false;
}

void SayDuelRuntime::on_console_input_applied(const std::string & text) {
    (void) text;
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

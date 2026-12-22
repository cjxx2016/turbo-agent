#include "say_duel_service.h"

#include "blueprint.h"
#include "duel_project.h"
#include "requirement_store.h"
#include "../tools.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace app {
namespace {

std::string read_text(const std::filesystem::path & path, std::string & err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        err = "cannot read " + path.u8string();
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

std::string replace_all(std::string text, const std::string & from,
                        const std::string & to) {
    if (from.empty()) return text;
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

std::string arg_string(const nlohmann::json & args, size_t index) {
    if (!args.is_array() || args.size() <= index || !args[index].is_string()) {
        return {};
    }
    return args[index].get<std::string>();
}

nlohmann::json status_json(DuelProject & project) {
    std::string err;
    const std::string text = project.status_json(err);
    const nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded()) {
        throw std::runtime_error("duel project status is not valid JSON");
    }
    return parsed;
}

} // namespace

struct SayDuelService::Impl {
    Impl(say::Runtime & runtime, std::string scripts, std::string run, int tick,
         DuelProject * project, BlueprintStore * blueprint)
        : runtime_(runtime), script_dir_(std::move(scripts)),
          run_dir_(std::move(run)), tick_ms_(tick), project_(project),
          blueprint_(blueprint) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(run_dir_), ec);
        if (!blueprint_) {
            owned_blueprint_ =
                std::make_unique<BlueprintStore>(run_dir_, script_dir_);
            std::string bp_err;
            owned_blueprint_->load(bp_err);
            blueprint_ = owned_blueprint_.get();
        }
        requirements_ = std::make_unique<RequirementStore>(run_dir_);
    }

    ~Impl() { stop(); }

    DuelProject & project() {
        if (!project_) {
            throw std::runtime_error("duel project is not configured");
        }
        return *project_;
    }

    struct PairState {
        std::string a;
        std::string b;
        std::map<std::string, nlohmann::json> data;
        bool published = false;
        nlohmann::json payload;
    };

    bool should_stop_locked() const {
        if (stop_requested_) return true;
        if (runtime_.cancelled()) return true;
        if (target_promotions_ > 0 && mainline_updates_ >= target_promotions_) {
            return true;
        }
        if (max_rounds_ > 0 && mainline_updates_ >= max_rounds_) return true;
        if (idle_limit_ > 0 && idle_failures_ >= idle_limit_) return true;
        return false;
    }

    void note_mainline_update(const std::string & agent) {
        std::lock_guard<std::mutex> lock(coord_mu_);
        ++mainline_updates_;
        if (!agent.empty()) ++agent_updates_[agent];
        idle_failures_ = 0;
        coord_cv_.notify_all();
    }

    nlohmann::json coord_stats_locked() const {
        return nlohmann::json{
            {"mainline_updates", mainline_updates_},
            {"dev_iterations", dev_iterations_},
            {"mainline_attempts", mainline_attempts_},
            {"merge_failures", merge_failures_},
            {"idle_failures", idle_failures_},
            {"lock_owner", lock_owner_},
            {"waiter", waiter_},
            {"stop_requested", stop_requested_},
            {"stop_reason", stop_reason_},
        };
    }

    std::string unique_id_locked(const std::string & prefix) {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
        ++uid_counter_;
        return prefix + "-" + std::to_string(now) + "-" +
               std::to_string(uid_counter_);
    }

    // Read active feature probes from <scope>/tests/features.json. Mainline is
    // read from the git ref; "no manifest" is not an error (present=false).
    bool read_features_scope(const std::string & scope,
                             std::map<std::string, std::string> & active,
                             bool & present, std::string & err) {
        active.clear();
        present = false;
        std::string text;
        if (scope == "mainline" || scope == "@mainline" || scope.empty()) {
            std::string rerr;
            if (!project().read_mainline_file("tests/features.json", text, rerr)) {
                err.clear();
                return true;
            }
        } else {
            const std::string path =
                (scope == "@synthesis" || scope == "synthesis")
                    ? project().synthesis_workspace()
                    : project().workspace_for(scope);
            if (path.empty()) {
                err = "unknown workspace: " + scope;
                return false;
            }
            const auto file =
                std::filesystem::u8path(path) / "tests" / "features.json";
            std::error_code ec;
            if (!std::filesystem::exists(file, ec)) {
                err.clear();
                return true;
            }
            std::ifstream in(file, std::ios::binary);
            if (!in) {
                err.clear();
                return true;
            }
            text.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
        }
        const nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
        if (parsed.is_discarded()) {
            err.clear();
            return true; // smoke reports the invalid manifest
        }
        nlohmann::json list = nlohmann::json::array();
        if (parsed.is_array()) {
            list = parsed;
            present = true;
        } else if (parsed.is_object()) {
            present = true;
            if (parsed.contains("features") && parsed["features"].is_array()) {
                list = parsed["features"];
            }
        }
        for (const auto & f : list) {
            if (!f.is_object()) continue;
            if (f.value("retired", false)) continue;
            if (!f.contains("probe") || !f["probe"].is_string() ||
                f["probe"].get<std::string>().empty()) {
                continue;
            }
            std::string id = f.value("id", std::string());
            if (id.empty()) id = f.value("desc", std::string());
            if (id.empty()) continue;
            active[id] = f["probe"].get<std::string>();
        }
        err.clear();
        return true;
    }

    void bind_hosts() {
        runtime_.bind_host("blueprint_nodes",
            [this](const nlohmann::json &) {
                return blueprint_ ? blueprint_->nodes_json()
                                  : nlohmann::json::array();
            });
        runtime_.bind_host("node_prompt",
            [this](const nlohmann::json & args) {
                return nlohmann::json(
                    blueprint_ ? blueprint_->node_prompt(arg_string(args, 0))
                               : std::string());
            });
        runtime_.bind_host("blueprint_has",
            [this](const nlohmann::json & args) {
                return nlohmann::json(
                    blueprint_ && blueprint_->has(arg_string(args, 0)));
            });
        runtime_.bind_host("blueprint_add",
            [this](const nlohmann::json & args) {
                std::string err;
                const bool ok = blueprint_ &&
                                args.is_array() && !args.empty() &&
                                blueprint_->add_node(args[0], err);
                return nlohmann::json({{"ok", ok}, {"error", err}});
            });
        runtime_.bind_host("blueprint_update",
            [this](const nlohmann::json & args) {
                std::string err;
                const bool ok = blueprint_ && args.is_array() &&
                                args.size() >= 2 &&
                                blueprint_->update_node(
                                    arg_string(args, 0), args[1], err);
                return nlohmann::json({{"ok", ok}, {"error", err}});
            });
        runtime_.bind_host("blueprint_remove",
            [this](const nlohmann::json & args) {
                std::string err;
                const bool ok = blueprint_ &&
                                blueprint_->remove_node(
                                    arg_string(args, 0), err);
                return nlohmann::json({{"ok", ok}, {"error", err}});
            });
        runtime_.bind_host("blueprint_variables",
            [this](const nlohmann::json &) {
                return blueprint_ ? blueprint_->variables_json()
                                  : nlohmann::json::array();
            });
        runtime_.bind_host("blueprint_var",
            [this](const nlohmann::json & args) {
                const std::string name = arg_string(args, 0);
                if (!blueprint_ || name.empty()) return nlohmann::json("");
                const nlohmann::json vars = blueprint_->variables_json();
                if (vars.is_array()) {
                    for (const auto & v : vars) {
                        if (v.is_object() && v.value("name", "") == name) {
                            return nlohmann::json(v.value("value", ""));
                        }
                    }
                }
                const nlohmann::json builtins = blueprint_->builtins_json();
                if (builtins.is_object() && builtins.contains(name) &&
                    builtins[name].is_string()) {
                    return builtins[name];
                }
                return nlohmann::json("");
            });
        runtime_.bind_host("blueprint_assistant_prompt",
            [this](const nlohmann::json &) {
                if (!blueprint_) return nlohmann::json("");
                const nlohmann::json a = blueprint_->assistant_json();
                return nlohmann::json(a.value("prompt_preview", std::string()));
            });
        runtime_.bind_host("duel_node_inbox",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                nlohmann::json out = nlohmann::json::array();
                std::lock_guard<std::mutex> lock(inbox_mu_);
                auto it = node_inboxes_.find(agent);
                if (it != node_inboxes_.end()) {
                    for (const auto & msg : it->second) out.push_back(msg);
                    it->second.clear();
                }
                return out;
            });
        runtime_.bind_host("requirements_reset",
            [this](const nlohmann::json & args) {
                std::string err;
                const bool ok = requirements_ &&
                                requirements_->reset(arg_string(args, 0), err);
                return nlohmann::json({{"ok", ok},
                                       {"count", requirements_
                                                     ? requirements_->count()
                                                     : 0},
                                       {"error", err}});
            });
        runtime_.bind_host("requirements_import",
            [this](const nlohmann::json & args) {
                std::string err;
                const int count = requirements_
                                      ? requirements_->import_json(
                                            arg_string(args, 0), err)
                                      : 0;
                return nlohmann::json({{"count", count}, {"error", err}});
            });
        runtime_.bind_host("requirements_list",
            [this](const nlohmann::json &) {
                return requirements_ ? requirements_->list_json()
                                     : nlohmann::json::array();
            });
        runtime_.bind_host("requirements_for",
            [this](const nlohmann::json & args) {
                return requirements_
                           ? requirements_->for_agent(arg_string(args, 0))
                           : nlohmann::json::array();
            });
        runtime_.bind_host("requirements_digest",
            [this](const nlohmann::json & args) {
                return nlohmann::json(
                    requirements_ ? requirements_->digest(arg_string(args, 0))
                                  : std::string());
            });
        runtime_.bind_host("requirements_digest_all",
            [this](const nlohmann::json &) {
                return nlohmann::json(
                    requirements_ ? requirements_->digest_all()
                                  : std::string());
            });
        runtime_.bind_host("requirements_count",
            [this](const nlohmann::json &) {
                return nlohmann::json(requirements_ ? requirements_->count()
                                                    : 0);
            });
        runtime_.bind_host("idle_limit",
            [this](const nlohmann::json &) {
                return nlohmann::json(idle_limit_);
            });
        runtime_.bind_host("max_rounds",
            [this](const nlohmann::json &) {
                return nlohmann::json(max_rounds_);
            });
        runtime_.bind_host("target_promotions",
            [this](const nlohmann::json &) {
                return nlohmann::json(target_promotions_);
            });
        runtime_.bind_host("submission_id",
            [this](const nlohmann::json &) {
                return nlohmann::json(submission_id_);
            });
        runtime_.bind_host("context_budget",
            [this](const nlohmann::json &) {
                return nlohmann::json(context_budget_);
            });
        auto slot_spec = [](const nlohmann::json & args,
                            nlohmann::json & spec, std::string & err) {
            if (!args.is_array() || args.empty()) {
                err = "slot spec is missing";
                return false;
            }
            // Accept a JSON object or a JSON string. The string form keeps the
            // NLSay host_call boundary simple for dynamic scripts.
            if (args[0].is_object()) {
                spec = args[0];
                err.clear();
                return true;
            }
            if (args[0].is_string()) {
                spec = nlohmann::json::parse(args[0].get<std::string>(),
                                             nullptr, false);
                if (spec.is_discarded() || !spec.is_object()) {
                    err = "slot spec string is not a JSON object";
                    return false;
                }
                err.clear();
                return true;
            }
            err = "slot spec must be an object or JSON string";
            return false;
        };
        runtime_.bind_host("slot_add",
            [this, slot_spec](const nlohmann::json & args) {
                if (!slot_factory_) return nlohmann::json("error: no slot factory");
                nlohmann::json spec;
                std::string err;
                if (!slot_spec(args, spec, err)) {
                    return nlohmann::json("error: " + err);
                }
                if (!slot_factory_(spec, err)) {
                    return nlohmann::json("error: " + err);
                }
                return nlohmann::json("ok");
            });
        runtime_.bind_host("slot_update",
            [this, slot_spec](const nlohmann::json & args) {
                if (!slot_factory_) return nlohmann::json("error: no slot factory");
                nlohmann::json spec;
                std::string err;
                if (!slot_spec(args, spec, err)) {
                    return nlohmann::json("error: " + err);
                }
                if (!slot_factory_(spec, err)) {
                    return nlohmann::json("error: " + err);
                }
                return nlohmann::json("ok");
            });

        // ---- Slot manager (capability-tier query / acquire) ----
        runtime_.bind_host("manager_state",
            [this](const nlohmann::json &) {
                return slot_manager_ ? slot_manager_->to_json()
                                     : nlohmann::json{{"tiers", nlohmann::json::array()},
                                                      {"endpoints", nlohmann::json::array()},
                                                      {"local", ""}};
            });
        runtime_.bind_host("manager_query",
            [this](const nlohmann::json & args) {
                if (!slot_manager_) return nlohmann::json::array();
                nlohmann::json q = args.is_array() && !args.empty() ? args[0]
                                                                    : nlohmann::json::object();
                if (q.is_string()) {
                    q = nlohmann::json::parse(q.get<std::string>(), nullptr, false);
                }
                if (!q.is_object()) q = nlohmann::json::object();
                runtime::SlotQuery query;
                bool has_tier = false;
                if (q.contains("min_tier")) {
                    const int t = runtime::parse_tier(q["min_tier"], 0);
                    if (t > 0) {
                        query.min_tier = t;
                        has_tier = true;
                    }
                }
                if (q.contains("max_tier")) {
                    const int t = runtime::parse_tier(q["max_tier"], 0);
                    if (t > 0) query.max_tier = t;
                }
                (void) has_tier;
                if (q.contains("id") && q["id"].is_string()) query.id = q["id"];
                if (q.contains("kind") && q["kind"].is_string()) query.kind = q["kind"];
                if (q.contains("tag") && q["tag"].is_string()) query.tag = q["tag"];
                if (q.contains("needs_tools") && q["needs_tools"].is_boolean()) query.needs_tools = q["needs_tools"];
                if (q.contains("needs_vision") && q["needs_vision"].is_boolean()) query.needs_vision = q["needs_vision"];
                if (q.contains("min_context") && q["min_context"].is_number_integer()) query.min_context = q["min_context"];
                if (q.contains("only_available") && q["only_available"].is_boolean()) query.only_available = q["only_available"];
                if (q.contains("include_disabled") && q["include_disabled"].is_boolean()) query.include_disabled = q["include_disabled"];
                nlohmann::json out = nlohmann::json::array();
                for (const auto & info : slot_manager_->query(query)) {
                    out.push_back(info.to_json());
                }
                return out;
            });
        runtime_.bind_host("manager_acquire",
            [this](const nlohmann::json & args) {
                if (!slot_manager_) {
                    return nlohmann::json{{"ok", false}, {"error", "slot manager is not attached"}};
                }
                nlohmann::json a;
                if (args.is_array() && !args.empty()) {
                    if (args[0].is_string()) {
                        a = nlohmann::json::parse(args[0].get<std::string>(), nullptr, false);
                    } else if (args[0].is_object()) {
                        a = args[0];
                    } else if (args[0].is_number_integer()) {
                        a = nlohmann::json{{"min_tier", args[0]}};
                    }
                }
                if (!a.is_object()) a = nlohmann::json::object();
                runtime::SlotAsk ask;
                ask.min_tier = runtime::parse_tier(a.value("min_tier", nlohmann::json()), runtime::kMinTier);
                if (ask.min_tier < runtime::kMinTier) ask.min_tier = runtime::kMinTier;
                if (a.contains("max_tier")) {
                    ask.max_tier = runtime::parse_tier(a["max_tier"], runtime::kMaxTier);
                    if (ask.max_tier <= 0) ask.max_tier = runtime::kMaxTier;
                }
                if (a.contains("preferred_id") && a["preferred_id"].is_string()) ask.preferred_id = a["preferred_id"];
                if (a.contains("endpoint") && a["endpoint"].is_string()) ask.preferred_id = a["endpoint"];
                if (a.contains("strict_preferred") && a["strict_preferred"].is_boolean()) ask.strict_preferred = a["strict_preferred"];
                if (a.contains("needs_tools") && a["needs_tools"].is_boolean()) ask.needs_tools = a["needs_tools"];
                if (a.contains("needs_vision") && a["needs_vision"].is_boolean()) ask.needs_vision = a["needs_vision"];
                if (a.contains("min_context") && a["min_context"].is_number_integer()) ask.min_context = a["min_context"];
                if (a.contains("tag") && a["tag"].is_string()) ask.tag = a["tag"];
                if (a.contains("prefer") && a["prefer"].is_string()) {
                    ask.prefer = a["prefer"].get<std::string>() == "strongest"
                                     ? runtime::TierPreference::Strongest
                                     : runtime::TierPreference::Cheapest;
                }
                if (a.contains("wait_ms") && a["wait_ms"].is_number_integer()) {
                    ask.wait_ms = a["wait_ms"].get<int>();
                }
                if (a.contains("owner") && a["owner"].is_string()) {
                    ask.owner = a["owner"];
                } else {
                    ask.owner = "script";
                }
                ask.cancelled = [this]() { return runtime_.cancelled(); };
                runtime::SlotGrant grant;
                const bool ok = slot_manager_->acquire(ask, grant);
                if (!ok) {
                    return nlohmann::json{{"ok", false}, {"error", grant.error},
                                          {"endpoint_id", ""}, {"tier", 0}};
                }
                {
                    std::lock_guard<std::mutex> lock(grants_mu_);
                    grants_[grant.token] = grant;
                }
                return nlohmann::json{{"ok", true},
                                      {"error", ""},
                                      {"token", grant.token},
                                      {"endpoint_id", grant.endpoint_id},
                                      {"tier", grant.tier},
                                      {"endpoint", grant.endpoint.to_json()}};
            });
        runtime_.bind_host("manager_release",
            [this](const nlohmann::json & args) {
                if (!slot_manager_) return nlohmann::json(false);
                long long token = 0;
                if (args.is_array() && !args.empty()) {
                    if (args[0].is_number_integer()) token = args[0].get<long long>();
                    else if (args[0].is_string()) {
                        try { token = std::stoll(args[0].get<std::string>()); } catch (...) {}
                    } else if (args[0].is_object() && args[0].contains("token") &&
                               args[0]["token"].is_number_integer()) {
                        token = args[0]["token"].get<long long>();
                    }
                }
                if (token <= 0) return nlohmann::json(false);
                runtime::SlotGrant grant;
                bool found = false;
                {
                    std::lock_guard<std::mutex> lock(grants_mu_);
                    auto it = grants_.find((long) token);
                    if (it != grants_.end()) {
                        grant = it->second;
                        grants_.erase(it);
                        found = true;
                    }
                }
                if (!found) return nlohmann::json(false);
                slot_manager_->release(grant);
                return nlohmann::json(true);
            });
        runtime_.bind_host("project_bootstrap",
            [this](const nlohmann::json &) {
                std::string err;
                if (!project().bootstrap(err)) {
                    throw std::runtime_error(err);
                }
                return status_json(project());
            });

        runtime_.bind_host("workspace_alloc",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                if (agent.empty()) {
                    throw std::runtime_error("workspace_alloc(agent_id)");
                }
                const std::string branch = arg_string(args, 1);
                const std::string base = arg_string(args, 2);
                std::string path;
                std::string err;
                if (!project().ensure_workspace(agent, branch, base, path, err)) {
                    throw std::runtime_error(err);
                }
                return nlohmann::json({{"ok", true},
                                       {"agent_id", agent},
                                       {"path", path},
                                       {"branch", branch}});
            });

        runtime_.bind_host("dev_commit",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                int round = 0;
                if (args.is_array() && args.size() > 1) {
                    if (args[1].is_number_integer()) {
                        round = args[1].get<int>();
                    } else if (args[1].is_string()) {
                        round = std::atoi(args[1].get<std::string>().c_str());
                    }
                }
                if (agent.empty()) {
                    return nlohmann::json(
                        {{"ok", false}, {"error", "dev_commit(agent_id)"}});
                }
                std::string commit;
                std::string err;
                bool changed = false;
                if (!project().commit_candidate(agent, round, commit, err,
                                                &changed)) {
                    return nlohmann::json({{"ok", false}, {"error", err}});
                }
                return nlohmann::json({{"ok", true},
                                       {"commit", commit},
                                       {"changed", changed ? 1 : 0}});
            });

        runtime_.bind_host("workspace_path",
            [this](const nlohmann::json & args) {
                return nlohmann::json(project().workspace_for(arg_string(args, 0)));
            });

        runtime_.bind_host("workspace_list",
            [this](const nlohmann::json &) {
                const nlohmann::json status = status_json(project());
                return status.value("workspaces", nlohmann::json::object());
            });

        runtime_.bind_host("workspace_sync",
            [this](const nlohmann::json & args) {
                bool conflict = false;
                bool auto_merged = false;
                std::string err;
                const bool ok = project().sync_workspace(
                    arg_string(args, 0), conflict, err, &auto_merged);
                return nlohmann::json({{"ok", ok},
                                       {"conflict", conflict},
                                       {"auto_merged", auto_merged},
                                       {"error", err}});
            });

        runtime_.bind_host("workspace_reset",
            [this](const nlohmann::json & args) {
                std::string err;
                const bool ok = project().reset_workspace(arg_string(args, 0), err);
                return nlohmann::json({{"ok", ok}, {"error", err}});
            });

        runtime_.bind_host("project_diff",
            [this](const nlohmann::json & args) {
                std::string err;
                const std::string diff =
                    project().diff_for(arg_string(args, 0), err);
                if (!err.empty()) throw std::runtime_error(err);
                return nlohmann::json(diff);
            });

        runtime_.bind_host("project_diff_stat",
            [this](const nlohmann::json & args) {
                std::string err;
                const std::string stat =
                    project().diff_stat_for(arg_string(args, 0), err);
                if (!err.empty()) throw std::runtime_error(err);
                return nlohmann::json(stat);
            });

        runtime_.bind_host("project_diff_base",
            [this](const nlohmann::json & args) {
                std::string err;
                const std::string base =
                    project().diff_base_for(arg_string(args, 0), err);
                if (!err.empty()) throw std::runtime_error(err);
                return nlohmann::json(base);
            });

        // The assistant writes the synthesized tree first; finalize only moves
        // mainline after the NL pre-verify node accepted that exact commit.
        runtime_.bind_host("project_finalize",
            [this](const nlohmann::json & args) {
                const std::string before = arg_string(args, 0);
                const std::string merge_commit = arg_string(args, 1);
                const int round = args.is_array() && args.size() > 2 &&
                                          args[2].is_number()
                                      ? static_cast<int>(args[2].get<double>())
                                      : 0;
                const std::string agent = arg_string(args, 3);
                std::string after;
                std::string tag;
                std::string reason;
                std::string err;
                const bool ok = project().commit_promotion(
                    before, merge_commit, round, agent, after, tag, reason,
                    err);
                if (!after.empty() && after != before) note_mainline_update(agent);
                return nlohmann::json({{"ok", ok},
                                       {"reason", reason},
                                       {"error", err},
                                       {"before", before},
                                       {"after", after},
                                       {"tag", tag}});
            });

        runtime_.bind_host("project_adopt",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                int round = 0;
                if (args.is_array() && args.size() > 1) {
                    if (args[1].is_number_integer()) {
                        round = args[1].get<int>();
                    } else if (args[1].is_string()) {
                        round = std::atoi(args[1].get<std::string>().c_str());
                    }
                }
                const std::string message =
                    args.is_array() && args.size() > 2 && args[2].is_string()
                        ? args[2].get<std::string>()
                        : std::string();
                std::string before;
                {
                    std::string err0;
                    before = project().mainline_commit(err0);
                }
                std::string after;
                std::string tag;
                std::string reason;
                std::string err;
                const bool ok = project().adopt_candidate(
                    agent, round, message, after, tag, reason, err);
                if (!after.empty() && after != before) note_mainline_update(agent);
                return nlohmann::json({{"ok", ok},
                                       {"reason", reason},
                                       {"error", err},
                                       {"before", before},
                                       {"after", after},
                                       {"tag", tag}});
            });

        runtime_.bind_host("project_mainline_exists",
            [this](const nlohmann::json &) {
                std::string err;
                const bool exists = project().mainline_has_content(err);
                if (!err.empty()) throw std::runtime_error(err);
                return nlohmann::json(exists);
            });

        runtime_.bind_host("workspace_copy",
            [this](const nlohmann::json & args) {
                std::string err;
                const bool ok = project().copy_candidate(
                    arg_string(args, 0), arg_string(args, 1), err);
                return nlohmann::json({{"ok", ok}, {"error", err}});
            });

        runtime_.bind_host("project_synthesis_prepare",
            [this](const nlohmann::json &) {
                std::string before;
                std::string path;
                std::string err;
                const bool ok =
                    project().prepare_synthesis(before, path, err);
                return nlohmann::json({{"ok", ok},
                                       {"before", before},
                                       {"path", path},
                                       {"error", err}});
            });

        runtime_.bind_host("project_synthesis_commit",
            [this](const nlohmann::json & args) {
                const std::string before = arg_string(args, 0);
                const int round = args.is_array() && args.size() > 1 &&
                                          args[1].is_number()
                                      ? static_cast<int>(args[1].get<double>())
                                      : 0;
                const std::string message =
                    args.is_array() && args.size() > 2 && args[2].is_string()
                        ? args[2].get<std::string>()
                        : "assistant synthesis round " +
                              std::to_string(round);
                std::string commit;
                std::string reason;
                std::string err;
                const bool ok = project().commit_synthesis(
                    before, round, message, commit, reason, err);
                return nlohmann::json({{"ok", ok},
                                       {"commit", commit},
                                       {"reason", reason},
                                       {"error", err}});
            });

        // Run the repository's standard fast test-suite entry point
        // (tests/run.cmd) inside a workspace. scope is an agent id or
        // "@synthesis" (after project_synthesis_prepare). The suite is the
        // generic direct-interface fast validation gate used by developer,
        // evaluation and merge steps for any kind of deliverable.
        runtime_.bind_host("project_run_tests",
            [this](const nlohmann::json & args) {
                const std::string scope = arg_string(args, 0);
                std::string path = project().workspace_for(scope);
                if (path.empty() && (scope == "@synthesis" || scope == "synthesis")) {
                    path = project().synthesis_workspace();
                }
                if (path.empty()) {
                    return nlohmann::json{{"ok", false},
                                          {"exists", false},
                                          {"exit_code", -1},
                                          {"timed_out", false},
                                          {"output", "unknown workspace: " + scope}};
                }
                std::error_code ec;
                const auto runner = std::filesystem::u8path(path) /
                                    "tests" / "run.cmd";
                if (!std::filesystem::exists(runner, ec)) {
                    return nlohmann::json{
                        {"ok", false},
                        {"exists", false},
                        {"exit_code", -1},
                        {"timed_out", false},
                        {"output", "missing tests/run.cmd in " + path}};
                }
                tools::Context ctx(path);
                const std::string result = tools::run_command_cap(
                    ctx, "tests\\run.cmd", 120000, 48 * 1024);
                const std::string head = result.substr(0, result.find('\n'));
                const bool timed_out =
                    head.rfind("[TIMEOUT", 0) == 0 || head.rfind("[CANCELLED", 0) == 0;
                int code = -1;
                if (head.rfind("[exit code ", 0) == 0) {
                    const size_t b = head.rfind(' ') + 1;
                    const size_t e = head.find(']', b);
                    if (e != std::string::npos) {
                        try { code = std::stoi(head.substr(b, e - b)); } catch (...) {}
                    }
                }
                const bool ok = !timed_out && code == 0;
                return nlohmann::json{{"ok", ok},
                                      {"exists", true},
                                      {"exit_code", code},
                                      {"timed_out", timed_out},
                                      {"output", result}};
            });

        // Run the bounded headless browser smoke check on the workspace's
        // HTML deliverable (if any). Iteration completion and merge completion
        // call this; evaluation/overwrite stages do not re-run tests.
        runtime_.bind_host("project_run_smoke",
            [this](const nlohmann::json & args) {
                const std::string scope = arg_string(args, 0);
                std::string path = project().workspace_for(scope);
                if (path.empty() && (scope == "@synthesis" || scope == "synthesis")) {
                    path = project().synthesis_workspace();
                }
                if (path.empty()) {
                    return nlohmann::json{{"ok", false},
                                          {"applicable", false},
                                          {"exit_code", -1},
                                          {"output", "unknown workspace: " + scope}};
                }
                std::error_code ec;
                const std::filesystem::path root = std::filesystem::u8path(path);
                std::vector<std::filesystem::path> htmls;
                std::filesystem::recursive_directory_iterator it(
                    root, std::filesystem::directory_options::skip_permission_denied, ec);
                std::filesystem::recursive_directory_iterator end;
                if (!ec) {
                    for (; it != end; it.increment(ec)) {
                        if (ec) break;
                        const auto & entry = *it;
                        const std::string name = entry.path().filename().u8string();
                        if (entry.is_directory(ec)) {
                            if (name == ".git" || name == ".turbo-agent" ||
                                name == "tests" || name == "node_modules" ||
                                name == "__pycache__" || name == "build") {
                                it.disable_recursion_pending();
                            }
                            continue;
                        }
                        std::string ext = entry.path().extension().u8string();
                        for (char & c : ext) {
                            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        }
                        if (ext == ".html" || ext == ".htm") htmls.push_back(entry.path());
                    }
                }
                if (htmls.empty()) {
                    return nlohmann::json{{"ok", true},
                                          {"applicable", false},
                                          {"exit_code", 0},
                                          {"output", "no html deliverable; smoke not applicable"}};
                }
                std::sort(htmls.begin(), htmls.end(),
                          [](const std::filesystem::path & a,
                             const std::filesystem::path & b) {
                              if (a.parent_path() != b.parent_path()) {
                                  return a.parent_path().string().size() <
                                         b.parent_path().string().size();
                              }
                              return a.string().size() < b.string().size();
                          });
                const auto deliverable = htmls.front();
                const auto tool = std::filesystem::absolute(
                    std::filesystem::u8path(script_dir_) / "web_smoke.cjs", ec);
                if (ec || !std::filesystem::exists(tool, ec)) {
                    return nlohmann::json{{"ok", false},
                                          {"applicable", true},
                                          {"exit_code", -1},
                                          {"output", "web_smoke.cjs not found"}};
                }
                const std::string cmd = [&]() {
                    std::string c = "node \"" + tool.u8string() + "\" \"" +
                                    deliverable.u8string() + "\"";
                    const auto features = root / "tests" / "features.json";
                    std::error_code fec;
                    if (std::filesystem::exists(features, fec)) {
                        c += " --features \"" +
                             std::filesystem::absolute(features, fec).u8string() +
                             "\"";
                    }
                    return c;
                }();
                tools::Context ctx(path);
                const std::string result = tools::run_command_cap(ctx, cmd, 120000, 32 * 1024);
                const std::string head = result.substr(0, result.find(static_cast<char>(10)));
                const bool timed_out =
                    head.rfind("[TIMEOUT", 0) == 0 || head.rfind("[CANCELLED", 0) == 0;
                int code = -1;
                if (head.rfind("[exit code ", 0) == 0) {
                    const size_t b = head.rfind(' ') + 1;
                    const size_t e = head.find(']', b);
                    if (e != std::string::npos) {
                        try { code = std::stoi(head.substr(b, e - b)); } catch (...) {}
                    }
                }
                const bool ok = !timed_out && code == 0;
                return nlohmann::json{{"ok", ok},
                                      {"applicable", true},
                                      {"exit_code", code},
                                      {"deliverable", deliverable.u8string()},
                                      {"output", result}};
            });

        // Forward-only functional contract: every active feature probe in the
        // compared manifests (e.g. "mainline", a peer agent) must still exist
        // and be active in `scope`'s tests/features.json.
        runtime_.bind_host("project_features_check",
            [this](const nlohmann::json & args) {
                const std::string scope = arg_string(args, 0);
                std::vector<std::string> compare;
                if (args.is_array() && args.size() > 1) {
                    if (args[1].is_string()) {
                        compare.push_back(args[1].get<std::string>());
                    } else if (args[1].is_array()) {
                        for (const auto & c : args[1]) {
                            if (c.is_string()) compare.push_back(c.get<std::string>());
                        }
                    }
                }
                if (compare.empty()) compare.push_back("mainline");
                std::map<std::string, std::string> target;
                bool target_present = false;
                std::string ferr;
                if (!read_features_scope(scope, target, target_present, ferr)) {
                    return nlohmann::json{{"ok", false},
                                          {"applicable", false},
                                          {"error", ferr},
                                          {"missing", nlohmann::json::array()}};
                }
                if (!target_present) {
                    nlohmann::json missing = nlohmann::json::array();
                    bool any_compare_present = false;
                    for (const auto & cscope : compare) {
                        std::map<std::string, std::string> other;
                        bool other_present = false;
                        std::string oerr;
                        if (!read_features_scope(cscope, other, other_present,
                                                 oerr)) {
                            continue;
                        }
                        if (!other_present) continue;
                        any_compare_present = true;
                        for (const auto & kv : other) {
                            missing.push_back(cscope + ":" + kv.first);
                        }
                    }
                    if (!any_compare_present) {
                        return nlohmann::json{{"ok", true},
                                              {"applicable", false},
                                              {"error", ""},
                                              {"missing", nlohmann::json::array()},
                                              {"target_count", 0}};
                    }
                    return nlohmann::json{{"ok", false},
                                          {"applicable", true},
                                          {"error", "target feature manifest tests/features.json is missing"},
                                          {"missing", missing},
                                          {"target_count", 0}};
                }
                nlohmann::json missing = nlohmann::json::array();
                nlohmann::json compared = nlohmann::json::array();
                int compared_count = 0;
                for (const auto & cscope : compare) {
                    std::map<std::string, std::string> other;
                    bool other_present = false;
                    std::string oerr;
                    if (!read_features_scope(cscope, other, other_present, oerr)) {
                        missing.push_back(cscope + ":<unreadable>");
                        continue;
                    }
                    if (!other_present) continue;
                    compared.push_back(cscope);
                    for (const auto & kv : other) {
                        if (!target.count(kv.first)) {
                            missing.push_back(cscope + ":" + kv.first);
                        }
                        ++compared_count;
                    }
                }
                return nlohmann::json{{"ok", missing.empty()},
                                      {"applicable", true},
                                      {"error", ""},
                                      {"missing", missing},
                                      {"target_count", (int) target.size()},
                                      {"compared", compared},
                                      {"compared_count", compared_count}};
            });

        runtime_.bind_host("project_status",
            [this](const nlohmann::json &) { return status_json(project()); });
        runtime_.bind_host("project_rollback",
            [this](const nlohmann::json & args) {
                std::string err;
                const bool ok = project().rollback_mainline(
                    arg_string(args, 0), arg_string(args, 1), err);
                return nlohmann::json({{"ok", ok}, {"error", err}});
            });

        // ---- Developer loop coordination: mainline lock, waiter/pair
        // rendezvous, pair report exchange and run statistics. ----
        runtime_.bind_host("duel_acquire_or_pair",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                std::unique_lock<std::mutex> lock(coord_mu_);
                auto single_developer = [this]() {
                    if (!blueprint_) return false;
                    const nlohmann::json nodes = blueprint_->nodes_json();
                    if (!nodes.is_array()) return false;
                    int enabled = 0;
                    for (const auto & node : nodes) {
                        if (node.is_object() && node.value("enabled", true)) {
                            ++enabled;
                        }
                    }
                    return enabled <= 1;
                };
                while (true) {
                    if (should_stop_locked()) {
                        if (waiter_ == agent) waiter_.clear();
                        waiter_results_.erase(agent);
                        return nlohmann::json{{"action", "stop"},
                                              {"peer", ""},
                                              {"pair_id", ""}};
                    }
                    auto result_it = waiter_results_.find(agent);
                    if (result_it != waiter_results_.end()) {
                        nlohmann::json result = result_it->second;
                        waiter_results_.erase(result_it);
                        return result;
                    }
                    std::string ml_err;
                    const bool has_ml = project().mainline_has_content(ml_err);
                    const bool mainline_exists = has_ml || !ml_err.empty();
                    // Only the very first empty-mainline adoption may take the
                    // mainline lock directly. Every later mainline attempt must
                    // come after a completed pair review (mainline_try_lock).
                    if (!mainline_exists && lock_owner_.empty()) {
                        if (waiter_ == agent) waiter_.clear();
                        lock_owner_ = agent;
                        coord_cv_.notify_all();
                        return nlohmann::json{{"action", "initial_mainline"},
                                              {"peer", ""},
                                              {"pair_id", ""}};
                    }
                    // A single-developer blueprint has no possible pair.
                    if (mainline_exists && single_developer() &&
                        lock_owner_.empty()) {
                        if (waiter_ == agent) waiter_.clear();
                        lock_owner_ = agent;
                        coord_cv_.notify_all();
                        return nlohmann::json{{"action", "mainline"},
                                              {"peer", ""},
                                              {"pair_id", ""}};
                    }
                    if (!waiter_.empty() && waiter_ != agent) {
                        const std::string other = waiter_;
                        waiter_.clear();
                        ++pair_counter_;
                        const std::string pid = unique_id_locked("pair");
                        pairs_[pid] = PairState{other, agent, {}};
                        waiter_results_[other] = nlohmann::json{
                            {"action", "pair"},
                            {"peer", agent},
                            {"pair_id", pid},
                            {"evaluator", other}};
                        coord_cv_.notify_all();
                        return nlohmann::json{{"action", "pair"},
                                              {"peer", other},
                                              {"pair_id", pid},
                                              {"evaluator", other}};
                    }
                    waiter_ = agent;
                    coord_cv_.wait_for(lock, std::chrono::milliseconds(100));
                }
            });

        runtime_.bind_host("mainline_try_lock",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                std::lock_guard<std::mutex> lock(coord_mu_);
                if (should_stop_locked()) {
                    return nlohmann::json{{"ok", false}, {"stop", true}};
                }
                // Called only after a pair review has selected the preferred
                // agent. A waiting pair candidate does not block this lock.
                if (lock_owner_.empty()) {
                    if (waiter_ == agent) waiter_.clear();
                    lock_owner_ = agent;
                    coord_cv_.notify_all();
                    return nlohmann::json{{"ok", true}, {"stop", false}};
                }
                return nlohmann::json{{"ok", false}, {"stop", false}};
            });

        runtime_.bind_host("mainline_unlock",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                std::lock_guard<std::mutex> lock(coord_mu_);
                if (lock_owner_ != agent) {
                    return nlohmann::json{{"ok", false},
                                          {"error", "not the mainline lock owner"}};
                }
                // Never hand the mainline directly to a waiter: a waiter is
                // waiting for a pair review, not for a mainline slot.
                lock_owner_.clear();
                coord_cv_.notify_all();
                return nlohmann::json{{"ok", true}, {"error", ""}};
            });

        runtime_.bind_host("duel_store_report",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                int round = 0;
                if (args.is_array() && args.size() > 1) {
                    if (args[1].is_number_integer()) round = args[1].get<int>();
                    else if (args[1].is_string()) round = std::atoi(args[1].get<std::string>().c_str());
                }
                const std::string text = arg_string(args, 2);
                std::lock_guard<std::mutex> lock(coord_mu_);
                reports_[agent] = nlohmann::json{{"round", round}, {"text", text}};
                return nlohmann::json(true);
            });

        runtime_.bind_host("duel_get_report",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                std::lock_guard<std::mutex> lock(coord_mu_);
                auto it = reports_.find(agent);
                if (it == reports_.end()) {
                    return nlohmann::json{{"round", -1}, {"text", ""}};
                }
                return it->second;
            });

        runtime_.bind_host("duel_pair_preferred",
            [this](const nlohmann::json & args) {
                const std::string a = arg_string(args, 0);
                const std::string b = arg_string(args, 1);
                std::lock_guard<std::mutex> lock(coord_mu_);
                const long long ua = agent_updates_.count(a) ? agent_updates_[a] : 0;
                const long long ub = agent_updates_.count(b) ? agent_updates_[b] : 0;
                if (ua != ub) return nlohmann::json(ua < ub ? a : b);
                const long long aa = agent_attempts_.count(a) ? agent_attempts_[a] : 0;
                const long long ab = agent_attempts_.count(b) ? agent_attempts_[b] : 0;
                if (aa != ab) return nlohmann::json(aa < ab ? a : b);
                return nlohmann::json(a < b ? a : b);
            });

        runtime_.bind_host("duel_pair_publish",
            [this](const nlohmann::json & args) {
                const std::string pair_id = arg_string(args, 0);
                const std::string agent = arg_string(args, 1);
                const std::string partner_advice = arg_string(args, 2);
                const std::string shared_report = arg_string(args, 3);
                std::lock_guard<std::mutex> lock(coord_mu_);
                auto it = pairs_.find(pair_id);
                if (it == pairs_.end()) {
                    return nlohmann::json{{"ok", false}, {"error", "unknown pair_id"}};
                }
                PairState & pair = it->second;
                if (pair.a != agent && pair.b != agent) {
                    return nlohmann::json{{"ok", false}, {"error", "not a pair member"}};
                }
                pair.payload = nlohmann::json{{"ok", true},
                                              {"advice", partner_advice},
                                              {"shared_report", shared_report},
                                              {"published_by", agent}};
                pair.published = true;
                coord_cv_.notify_all();
                return nlohmann::json{{"ok", true}};
            });

        runtime_.bind_host("duel_pair_wait",
            [this](const nlohmann::json & args) {
                const std::string pair_id = arg_string(args, 0);
                const std::string agent = arg_string(args, 1);
                std::unique_lock<std::mutex> lock(coord_mu_);
                while (true) {
                    if (should_stop_locked()) {
                        return nlohmann::json{{"ok", false},
                                              {"error", "stopped"},
                                              {"advice", ""},
                                              {"shared_report", ""}};
                    }
                    auto it = pairs_.find(pair_id);
                    if (it == pairs_.end()) {
                        return nlohmann::json{{"ok", false},
                                              {"error", "unknown pair_id"},
                                              {"advice", ""},
                                              {"shared_report", ""}};
                    }
                    PairState & pair = it->second;
                    if (pair.a != agent && pair.b != agent) {
                        return nlohmann::json{{"ok", false},
                                              {"error", "not a pair member"},
                                              {"advice", ""},
                                              {"shared_report", ""}};
                    }
                    if (pair.published) return pair.payload;
                    coord_cv_.wait_for(lock, std::chrono::milliseconds(100));
                }
            });

        runtime_.bind_host("duel_pair_exchange",
            [this](const nlohmann::json & args) {
                const std::string pair_id = arg_string(args, 0);
                const std::string agent = arg_string(args, 1);
                const std::string verdict = arg_string(args, 2);
                const std::string advice = arg_string(args, 3);
                std::unique_lock<std::mutex> lock(coord_mu_);
                auto it = pairs_.find(pair_id);
                if (it == pairs_.end()) {
                    return nlohmann::json{{"ok", false},
                                          {"peer_agent", ""},
                                          {"peer_verdict", ""},
                                          {"peer_advice", ""},
                                          {"preferred_agent", ""},
                                          {"error", "unknown pair_id"}};
                }
                PairState & pair = it->second;
                pair.data[agent] = nlohmann::json{
                    {"verdict", verdict}, {"advice", advice}};
                coord_cv_.notify_all();
                while (pair.data.size() < 2) {
                    if (should_stop_locked()) {
                        return nlohmann::json{{"ok", false},
                                              {"peer_agent", ""},
                                              {"peer_verdict", ""},
                                              {"peer_advice", ""},
                                              {"preferred_agent", ""},
                                              {"error", "stopped"}};
                    }
                    coord_cv_.wait_for(lock, std::chrono::milliseconds(100));
                }
                const std::string peer = pair.a == agent ? pair.b : pair.a;
                const auto & pd = pair.data[peer];
                // Fairness: after a pair finishes, the peer with fewer
                // mainline updates/attempts gets the mainline-lock priority,
                // unless one side is FULL_LOSS (then the winner/mixed side
                // proceeds to mainline).
                const std::string va = pair.data[pair.a].value("verdict", "");
                const std::string vb = pair.data[pair.b].value("verdict", "");
                const bool a_loss = va == "FULL_LOSS";
                const bool b_loss = vb == "FULL_LOSS";
                std::string preferred = pair.a;
                if (a_loss != b_loss) {
                    preferred = a_loss ? pair.b : pair.a;
                } else {
                    const long long ua = agent_updates_.count(pair.a)
                                             ? agent_updates_[pair.a]
                                             : 0;
                    const long long ub = agent_updates_.count(pair.b)
                                             ? agent_updates_[pair.b]
                                             : 0;
                    if (ub < ua) {
                        preferred = pair.b;
                    } else if (ub == ua) {
                        const long long aa = agent_attempts_.count(pair.a)
                                                 ? agent_attempts_[pair.a]
                                                 : 0;
                        const long long ab = agent_attempts_.count(pair.b)
                                                 ? agent_attempts_[pair.b]
                                                 : 0;
                        if (ab < aa || (ab == aa && pair.b < pair.a)) {
                            preferred = pair.b;
                        }
                    }
                }
                return nlohmann::json{{"ok", true},
                                      {"peer_agent", peer},
                                      {"peer_verdict", pd.value("verdict", "")},
                                      {"peer_advice", pd.value("advice", "")},
                                      {"preferred_agent", preferred},
                                      {"error", ""}};
            });

        runtime_.bind_host("duel_should_stop",
            [this](const nlohmann::json &) {
                std::lock_guard<std::mutex> lock(coord_mu_);
                return nlohmann::json(should_stop_locked());
            });

        // ---- Blueprint dependency scheduling: a node with `after` or
        // run_mode=sequential waits until each enabled prerequisite has
        // completed its first iteration (or exited), so persistent developer
        // loops still respect the configured interaction order. ----
        runtime_.bind_host("duel_wait_deps",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                std::vector<std::string> deps;
                if (blueprint_ && !agent.empty()) {
                    const nlohmann::json nodes = blueprint_->nodes_json();
                    if (nodes.is_array()) {
                        bool target_found = false;
                        std::vector<std::string> earlier_enabled;
                        for (const auto & node : nodes) {
                            if (!node.is_object()) continue;
                            const std::string id = node.value("id", "");
                            const bool enabled =
                                !node.contains("enabled") ||
                                !node["enabled"].is_boolean() ||
                                node["enabled"].get<bool>();
                            if (id == agent) {
                                target_found = true;
                                const bool sequential =
                                    node.value("run_mode", "parallel") ==
                                    "sequential";
                                if (sequential) {
                                    for (const auto & e : earlier_enabled) {
                                        if (std::find(deps.begin(), deps.end(),
                                                      e) == deps.end()) {
                                            deps.push_back(e);
                                        }
                                    }
                                }
                                if (node.contains("after") &&
                                    node["after"].is_array()) {
                                    for (const auto & dep : node["after"]) {
                                        if (!dep.is_string()) continue;
                                        const std::string dd =
                                            dep.get<std::string>();
                                        if (dd != agent &&
                                            std::find(deps.begin(),
                                                      deps.end(),
                                                      dd) == deps.end()) {
                                            deps.push_back(dd);
                                        }
                                    }
                                }
                                break;
                            }
                            if (enabled) earlier_enabled.push_back(id);
                        }
                        if (!target_found) deps.clear();
                        // Disabled/unknown prerequisites are treated as ready;
                        // only enabled nodes are ever going to signal.
                        std::vector<std::string> live;
                        for (const auto & d : deps) {
                            for (const auto & node : nodes) {
                                if (node.is_object() &&
                                    node.value("id", "") == d) {
                                    const bool enabled =
                                        !node.contains("enabled") ||
                                        !node["enabled"].is_boolean() ||
                                        node["enabled"].get<bool>();
                                    if (enabled) live.push_back(d);
                                    break;
                                }
                            }
                        }
                        deps = std::move(live);
                    }
                }
                if (deps.empty() || runtime_.cancelled()) {
                    return nlohmann::json(deps.empty());
                }
                std::unique_lock<std::mutex> lock(coord_mu_);
                while (true) {
                    if (should_stop_locked()) return nlohmann::json(false);
                    bool ready = true;
                    for (const auto & d : deps) {
                        auto it = node_iterations_.find(d);
                        if (it == node_iterations_.end() || it->second < 1) {
                            ready = false;
                            break;
                        }
                    }
                    if (ready) return nlohmann::json(true);
                    coord_cv_.wait_for(lock, std::chrono::milliseconds(100));
                }
            });
        runtime_.bind_host("duel_node_iteration_done",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                int round = 0;
                if (args.is_array() && args.size() > 1) {
                    if (args[1].is_number_integer()) {
                        round = args[1].get<int>();
                    } else if (args[1].is_string()) {
                        round = std::atoi(args[1].get<std::string>().c_str());
                    }
                }
                std::lock_guard<std::mutex> lock(coord_mu_);
                if (!agent.empty()) {
                    const int n = round + 1;
                    if (n > node_iterations_[agent]) node_iterations_[agent] = n;
                }
                coord_cv_.notify_all();
                return nlohmann::json(true);
            });
        runtime_.bind_host("duel_node_exited",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                std::lock_guard<std::mutex> lock(coord_mu_);
                if (!agent.empty() && node_iterations_[agent] < 1) {
                    node_iterations_[agent] = 1;
                }
                coord_cv_.notify_all();
                return nlohmann::json(true);
            });

        runtime_.bind_host("duel_stats",
            [this](const nlohmann::json &) {
                std::lock_guard<std::mutex> lock(coord_mu_);
                return coord_stats_locked();
            });

        runtime_.bind_host("duel_note_iteration",
            [this](const nlohmann::json &) {
                long long n = 0;
                {
                    std::lock_guard<std::mutex> lock(coord_mu_);
                    ++dev_iterations_;
                    n = dev_iterations_;
                }
                if (blueprint_) {
                    blueprint_->set_builtin("round", std::to_string(n));
                }
                return nlohmann::json(n);
            });

        runtime_.bind_host("duel_note_attempt",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                std::lock_guard<std::mutex> lock(coord_mu_);
                ++mainline_attempts_;
                if (!agent.empty()) ++agent_attempts_[agent];
                return nlohmann::json(mainline_attempts_);
            });

        runtime_.bind_host("duel_note_no_update",
            [this](const nlohmann::json &) {
                std::lock_guard<std::mutex> lock(coord_mu_);
                ++idle_failures_;
                coord_cv_.notify_all();
                return nlohmann::json(idle_failures_);
            });

        runtime_.bind_host("duel_note_merge_failure",
            [this](const nlohmann::json &) {
                std::lock_guard<std::mutex> lock(coord_mu_);
                ++merge_failures_;
                ++idle_failures_;
                coord_cv_.notify_all();
                return nlohmann::json(coord_stats_locked());
            });

        runtime_.bind_host("duel_fail",
            [this](const nlohmann::json & args) {
                std::lock_guard<std::mutex> lock(coord_mu_);
                stop_requested_ = true;
                stop_reason_ = arg_string(args, 0);
                coord_cv_.notify_all();
                return nlohmann::json(true);
            });

        runtime_.bind_host("duel_unique",
            [this](const nlohmann::json & args) {
                const std::string prefix = arg_string(args, 0);
                std::lock_guard<std::mutex> lock(coord_mu_);
                return nlohmann::json(unique_id_locked(prefix));
            });

        runtime_.bind_host("duel_tool_path",
            [this](const nlohmann::json & args) {
                const std::string name = arg_string(args, 0);
                if (name.empty() || name.front() == '/' ||
                    name.find("..") != std::string::npos ||
                    name.find(':') != std::string::npos ||
                    name.find('\\') != std::string::npos) {
                    return nlohmann::json("");
                }
                std::error_code ec;
                const auto p = std::filesystem::absolute(
                    std::filesystem::u8path(script_dir_) / std::filesystem::u8path(name), ec);
                if (ec) return nlohmann::json("");
                if (!std::filesystem::exists(p, ec)) return nlohmann::json("");
                return nlohmann::json(p.lexically_normal().u8string());
            });

        runtime_.bind_host("script_source",
            [this](const nlohmann::json & args) {
                const std::string name = arg_string(args, 0);
                if (name.empty() || name.front() == '/' ||
                    name.find("..") != std::string::npos ||
                    name.find(':') != std::string::npos ||
                    name.find('\\') != std::string::npos) {
                    throw std::runtime_error("invalid script name: " + name);
                }
                std::string err;
                const std::string source =
                    read_text(std::filesystem::u8path(script_dir_) / name, err);
                if (!err.empty()) throw std::runtime_error(err);
                return nlohmann::json(source);
            });

        runtime_.bind_host("str_replace",
            [](const nlohmann::json & args) {
                return nlohmann::json(replace_all(arg_string(args, 0),
                                                 arg_string(args, 1),
                                                 arg_string(args, 2)));
            });

        runtime_.bind_host("str_contains",
            [](const nlohmann::json & args) {
                return nlohmann::json(arg_string(args, 0).find(arg_string(args, 1)) !=
                                      std::string::npos);
            });

        runtime_.bind_host("str_find",
            [](const nlohmann::json & args) {
                const size_t pos =
                    arg_string(args, 0).find(arg_string(args, 1));
                return nlohmann::json(pos == std::string::npos
                                          ? -1
                                          : static_cast<int64_t>(pos));
            });

        runtime_.bind_host("str_substr",
            [](const nlohmann::json & args) {
                const std::string text = arg_string(args, 0);
                const int64_t start =
                    args.is_array() && args.size() > 1 && args[1].is_number()
                        ? args[1].get<int64_t>()
                        : 0;
                const int64_t len =
                    args.is_array() && args.size() > 2 && args[2].is_number()
                        ? args[2].get<int64_t>()
                        : static_cast<int64_t>(text.size());
                if (start < 0 || start >= static_cast<int64_t>(text.size())) {
                    return nlohmann::json(std::string());
                }
                const size_t b = static_cast<size_t>(start);
                const size_t n =
                    len < 0 ? std::string::npos : static_cast<size_t>(len);
                return nlohmann::json(text.substr(b, n));
            });

        runtime_.bind_host("str_len",
            [](const nlohmann::json & args) {
                return nlohmann::json(static_cast<int64_t>(
                    arg_string(args, 0).size()));
            });

        runtime_.bind_host("str_find_any",
            [](const nlohmann::json & args) {
                const std::string text = arg_string(args, 0);
                std::string best;
                size_t best_pos = std::string::npos;
                if (args.is_array() && args.size() > 1 && args[1].is_array()) {
                    for (const auto & item : args[1]) {
                        if (!item.is_string()) continue;
                        const std::string needle = item.get<std::string>();
                        if (needle.empty()) continue;
                        const size_t pos = text.find(needle);
                        if (pos != std::string::npos &&
                            (best_pos == std::string::npos || pos < best_pos)) {
                            best = needle;
                            best_pos = pos;
                        }
                    }
                }
                return nlohmann::json(best);
            });

        // Generic suffix helper: return the text after the LAST occurrence of
        // `marker`, or "" when the marker is absent. Scripts use it to read a
        // final verdict line without policy living in C++.
        runtime_.bind_host("str_after_last",
            [](const nlohmann::json & args) {
                const std::string text = arg_string(args, 0);
                const std::string marker = arg_string(args, 1);
                if (marker.empty()) return nlohmann::json(text);
                const size_t pos = text.rfind(marker);
                if (pos == std::string::npos) {
                    return nlohmann::json(std::string());
                }
                return nlohmann::json(text.substr(pos + marker.size()));
            });

        // Exact-token suffix helper: after the LAST `marker`, skip whitespace
        // and return the first [A-Za-z0-9_-] token. Scripts use this to parse
        // WINNER=/VERDICT= without substring false positives ("NOT KEEP",
        // "ab" matching "a", or echoing the instruction text).
        // Return the first line after the LAST `marker`; used for a
        // one-line mutable secondary-plan update without inventing a parser.
        runtime_.bind_host("str_line_after_last",
            [](const nlohmann::json & args) {
                const std::string text = arg_string(args, 0);
                const std::string marker = arg_string(args, 1);
                if (marker.empty()) return nlohmann::json(std::string());
                const size_t pos = text.rfind(marker);
                if (pos == std::string::npos) {
                    return nlohmann::json(std::string());
                }
                size_t begin = pos + marker.size();
                while (begin < text.size() &&
                       (text[begin] == ' ' || text[begin] == '\t')) {
                    ++begin;
                }
                size_t end = begin;
                while (end < text.size() && text[end] != '\n' &&
                       text[end] != '\r') {
                    ++end;
                }
                return nlohmann::json(text.substr(begin, end - begin));
            });

        runtime_.bind_host("str_token_after_last",
            [](const nlohmann::json & args) {
                const std::string text = arg_string(args, 0);
                const std::string marker = arg_string(args, 1);
                if (marker.empty()) return nlohmann::json(std::string());
                const size_t pos = text.rfind(marker);
                if (pos == std::string::npos) {
                    return nlohmann::json(std::string());
                }
                size_t i = pos + marker.size();
                while (i < text.size() &&
                       std::isspace(static_cast<unsigned char>(text[i]))) {
                    ++i;
                }
                size_t begin = i;
                while (i < text.size()) {
                    const unsigned char c = static_cast<unsigned char>(text[i]);
                    if (!std::isalnum(c) && text[i] != '_' && text[i] != '-') {
                        break;
                    }
                    ++i;
                }
                return nlohmann::json(text.substr(begin, i - begin));
            });
    }

    void tick_once() {
        if (!loaded_.load()) return;
        try {
            (void) runtime_.run_agent("assistant", "__tick__");
        } catch (...) {
            // periodic checks must not terminate the service
        }
    }

    void start() {
        if (running_.exchange(true)) return;
        worker_ = std::thread([this] {
            while (running_.load()) {
                tick_once();
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(tick_ms_ > 0 ? tick_ms_ : 5000));
            }
        });
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (worker_.joinable()) worker_.join();
    }

    say::Runtime & runtime_;
    std::string script_dir_;
    std::string run_dir_;
    int tick_ms_ = 5000;
    DuelProject * project_ = nullptr;
    BlueprintStore * blueprint_ = nullptr;
    std::unique_ptr<BlueprintStore> owned_blueprint_;
    std::unique_ptr<RequirementStore> requirements_;
    SayDuelService::SlotFactory slot_factory_;
    std::shared_ptr<runtime::SlotManager> slot_manager_;
    std::mutex grants_mu_;
    std::map<long, runtime::SlotGrant> grants_;
    std::mutex inbox_mu_;
    std::map<std::string, std::vector<std::string>> node_inboxes_;

    // Cross-agent coordination state: one mainline lock (serializes all
    // mainline comparisons/merges), one waiter, and pair rendezvous records.
    std::mutex coord_mu_;
    std::condition_variable coord_cv_;
    std::string lock_owner_;
    std::string waiter_;
    std::map<std::string, nlohmann::json> waiter_results_;
    std::map<std::string, PairState> pairs_;
    std::map<std::string, nlohmann::json> reports_;
    long long pair_counter_ = 0;
    long long uid_counter_ = 0;
    long long mainline_updates_ = 0;
    long long dev_iterations_ = 0;
    long long mainline_attempts_ = 0;
    std::map<std::string, long long> agent_updates_;
    std::map<std::string, long long> agent_attempts_;
    // Blueprint dependency scheduling: completed iteration count per enabled
    // developer node (protected by coord_mu_).
    std::map<std::string, int> node_iterations_;
    long long merge_failures_ = 0;
    long long idle_failures_ = 0;
    bool stop_requested_ = false;
    std::string stop_reason_;
    int idle_limit_ = 0;
    int max_rounds_ = 0;
    int target_promotions_ = 0;
    int context_budget_ = 0;
    unsigned long long submission_id_ = 0;
    std::string assistant_source_;
    std::atomic<bool> loaded_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

SayDuelService::SayDuelService(say::Runtime & runtime, std::string script_dir,
                               std::string run_dir, int tick_ms,
                               DuelProject * project, BlueprintStore * blueprint)
    : impl_(std::make_unique<Impl>(runtime, std::move(script_dir),
                                   std::move(run_dir), tick_ms, project,
                                   blueprint)) {}

SayDuelService::~SayDuelService() = default;

bool SayDuelService::load(std::string & err) {
    if (impl_->loaded_.load()) {
        err = "duel service already loaded";
        return false;
    }
    if (impl_->runtime_.has_agent("assistant")) {
        err = "runtime already has an assistant agent";
        return false;
    }
    const std::filesystem::path assistant_path =
        std::filesystem::u8path(impl_->script_dir_) / "assistant.nl";
    std::string source = impl_->blueprint_
                             ? impl_->blueprint_->assistant_custom_script()
                             : std::string();
    if (source.empty()) {
        source = read_text(assistant_path, err);
        if (!err.empty()) {
            return false;
        }
    }
    impl_->assistant_source_ = source;
    if (!impl_->requirements_->load(err)) {
        return false;
    }
    impl_->bind_hosts();
    if (!impl_->runtime_.add_agent("assistant", source,
                                   assistant_path.u8string(), err)) {
        return false;
    }
    impl_->loaded_.store(true);
    return true;
}

bool SayDuelService::submit(const std::string & input, std::string & out,
                            std::string & err) {
    if (!impl_->loaded_.load()) {
        err = "duel service is not loaded";
        return false;
    }
    try {
        if (impl_->blueprint_) {
            std::string desired = impl_->blueprint_->assistant_custom_script();
            if (desired.empty()) {
                const std::filesystem::path assistant_path =
                    std::filesystem::u8path(impl_->script_dir_) / "assistant.nl";
                std::string rerr;
                const std::string file_source =
                    read_text(assistant_path, rerr);
                if (rerr.empty() && !file_source.empty()) desired = file_source;
            }
            if (!desired.empty() && desired != impl_->assistant_source_) {
                std::string rerr;
                if (!impl_->runtime_.reload_agent("assistant", desired,
                                                  rerr)) {
                    err = "assistant script reload failed: " + rerr;
                    return false;
                }
                impl_->assistant_source_ = desired;
            }
        }
        ++impl_->submission_id_;
        if (!impl_->requirements_->reset(input, err)) {
            return false;
        }
        out = impl_->runtime_.run_agent("assistant", input);
        err.clear();
        return true;
    } catch (const std::exception & e) {
        err = e.what();
        return false;
    }
}

void SayDuelService::tick_once() {
    impl_->tick_once();
}

void SayDuelService::start() {
    impl_->start();
}

void SayDuelService::stop() {
    impl_->stop();
}

bool SayDuelService::loaded() const {
    return impl_->loaded_.load();
}

const std::string & SayDuelService::run_dir() const {
    return impl_->run_dir_;
}

void SayDuelService::set_slot_factory(SlotFactory factory) {
    impl_->slot_factory_ = std::move(factory);
}

void SayDuelService::set_slot_manager(
    std::shared_ptr<runtime::SlotManager> manager) {
    impl_->slot_manager_ = std::move(manager);
}

void SayDuelService::push_node_message(const std::string & agent_id,
                                       const std::string & text) {
    if (agent_id.empty() || text.empty()) return;
    std::lock_guard<std::mutex> lock(impl_->inbox_mu_);
    impl_->node_inboxes_[agent_id].push_back(text);
}

void SayDuelService::set_idle_limit(int limit) {
    impl_->idle_limit_ = limit > 0 ? limit : 0;
}

void SayDuelService::set_max_rounds(int limit) {
    impl_->max_rounds_ = limit > 0 ? limit : 0;
}

void SayDuelService::set_target_promotions(int limit) {
    impl_->target_promotions_ = limit > 0 ? limit : 0;
}

void SayDuelService::set_context_budget(int tokens) {
    impl_->context_budget_ = tokens > 0 ? tokens : 0;
}

nlohmann::json SayDuelService::requirements_state() const {
    return {
        {"count", impl_->requirements_ ? impl_->requirements_->count() : 0},
        {"task", impl_->requirements_ ? impl_->requirements_->task()
                                      : std::string()},
        {"items", impl_->requirements_ ? impl_->requirements_->list_json()
                                       : nlohmann::json::array()},
    };
}

} // namespace app

#include "say_duel_service.h"

#include "blueprint.h"
#include "duel_project.h"
#include "requirement_store.h"

#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <utility>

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
                if (!project().commit_candidate(agent, round, commit, err)) {
                    return nlohmann::json({{"ok", false}, {"error", err}});
                }
                return nlohmann::json({{"ok", true}, {"commit", commit}});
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
                return nlohmann::json({{"ok", ok},
                                       {"reason", reason},
                                       {"error", err},
                                       {"before", before},
                                       {"after", after},
                                       {"tag", tag}});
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

        runtime_.bind_host("project_status",
            [this](const nlohmann::json &) { return status_json(project()); });
        runtime_.bind_host("project_rollback",
            [this](const nlohmann::json & args) {
                std::string err;
                const bool ok = project().rollback_mainline(
                    arg_string(args, 0), arg_string(args, 1), err);
                return nlohmann::json({{"ok", ok}, {"error", err}});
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
    int idle_limit_ = 0;
    int max_rounds_ = 0;
    int target_promotions_ = 0;
    int context_budget_ = 0;
    unsigned long long submission_id_ = 0;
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
    std::string source = read_text(assistant_path, err);
    if (!err.empty()) {
        return false;
    }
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

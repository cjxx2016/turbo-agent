#include "duel_project.h"

#include "../json.hpp"
#include "../tools.h"
#include "../workspace/git_repo.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace app {
namespace {

std::string branch_of(const std::string & ref) {
    const std::string prefix = "refs/heads/";
    if (ref.rfind(prefix, 0) == 0) return ref.substr(prefix.size());
    return ref;
}

std::string body(const std::string & output) {
    const size_t nl = output.find('\n');
    return nl == std::string::npos ? std::string() : output.substr(nl + 1);
}

bool command_ok(const std::string & output) {
    return output.find("[exit code 0]") != std::string::npos;
}

std::string trim(std::string s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

} // namespace

struct DuelProject::Impl {
    explicit Impl(DuelProjectConfig c) : config(std::move(c)) {
        repo = std::filesystem::u8path(config.repo);
        if (config.worktree_root.empty()) {
            worktree_root = repo / ".turbo-agent" / "duel" / "worktrees";
        } else {
            worktree_root = std::filesystem::u8path(config.worktree_root);
        }
        if (config.run_dir.empty()) {
            run_dir = repo / ".turbo-agent" / "duel";
        } else {
            run_dir = std::filesystem::u8path(config.run_dir);
        }
        integration = worktree_root / "integration";
        assistant = worktree_root / "assistant";
        for (int i = 1; i <= 3; ++i) {
            devs.push_back(worktree_root / ("dev" + std::to_string(i)));
        }
    }

    std::string agent_path(const std::string & agent_id) const {
        if (agent_id == "assistant") return assistant.u8string();
        for (size_t i = 0; i < devs.size(); ++i) {
            if (agent_id == "dev" + std::to_string(i + 1)) {
                return devs[i].u8string();
            }
        }
        return {};
    }

    bool ensure_worktree(const std::string & branch, const std::string & base,
                         const std::filesystem::path & path, std::string & err) {
        if (std::filesystem::exists(path)) {
            // A previous interrupted run may leave a worktree; reuse it when it
            // is a valid git worktree, otherwise remove and recreate.
            workspace::GitRepo git(config.repo);
            bool clean = false;
            if (git.is_clean(path.u8string(), clean, err)) {
                return true;
            }
            err.clear();
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
        workspace::GitRepo git(config.repo);
        return git.worktree_add(base, branch, path.u8string(), err);
    }

    DuelProjectConfig config;
    std::filesystem::path repo;
    std::filesystem::path worktree_root;
    std::filesystem::path run_dir;
    std::filesystem::path integration;
    std::filesystem::path assistant;
    std::vector<std::filesystem::path> devs;
    std::string mainline_commit;
};

DuelProject::DuelProject(DuelProjectConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

DuelProject::~DuelProject() = default;

bool DuelProject::prepare(std::string & err) {
    std::error_code ec;
    if (!std::filesystem::exists(impl_->repo, ec)) {
        err = "duel repo does not exist: " + impl_->repo.u8string();
        return false;
    }
    workspace::GitRepo git(impl_->config.repo);
    std::string base;
    if (!git.head(base, err)) {
        return false;
    }
    std::string mainline;
    if (!git.resolve_ref(impl_->config.mainline_ref, mainline, err)) {
        err.clear();
        const std::string branch = branch_of(impl_->config.mainline_ref);
        const workspace::GitResult created = git.run({"branch", branch, base}, 30000);
        if (!created.ok) {
            err = created.output;
            return false;
        }
        if (!git.resolve_ref(impl_->config.mainline_ref, mainline, err)) {
            return false;
        }
    }
    impl_->mainline_commit = mainline;

    std::filesystem::create_directories(impl_->worktree_root, ec);
    std::filesystem::create_directories(impl_->run_dir, ec);
    if (!impl_->ensure_worktree("ta/duel/assistant", mainline, impl_->assistant, err)) {
        return false;
    }
    for (size_t i = 0; i < impl_->devs.size(); ++i) {
        if (!impl_->ensure_worktree("ta/duel/dev" + std::to_string(i + 1), mainline,
                                    impl_->devs[i], err)) {
            return false;
        }
    }
    if (!impl_->ensure_worktree("ta/duel/integration", mainline, impl_->integration, err)) {
        return false;
    }
    err.clear();
    prepared_ = true;
    return true;
}

std::string DuelProject::workspace_for(const std::string & agent_id) const {
    return impl_->agent_path(agent_id);
}

std::string DuelProject::mainline_commit(std::string & err) const {
    workspace::GitRepo git(impl_->config.repo);
    std::string out;
    if (!git.resolve_ref(impl_->config.mainline_ref, out, err)) {
        return {};
    }
    return out;
}

std::string DuelProject::diff_for(const std::string & agent_id, std::string & err) const {
    const std::string path = impl_->agent_path(agent_id);
    if (path.empty()) {
        err = "unknown candidate: " + agent_id;
        return {};
    }
    workspace::GitRepo git(impl_->config.repo);
    std::string mainline;
    if (!git.resolve_ref(impl_->config.mainline_ref, mainline, err)) {
        return {};
    }
    const workspace::GitResult r = git.run_at(path, {"diff", mainline}, 60000);
    if (!r.ok) {
        err = r.output;
        return {};
    }
    err.clear();
    return body(r.output);
}

bool DuelProject::commit_and_merge(const std::string & agent_id, int round,
                                   std::string & out, std::string & err) {
    if (!prepared_) {
        err = "duel project is not prepared";
        return false;
    }
    const std::string candidate = impl_->agent_path(agent_id);
    if (candidate.empty() || agent_id == "assistant") {
        err = "invalid candidate: " + agent_id;
        return false;
    }
    workspace::GitRepo git(impl_->config.repo);
    std::string candidate_head;
    if (!git.commit_all(candidate, "duel round " + std::to_string(round) + " " + agent_id,
                        candidate_head, err)) {
        return false;
    }
    const std::string mainline_before = mainline_commit(err);
    if (mainline_before.empty()) return false;

    const workspace::GitResult reset = git.run_at(
        impl_->integration.u8string(), {"reset", "--hard", mainline_before}, 60000);
    if (!reset.ok) {
        err = reset.output;
        return false;
    }
    std::string merge_out;
    if (!git.merge(impl_->integration.u8string(), candidate_head, merge_out, err)) {
        git.merge_abort(impl_->integration.u8string(), err);
        return false;
    }
    for (const auto & command : impl_->config.gate_commands) {
        tools::Context ctx(impl_->integration.u8string());
        const std::string result = tools::run_command_cap(
            ctx, command, impl_->config.gate_timeout_sec * 1000, 64 * 1024);
        if (!command_ok(result)) {
            git.merge_abort(impl_->integration.u8string(), err);
            err = "gate failed: " + command + "\n" + result;
            return false;
        }
    }
    std::string merge_head;
    if (!git.head_at(impl_->integration.u8string(), merge_head, err)) {
        return false;
    }
    if (!git.update_ref_cas(impl_->config.mainline_ref, merge_head, mainline_before, err)) {
        return false;
    }
    git.tag("ta/duel/good/" + std::to_string(round), merge_head, err);
    err.clear();

    // Bring the non-selected candidates forward so the next round compares
    // against the new mainline instead of an increasingly stale base.
    for (size_t i = 0; i < impl_->devs.size(); ++i) {
        const std::string path = impl_->devs[i].u8string();
        const workspace::GitResult sync = git.run_at(
            path, {"merge", impl_->config.mainline_ref}, 120000);
        if (!sync.ok) {
            git.merge_abort(path, err);
            err = "candidate " + std::to_string(i + 1) + " sync failed: " + sync.output;
            return false;
        }
    }
    out = merge_head;
    return true;
}

std::string DuelProject::status_json(std::string & err) const {
    workspace::GitRepo git(impl_->config.repo);
    std::string mainline;
    if (!git.resolve_ref(impl_->config.mainline_ref, mainline, err)) {
        return {};
    }
    const workspace::GitResult log = git.run({"log", "-1", "--oneline",
                                             impl_->config.mainline_ref}, 30000);
    nlohmann::json status = {
        {"mainline_ref", impl_->config.mainline_ref},
        {"mainline_commit", mainline},
        {"mainline_log", trim(body(log.output))},
        {"workspaces", nlohmann::json::object()},
    };
    for (const char * id : {"assistant", "dev1", "dev2", "dev3"}) {
        status["workspaces"][id] = impl_->agent_path(id);
    }
    err.clear();
    return status.dump();
}

} // namespace app

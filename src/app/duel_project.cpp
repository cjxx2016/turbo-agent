#include "duel_project.h"

#include "../json.hpp"
#include "../tools.h"
#include "../workspace/git_repo.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace app {
namespace {

std::string trim(std::string s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' ||
                            s[b] == '\n')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' ||
                     s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

std::string body(const std::string & output) {
    const size_t nl = output.find('\n');
    return nl == std::string::npos ? std::string() : output.substr(nl + 1);
}

bool command_ok(const std::string & output) {
    return output.find("[exit code 0]") != std::string::npos;
}

std::string full_ref(std::string ref) {
    if (ref.rfind("refs/", 0) != 0) ref = "refs/heads/" + ref;
    return ref;
}

bool valid_agent_id(const std::string & id) {
    if (id.empty()) return false;
    for (char c : id) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!std::isalnum(u) && c != '_' && c != '-') return false;
    }
    return true;
}

bool same_path(const std::filesystem::path & a, const std::filesystem::path & b) {
    std::error_code ec;
    const bool eq = std::filesystem::equivalent(a, b, ec);
    return !ec && eq;
}

bool is_empty_directory(const std::filesystem::path & path) {
    std::error_code ec;
    std::filesystem::directory_iterator it(path, ec);
    return !ec && it == std::filesystem::directory_iterator();
}

bool protected_target(const std::filesystem::path & repo) {
    std::error_code ec;
    const auto canonical = std::filesystem::weakly_canonical(repo, ec);
    const auto base = ec ? repo : canonical;
    if (base.parent_path().empty() || base.parent_path() == base) {
        return true; // drive root
    }
    const char * profile = std::getenv("USERPROFILE");
    if (profile && *profile) {
        std::error_code pec;
        if (std::filesystem::equivalent(base,
                                         std::filesystem::u8path(profile), pec)) {
            return true; // user profile root
        }
    }
    return false;
}

// Refuse to snapshot an unbounded tree. Git's own status respects .gitignore,
// so this counts exactly the files the initial commit would take.
bool too_many_untracked(const std::filesystem::path & repo, std::string & err) {
    workspace::GitRepo git(repo.u8string());
    const workspace::GitResult r =
        git.run({"status", "--porcelain", "-uall"}, 120000);
    if (!r.ok) {
        err = "cannot inspect untracked files: " + r.output;
        return true;
    }
    constexpr size_t kMaxFiles = 5000;
    size_t files = 0;
    for (char c : r.output) {
        if (c == '\n') {
            if (++files > kMaxFiles) {
                err = "project has more than " + std::to_string(kMaxFiles) +
                      " untracked files; commit the baseline yourself or pass a "
                      "smaller --duel-repo";
                return true;
            }
        }
    }
    return false;
}

} // namespace

struct DuelProject::Impl {
    explicit Impl(DuelProjectConfig c) : config(std::move(c)) {
        config.mainline_ref = full_ref(config.mainline_ref);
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
    }

    std::string workspace_locked(const std::string & agent_id) const {
        const auto it = workspaces.find(agent_id);
        return it == workspaces.end() ? std::string() : it->second;
    }

    bool registered_worktree_locked(const std::filesystem::path & path,
                                    std::string & err) const {
        workspace::GitRepo git(config.repo);
        std::string list;
        if (!git.worktree_list(list, err)) return false;
        std::istringstream in(list);
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("worktree ", 0) != 0) continue;
            const std::string value = trim(line.substr(9));
            std::error_code ec;
            if (same_path(std::filesystem::u8path(value), path)) {
                err.clear();
                return true;
            }
        }
        err.clear();
        return false;
    }

    bool usable_worktree_locked(const std::filesystem::path & path) const {
        workspace::GitRepo git(config.repo);
        // Being inside *some* worktree is not enough: if the candidate's .git
        // link is gone, git discovery falls back to an enclosing repository
        // and the agent would silently edit the wrong tree.
        const auto top = git.run_at(path.u8string(),
                                    {"rev-parse", "--show-toplevel"}, 30000);
        if (!top.ok) return false;
        const std::string value = trim(body(top.output));
        if (value.empty() ||
            !same_path(std::filesystem::u8path(value), path)) {
            return false;
        }
        const auto head = git.run_at(path.u8string(), {"rev-parse", "HEAD"}, 30000);
        return head.ok;
    }

    bool ensure_worktree_locked(const std::string & name,
                                const std::filesystem::path & path,
                                const std::string & branch_in,
                                const std::string & base_in, std::string & err) {
        const std::string branch =
            branch_in.empty() ? "ta/duel/" + name : branch_in;
        std::string base = base_in;
        if (base.empty()) {
            base = mainline_locked(err);
            if (base.empty()) return false;
        }
        workspace::GitRepo git(config.repo);
        // Drop registrations for worktrees whose directory vanished; without
        // this a recreated candidate can fail with "missing but already
        // registered worktree".
        git.run({"worktree", "prune"}, 60000);

        std::error_code ec;
        if (std::filesystem::exists(path, ec)) {
            std::string list_err;
            const bool registered =
                registered_worktree_locked(path, list_err);
            if (!list_err.empty()) {
                err = "cannot list worktrees: " + list_err;
                return false;
            }
            if (!registered) {
                // Never delete an unregistered non-empty directory. Git can
                // adopt an existing empty directory for a new worktree.
                if (!is_empty_directory(path)) {
                    err = "workspace path exists but is not a registered "
                          "worktree: " + path.u8string();
                    return false;
                }
            } else {
                std::string merge_err;
                const auto merge_head = git.run_at(
                    path.u8string(), {"rev-parse", "-q", "--verify", "MERGE_HEAD"},
                    30000);
                if (merge_head.ok) {
                    git.merge_abort(path.u8string(), merge_err);
                }
                if (!usable_worktree_locked(path)) {
                    std::string remove_err;
                    if (!git.worktree_remove(path.u8string(), true, remove_err)) {
                        err = "cannot remove stale worktree " + path.u8string() +
                              ": " + remove_err;
                        return false;
                    }
                    std::filesystem::remove_all(path, ec);
                    if (ec) {
                        err = "cannot delete stale worktree path: " + ec.message();
                        return false;
                    }
                } else {
                    std::string current;
                    std::string branch_err;
                    if (!git.current_branch(path.u8string(), current, branch_err)) {
                        err = "cannot read workspace branch: " + branch_err;
                        return false;
                    }
                    if (current != branch) {
                        err = "workspace " + path.u8string() + " is on branch '" +
                              current + "', expected '" + branch + "'";
                        return false;
                    }
                    err.clear();
                    return true;
                }
            }
        }
        std::filesystem::create_directories(path.parent_path(), ec);
        if (!git.worktree_add(base, branch, path.u8string(), err)) {
            return false;
        }
        err.clear();
        return true;
    }

    std::string mainline_locked(std::string & err) const {
        workspace::GitRepo git(config.repo);
        std::string out;
        if (!git.resolve_ref(config.mainline_ref, out, err)) {
            return {};
        }
        return out;
    }

    void append_exclude_locked() {
        workspace::GitRepo git(config.repo);
        const workspace::GitResult r =
            git.run({"rev-parse", "--git-path", "info/exclude"}, 30000);
        if (!r.ok) return;
        std::filesystem::path exclude = std::filesystem::u8path(trim(body(r.output)));
        if (exclude.is_relative()) exclude = repo / exclude;
        std::error_code ec;
        std::filesystem::create_directories(exclude.parent_path(), ec);
        std::string text;
        {
            std::ifstream in(exclude, std::ios::binary);
            if (in) {
                text.assign(std::istreambuf_iterator<char>(in),
                            std::istreambuf_iterator<char>());
            }
        }

        std::vector<std::string> patterns = {".turbo-agent/"};
        const std::filesystem::path canonical_repo =
            std::filesystem::weakly_canonical(repo, ec);
        auto add_pattern = [&](const std::filesystem::path & path) {
            std::error_code e;
            const auto rel = std::filesystem::weakly_canonical(path, e)
                                 .lexically_relative(canonical_repo);
            if (e || rel.empty() || rel == ".") return;
            std::string value = rel.generic_u8string();
            if (value.rfind("..", 0) == 0) return;
            if (value.back() != '/') value += '/';
            patterns.push_back(std::move(value));
        };
        add_pattern(worktree_root);
        add_pattern(run_dir);

        std::ofstream out(exclude, std::ios::binary | std::ios::app);
        if (!out) return;
        if (!text.empty() && text.back() != '\n') out << "\n";
        for (const auto & pattern : patterns) {
            if (text.find(pattern) == std::string::npos) {
                out << pattern << "\n";
            }
        }
    }

    bool bootstrap_locked(std::string & err) {
        std::error_code ec;
        std::filesystem::create_directories(repo, ec);
        if (!std::filesystem::is_directory(repo, ec)) {
            err = "duel target is not a directory: " + repo.u8string();
            return false;
        }

        if (config.mainline_ref.rfind("refs/heads/", 0) != 0) {
            err = "duel mainline must be a local branch (refs/heads/...): " +
                  config.mainline_ref;
            return false;
        }
        workspace::GitRepo git(config.repo);
        const workspace::GitResult bare =
            git.run({"rev-parse", "--is-bare-repository"}, 30000);
        if (bare.ok && trim(body(bare.output)) == "true") {
            err = "duel target is a bare git repository: " + repo.u8string();
            return false;
        }
        bool root_ok = false;
        const workspace::GitResult top =
            git.run({"rev-parse", "--show-toplevel"}, 30000);
        if (top.ok) {
            const std::string value = trim(body(top.output));
            if (!value.empty()) {
                root_ok = same_path(std::filesystem::u8path(value), repo);
            }
        }
        nested_repo = top.ok && !root_ok;
        if (!root_ok) {
            if (protected_target(repo)) {
                err = "refusing to initialize a repository at a drive root or "
                      "user profile; run from the project directory";
                return false;
            }
            // Not the root of an existing worktree: make the target its own
            // repository (an empty or nested project is supported).
            const workspace::GitResult init = git.run({"init"}, 120000);
            if (!init.ok) {
                err = "git init failed: " + init.output;
                return false;
            }
        }

        if (!git.run({"config", "user.email"}, 30000).ok) {
            git.run({"config", "--local", "user.email", "turbo-agent@localhost"},
                    30000);
        }
        if (!git.run({"config", "user.name"}, 30000).ok) {
            git.run({"config", "--local", "user.name", "turbo-agent"}, 30000);
        }

        std::filesystem::create_directories(worktree_root, ec);
        std::filesystem::create_directories(run_dir, ec);
        append_exclude_locked();

        std::string head;
        std::string head_err;
        if (!git.head(head, head_err)) {
            std::string size_err;
            if (too_many_untracked(repo, size_err)) {
                err = size_err;
                return false;
            }
            const workspace::GitResult add = git.run({"add", "-A"}, 300000);
            if (!add.ok) {
                err = "git add failed: " + add.output;
                return false;
            }
            // Only use --allow-empty when the index really is empty. A failed
            // commit must not be masked by retrying with different semantics.
            const workspace::GitResult staged =
                git.run({"diff", "--cached", "--quiet"}, 60000);
            if (staged.exit_code != 0 && staged.exit_code != 1) {
                err = "cannot inspect the initial index: " + staged.output;
                return false;
            }
            std::vector<std::string> commit_args = {
                "-c", "commit.gpgsign=false", "-c", "core.hooksPath=NUL",
                "commit", "--no-verify"};
            if (staged.exit_code == 0) {
                commit_args.push_back("--allow-empty");
            }
            commit_args.push_back("-m");
            commit_args.push_back(config.initial_commit_message);
            const workspace::GitResult commit =
                git.run(commit_args, 300000);
            if (!commit.ok) {
                err = "initial commit failed: " + commit.output;
                return false;
            }
            if (!git.head(head, err)) {
                return false;
            }
        }

        std::string base = head;
        if (!config.base_ref.empty() && config.base_ref != "HEAD") {
            std::string resolved;
            if (!git.resolve_ref(config.base_ref, resolved, err)) {
                err = "duel base ref not found: " + config.base_ref;
                return false;
            }
            base = resolved;
        }
        std::string mainline;
        std::string resolve_err;
        if (!git.resolve_ref(config.mainline_ref, mainline, resolve_err)) {
            const workspace::GitResult created =
                git.run({"update-ref", config.mainline_ref, base}, 30000);
            if (!created.ok) {
                err = "cannot create " + config.mainline_ref + ": " + created.output;
                return false;
            }
        }
        bootstrapped = true;
        err.clear();
        return true;
    }

    DuelProjectConfig config;
    std::filesystem::path repo;
    std::filesystem::path worktree_root;
    std::filesystem::path run_dir;
    std::filesystem::path integration;
    mutable std::mutex mu;
    bool bootstrapped = false;
    bool nested_repo = false;
    std::map<std::string, std::string> workspaces;
    std::string integration_branch = "ta/duel/integration";
};

DuelProject::DuelProject(DuelProjectConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

DuelProject::~DuelProject() = default;

bool DuelProject::bootstrap(std::string & err) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->bootstrap_locked(err);
}

bool DuelProject::bootstrapped() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->bootstrapped;
}

bool DuelProject::ensure_workspace(const std::string & agent_id,
                                   const std::string & branch,
                                   const std::string & base, std::string & path,
                                   std::string & err) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->bootstrapped) {
        err = "duel project is not bootstrapped";
        return false;
    }
    if (!valid_agent_id(agent_id) || agent_id == "integration") {
        err = "invalid or reserved agent id for a workspace: " + agent_id;
        return false;
    }
    std::string leaf = branch;
    const std::string prefix = "refs/heads/";
    if (leaf.rfind(prefix, 0) == 0) leaf = leaf.substr(prefix.size());
    if (!leaf.empty() &&
        ("refs/heads/" + leaf) == impl_->config.mainline_ref) {
        err = "a candidate workspace must not use the mainline branch";
        return false;
    }
    const std::filesystem::path target = impl_->worktree_root / agent_id;
    if (!impl_->ensure_worktree_locked(agent_id, target, branch, base, err)) {
        return false;
    }
    impl_->workspaces[agent_id] = target.u8string();
    path = target.u8string();
    err.clear();
    return true;
}

std::string DuelProject::workspace_for(const std::string & agent_id) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->workspace_locked(agent_id);
}

std::string DuelProject::mainline_commit(std::string & err) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->mainline_locked(err);
}

std::string DuelProject::diff_for(const std::string & agent_id,
                                  std::string & err) const {
    // The workspace map is only written by the assistant thread before it
    // starts a round; reads here must not block status during long git work.
    const std::string path = impl_->workspace_locked(agent_id);
    if (path.empty()) {
        err = "unknown candidate workspace: " + agent_id;
        return {};
    }
    workspace::GitRepo git(impl_->config.repo);
    const workspace::GitResult add = git.run_at(path, {"add", "-A"}, 120000);
    if (!add.ok) {
        err = "git add failed in " + agent_id + ": " + add.output;
        return {};
    }
    const std::string mainline = impl_->mainline_locked(err);
    if (mainline.empty()) return {};
    const workspace::GitResult r = git.run_at(path, {"diff", mainline}, 120000);
    if (!r.ok) {
        err = r.output;
        return {};
    }
    err.clear();
    return body(r.output);
}

std::string DuelProject::diff_stat_for(const std::string & agent_id,
                                       std::string & err) const {
    const std::string path = impl_->workspace_locked(agent_id);
    if (path.empty()) {
        err = "unknown candidate workspace: " + agent_id;
        return {};
    }
    workspace::GitRepo git(impl_->config.repo);
    const workspace::GitResult add = git.run_at(path, {"add", "-A"}, 120000);
    if (!add.ok) {
        err = "git add failed in " + agent_id + ": " + add.output;
        return {};
    }
    const std::string mainline = impl_->mainline_locked(err);
    if (mainline.empty()) return {};
    const workspace::GitResult r =
        git.run_at(path, {"diff", "--stat", mainline}, 120000);
    if (!r.ok) {
        err = r.output;
        return {};
    }
    err.clear();
    return body(r.output);
}

bool DuelProject::promote(const std::string & agent_id, int round,
                          const std::string & message, std::string & before,
                          std::string & after, std::string & tag,
                          std::string & reason, std::string & err) {
    // No map lock: promotion only reads the workspace map and may run long
    // gate commands. The assistant serializes project operations.
    reason.clear();
    err.clear();
    if (!impl_->bootstrapped) {
        err = "duel project is not bootstrapped";
        return false;
    }
    const std::string candidate = impl_->workspace_locked(agent_id);
    if (candidate.empty()) {
        err = "unknown candidate workspace: " + agent_id;
        return false;
    }
    workspace::GitRepo git(impl_->config.repo);
    bool clean = false;
    if (!git.is_clean(candidate, clean, err)) return false;
    if (clean) {
        reason = "no_changes";
        return false;
    }
    before = impl_->mainline_locked(err);
    if (before.empty()) return false;
    // Updating a branch that is checked out in any worktree would leave that
    // worktree's index/HEAD desynchronized.
    {
        std::string list;
        std::string list_err;
        if (git.worktree_list(list, list_err)) {
            std::istringstream in(list);
            const std::string target = "branch " + impl_->config.mainline_ref;
            std::string line;
            while (std::getline(in, line)) {
                if (trim(line) == target) {
                    err = "refusing to update mainline while it is checked out "
                          "in a worktree; switch that worktree to another branch";
                    reason = "mainline_checked_out";
                    return false;
                }
            }
        }
    }

    std::string commit;
    if (!git.commit_all(candidate, message, commit, err)) {
        reason = "commit_failed";
        return false;
    }

    if (!impl_->ensure_worktree_locked("integration", impl_->integration,
                                       impl_->integration_branch, before, err)) {
        reason = "integration_failed";
        return false;
    }
    const std::string integration = impl_->integration.u8string();
    const workspace::GitResult reset =
        git.run_at(integration, {"reset", "--hard", before}, 60000);
    if (!reset.ok) {
        err = "integration reset failed: " + reset.output;
        reason = "integration_failed";
        return false;
    }
    git.run_at(integration, {"clean", "-fd"}, 120000);
    std::string merge_out;
    if (!git.merge(integration, commit, merge_out, err)) {
        std::string abort_err;
        git.merge_abort(integration, abort_err);
        reason = "merge_conflict";
        return false;
    }
    for (const auto & command : impl_->config.gate_commands) {
        tools::Context ctx(integration);
        const std::string result = tools::run_command_cap(
            ctx, command, impl_->config.gate_timeout_sec * 1000, 64 * 1024);
        if (!command_ok(result)) {
            std::string abort_err;
            git.merge_abort(integration, abort_err);
            err = "gate failed: " + command + "\n" + result;
            reason = "gate_failed";
            return false;
        }
    }
    std::string merge_head;
    if (!git.head_at(integration, merge_head, err)) {
        reason = "integration_failed";
        return false;
    }
    if (!git.update_ref_cas(impl_->config.mainline_ref, merge_head, before, err)) {
        reason = "mainline_moved";
        return false;
    }
    tag = "ta/duel/good/r" + std::to_string(round) + "-" + agent_id;
    git.run({"tag", "-f", tag, merge_head}, 60000);
    after = merge_head;
    reason.clear();
    err.clear();
    return true;
}

bool DuelProject::sync_workspace(const std::string & agent_id, bool & conflict,
                                 std::string & err) {
    conflict = false;
    const std::string path = impl_->workspace_locked(agent_id);
    if (path.empty()) {
        err = "unknown candidate workspace: " + agent_id;
        return false;
    }
    const std::string mainline = impl_->mainline_locked(err);
    if (mainline.empty()) return false;
    workspace::GitRepo git(impl_->config.repo);
    std::string out;
    if (!git.merge(path, mainline, out, err)) {
        std::string abort_err;
        git.merge_abort(path, abort_err);
        conflict = true;
        return false;
    }
    err.clear();
    return true;
}

bool DuelProject::reset_workspace(const std::string & agent_id,
                                  std::string & err) {
    const std::string path = impl_->workspace_locked(agent_id);
    if (path.empty()) {
        err = "unknown candidate workspace: " + agent_id;
        return false;
    }
    const std::string mainline = impl_->mainline_locked(err);
    if (mainline.empty()) return false;
    workspace::GitRepo git(impl_->config.repo);
    const workspace::GitResult reset =
        git.run_at(path, {"reset", "--hard", mainline}, 120000);
    if (!reset.ok) {
        err = "reset failed: " + reset.output;
        return false;
    }
    const workspace::GitResult clean =
        git.run_at(path, {"clean", "-fd"}, 120000);
    if (!clean.ok) {
        err = "clean failed: " + clean.output;
        return false;
    }
    err.clear();
    return true;
}

std::string DuelProject::status_json(std::string & err) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    nlohmann::json status = {
        {"ready", impl_->bootstrapped},
        {"nested_repo", impl_->nested_repo},
        {"repo", impl_->repo.u8string()},
        {"mainline_ref", impl_->config.mainline_ref},
        {"mainline_commit", ""},
        {"workspaces", nlohmann::json::object()},
    };
    workspace::GitRepo git(impl_->config.repo);
    std::string mainline;
    std::string resolve_err;
    if (git.resolve_ref(impl_->config.mainline_ref, mainline, resolve_err)) {
        status["mainline_commit"] = mainline;
        const workspace::GitResult log = git.run(
            {"log", "-1", "--oneline", impl_->config.mainline_ref}, 30000);
        if (log.ok) status["mainline_log"] = trim(body(log.output));
    }
    std::string head;
    std::string head_err;
    if (git.head(head, head_err)) status["head"] = head;
    for (const auto & [id, path] : impl_->workspaces) {
        status["workspaces"][id] = path;
    }
    err.clear();
    return status.dump();
}

} // namespace app

#include "duel_project.h"

#include "../json.hpp"
#include "../tools.h"
#include "../workspace/git_repo.h"

#include <algorithm>
#include <cctype>
#include <chrono>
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

// Like body(), but normalize the "no output" marker used by run_command_cap.
std::string output_body(const std::string & output) {
    std::string value = body(output);
    if (trim(value) == "(no output)") return {};
    return value;
}

bool command_ok(const std::string & output) {
    return output.find("[exit code 0]") != std::string::npos;
}

// Worktrees that currently have the mainline branch checked out. These are
// "mainline views": the user may deliberately keep one open to watch the
// latest mainline while the duel promotes. They must be refreshed after a ref
// update, otherwise their index/working tree would silently stay behind.
bool collect_mainline_views(const workspace::GitRepo & git,
                            const std::string & mainline_ref,
                            std::vector<std::string> & views,
                            std::string & err) {
    std::string list;
    if (!git.worktree_list(list, err)) return false;
    views.clear();
    struct View {
        std::string path;
        std::string branch;
        bool prunable = false;
    };
    View current;
    auto flush = [&]() {
        if (!current.path.empty() && !current.prunable &&
            current.branch == mainline_ref) {
            views.push_back(current.path);
        }
        current = View{};
    };
    std::istringstream in(list);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.rfind("worktree ", 0) == 0) {
            flush();
            current.path = line.substr(9);
        } else if (line.rfind("branch ", 0) == 0) {
            current.branch = line.substr(7);
        } else if (line.rfind("prunable", 0) == 0) {
            // A prunable worktree has no live index/worktree to desynchronize;
            // skip it instead of failing on a missing directory.
            current.prunable = true;
        } else if (line.empty()) {
            flush();
        }
    }
    flush();
    err.clear();
    return true;
}

// A mainline view must be the worktree root, still on the mainline branch,
// and free of in-progress git operations/tracked edits before we can advance
// it. Untracked/ignored files are handled separately by added_paths_clear()
// and read-tree.
bool mainline_view_ready(const workspace::GitRepo & git,
                         const std::string & path,
                         const std::string & mainline_ref,
                         std::string & reason, std::string & err) {
    reason.clear();
    const workspace::GitResult top =
        git.run_at(path, {"rev-parse", "--show-toplevel"}, 30000);
    if (!top.ok) {
        reason = "mainline_view_unreadable";
        err = "cannot resolve mainline view root " + path + ": " + top.output;
        return false;
    }
    const auto top_path =
        std::filesystem::u8path(trim(output_body(top.output)));
    std::error_code ec;
    const bool same_root =
        !top_path.empty() &&
        std::filesystem::equivalent(top_path, std::filesystem::u8path(path),
                                    ec) &&
        !ec;
    if (!same_root) {
        reason = "mainline_view_unreadable";
        err = "mainline view path is not the worktree root: " + path;
        return false;
    }
    const workspace::GitResult symbolic =
        git.run_at(path, {"symbolic-ref", "-q", "HEAD"}, 30000);
    if (!symbolic.ok ||
        trim(output_body(symbolic.output)) != mainline_ref) {
        reason = "mainline_view_unreadable";
        err = "worktree is no longer on " + mainline_ref + ": " + path;
        return false;
    }

    // index.lock or an in-progress merge/rebase/cherry-pick/revert/bisect can
    // make status look clean while read-tree fails or acts on the wrong state.
    for (const char * name :
         {"index.lock", "MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD",
          "rebase-merge", "rebase-apply", "BISECT_LOG", "sequencer"}) {
        const workspace::GitResult marker =
            git.run_at(path, {"rev-parse", "--git-path", name}, 30000);
        if (!marker.ok) {
            reason = "mainline_view_unreadable";
            err = "cannot inspect mainline view state " + path + ": " +
                  marker.output;
            return false;
        }
        std::filesystem::path full =
            std::filesystem::u8path(trim(output_body(marker.output)));
        if (full.is_relative()) {
            full = std::filesystem::u8path(path) / full;
        }
        std::error_code exists_ec;
        const bool present = std::filesystem::exists(full, exists_ec);
        if (exists_ec &&
            exists_ec != std::errc::no_such_file_or_directory) {
            reason = "mainline_view_unreadable";
            err = "cannot inspect " + std::string(name) + " in " + path +
                  ": " + exists_ec.message();
            return false;
        }
        if (present) {
            reason = "mainline_view_operation";
            err = "mainline view " + path + " has an in-progress git state (" +
                  name + "); finish or abort it before promotion";
            return false;
        }
    }

    const workspace::GitResult status = git.run_at(
        path,
        {"status", "--porcelain", "--untracked-files=no",
         "--ignore-submodules=none"},
        60000);
    if (!status.ok) {
        reason = "mainline_view_unreadable";
        err = "cannot inspect mainline view worktree " + path + ": " +
              status.output;
        return false;
    }
    if (!trim(output_body(status.output)).empty()) {
        reason = "mainline_view_dirty";
        err = "mainline is checked out at " + path +
              " and has uncommitted tracked changes; commit, stash, or switch "
              "it away before promotion";
        return false;
    }
    return true;
}

// A successful promotion may add/rename/typechange files whose paths already
// exist as untracked/ignored files in a view. `git read-tree` refuses untracked
// collisions but overwrites ignored ones, so check those paths explicitly
// before advancing mainline. symlink_status() also sees dangling links.
bool added_paths_clear(const workspace::GitRepo & git,
                       const std::string & view, const std::string & before,
                       const std::string & after, bool & blocked,
                       std::string & err) {
    blocked = false;
    const workspace::GitResult changed =
        git.run({"diff-tree", "-r", "--no-commit-id", "--diff-filter=ACRT",
                 "--name-only", "-z", before, after},
                60000);
    if (!changed.ok) {
        err = "cannot inspect mainline changes: " + changed.output;
        return false;
    }
    const std::string names = output_body(changed.output);
    size_t pos = 0;
    while (pos < names.size()) {
        size_t end = names.find('\0', pos);
        if (end == std::string::npos) end = names.size();
        const std::string rel = names.substr(pos, end - pos);
        pos = end + 1;
        if (rel.empty()) continue;
        std::error_code ec;
        const auto full = std::filesystem::u8path(view) /
                          std::filesystem::u8path(rel);
        const auto status = std::filesystem::symlink_status(full, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            blocked = true;
            err = "cannot inspect '" + rel + "' in " + view + ": " +
                  ec.message();
            return false;
        }
        if (status.type() != std::filesystem::file_type::not_found) {
            blocked = true;
            err = "mainline adds '" + rel +
                  "', which already exists as an untracked/ignored path in " +
                  view + "; move it away before promotion";
            return false;
        }
    }
    err.clear();
    return true;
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
        synthesis = worktree_root / "synthesis";
    }

    std::string workspace_locked(const std::string & agent_id) const {
        const auto it = workspaces.find(agent_id);
        return it == workspaces.end() ? std::string() : it->second;
    }

    // Candidate/integration worktrees are internal to the duel transaction.
    // If one of them has mainline checked out (an agent ran checkout), do not
    // treat it as a user view: refreshing it could race with an agent or break
    // an in-progress integration merge.
    bool internal_workspace(const std::filesystem::path & path) const {
        auto same = [&](const std::filesystem::path & candidate) {
            if (candidate.empty()) return false;
            std::error_code ec;
            return std::filesystem::equivalent(path, candidate, ec) && !ec;
        };
        if (same(integration)) return true;
        for (const auto & [id, ws] : workspaces) {
            if (!ws.empty() &&
                same(std::filesystem::u8path(ws))) {
                return true;
            }
        }
        std::error_code rel_ec;
        const auto rel =
            std::filesystem::relative(path, worktree_root, rel_ec);
        if (!rel_ec && !rel.empty() &&
            rel.string().rfind("..", 0) != 0) {
            return true;
        }
        return false;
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

        std::vector<std::string> patterns = {
            ".turbo-agent/",
            ".turbo-agent*/",
            ".turbo-agent-tmp/",
            "edgeprofile*/",
            "edge-profile*/",
            "edge_profile*/",
            "msedge-profile*/",
            "msedge_profile*/",
            "playwright-profile*/",
            "node_modules/",
            "__pycache__/",
            ".pytest_cache/",
            "*.log",
        };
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
        // Keep line endings stable across worktrees, checkouts and archives.
        // Agent-written test suites often read source files with LF-based
        // patterns; Windows git's autocrlf conversion would make the same
        // commit pass in a worktree and fail in a fresh checkout/archive.
        git.run({"config", "--local", "core.autocrlf", "false"}, 30000);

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
    std::filesystem::path synthesis;
    mutable std::mutex mu;
    bool bootstrapped = false;
    bool nested_repo = false;
    std::map<std::string, std::string> workspaces;
    std::string integration_branch = "ta/duel/integration";
    std::string synthesis_branch = "ta/duel/synthesis";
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

std::map<std::string, std::string> DuelProject::workspaces_map() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->workspaces;
}

bool DuelProject::commit_candidate(const std::string & agent_id, int round,
                                   std::string & commit, std::string & err,
                                   bool * changed) {
    if (changed) *changed = false;
    std::string workspace;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        if (!impl_->bootstrapped) {
            err = "duel project is not bootstrapped";
            return false;
        }
        workspace = impl_->workspace_locked(agent_id);
    }
    if (workspace.empty()) {
        err = "unknown candidate workspace: " + agent_id;
        return false;
    }
    workspace::GitRepo git(impl_->config.repo);
    const workspace::GitResult status =
        git.run_at(workspace, {"status", "--porcelain"}, 60000);
    if (!status.ok) {
        err = status.output;
        return false;
    }
    if (trim(output_body(status.output)).empty()) {
        return git.head_at(workspace, commit, err);
    }
    const std::string message =
        "dev " + agent_id + " round " + std::to_string(round);
    if (!git.commit_all(workspace, message, commit, err)) {
        return false;
    }
    if (changed) *changed = true;
    err.clear();
    return true;
}

std::string DuelProject::mainline_commit(std::string & err) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->mainline_locked(err);
}

bool DuelProject::mainline_has_content(std::string & err) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->bootstrapped) {
        err = "duel project is not bootstrapped";
        return false;
    }
    workspace::GitRepo git(impl_->config.repo);
    const std::string mainline = impl_->mainline_locked(err);
    if (mainline.empty()) return false;
    const workspace::GitResult r =
        git.run({"ls-tree", "-r", "--name-only", mainline}, 30000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    err.clear();
    return !trim(output_body(r.output)).empty();
}

bool DuelProject::copy_candidate(const std::string & dst_agent,
                                 const std::string & src_agent,
                                 std::string & err) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->bootstrapped) {
        err = "duel project is not bootstrapped";
        return false;
    }
    const std::string dst = impl_->workspace_locked(dst_agent);
    const std::string src = impl_->workspace_locked(src_agent);
    if (dst.empty() || src.empty()) {
        err = "copy_candidate needs two known candidate workspaces";
        return false;
    }
    workspace::GitRepo git(impl_->config.repo);
    std::string commit;
    if (!git.head_at(src, commit, err)) return false;
    const workspace::GitResult reset =
        git.run_at(dst, {"reset", "--hard", commit}, 120000);
    if (!reset.ok) {
        err = "copy_candidate reset failed: " + reset.output;
        return false;
    }
    git.run_at(dst, {"clean", "-fd"}, 120000);
    err.clear();
    return true;
}

std::string DuelProject::diff_base_for(const std::string & agent_id,
                                       std::string & err) const {
    const std::string path = impl_->workspace_locked(agent_id);
    if (path.empty()) {
        err = "unknown candidate workspace: " + agent_id;
        return {};
    }
    workspace::GitRepo git(impl_->config.repo);
    const std::string mainline = impl_->mainline_locked(err);
    if (mainline.empty()) return {};
    // A candidate may keep working while an earlier pair promotes a newer
    // mainline. Diffing against current mainline would then show the new
    // mainline features as deletions; the merge-base is the base the
    // candidate actually started from.
    const workspace::GitResult mb =
        git.run_at(path, {"merge-base", mainline, "HEAD"}, 30000);
    std::string base;
    if (mb.ok) base = trim(body(mb.output));
    if (base.empty()) base = mainline;
    err.clear();
    return base;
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
    const std::string base = diff_base_for(agent_id, err);
    if (base.empty()) return {};
    const workspace::GitResult r = git.run_at(path, {"diff", base}, 120000);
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
    const std::string base = diff_base_for(agent_id, err);
    if (base.empty()) return {};
    const workspace::GitResult r =
        git.run_at(path, {"diff", "--stat", base}, 120000);
    if (!r.ok) {
        err = r.output;
        return {};
    }
    err.clear();
    return body(r.output);
}

bool DuelProject::propose_promotion(const std::string & agent_id, int round,
                                    const std::string & message,
                                    std::string & before,
                                    std::string & merge_commit,
                                    std::string & integration_path,
                                    std::string & reason, std::string & err,
                                    bool * auto_merged) {
    if (auto_merged) *auto_merged = false;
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
    before = impl_->mainline_locked(err);
    if (before.empty()) {
        reason = "mainline_unresolved";
        return false;
    }
    std::string candidate_head;
    if (!git.head_at(candidate, candidate_head, err)) {
        reason = "candidate_unreadable";
        return false;
    }
    bool clean = false;
    if (!git.is_clean(candidate, clean, err)) {
        reason = "candidate_unreadable";
        return false;
    }
    std::string commit;
    const bool need_commit = !clean;
    if (clean) {
        // A clean worktree can still contain committed changes from a previous
        // promotion that failed after commit_all (gate/view/CAS). Compare the
        // candidate side of the merge base; reuse HEAD instead of treating it
        // as no_changes and stranding the work.
        const workspace::GitResult ahead =
            git.run_at(candidate,
                       {"diff", "--quiet", before + "...HEAD"}, 60000);
        if (ahead.exit_code == 0) {
            reason = "no_changes";
            return false;
        }
        if (ahead.exit_code != 1) {
            err = "cannot compare candidate with mainline: " + ahead.output;
            reason = "candidate_unreadable";
            return false;
        }
        commit = candidate_head;
    }

    // A mainline view is a worktree that has ta/main checked out so the user
    // can watch the latest result. It is allowed, but it must not have tracked
    // edits: the post-CAS refresh cannot both preserve arbitrary edits and keep
    // the view synchronized. Fail early, before committing the candidate.
    std::vector<std::string> views;
    if (!collect_mainline_views(git, impl_->config.mainline_ref, views, err)) {
        reason = "mainline_view_unreadable";
        return false;
    }
    for (const auto & view : views) {
        if (impl_->internal_workspace(std::filesystem::u8path(view))) {
            reason = "mainline_view_internal";
            err = "internal worktree has mainline checked out: " + view;
            return false;
        }
        std::string view_reason;
        if (!mainline_view_ready(git, view, impl_->config.mainline_ref,
                                 view_reason, err)) {
            reason = view_reason;
            return false;
        }
    }

    if (need_commit) {
        if (!git.commit_all(candidate, message, commit, err)) {
            reason = "commit_failed";
            return false;
        }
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
        // A candidate-level conflict should not stop the duel. Retry the
        // integration merge with the candidate side winning conflicting
        // hunks (-X theirs); if Git still cannot merge, report it normally.
        const workspace::GitResult retry = git.run_at(
            integration,
            {"-c", "core.hooksPath=NUL", "merge", "--no-ff", "-X", "theirs",
             commit},
            300000);
        if (!retry.ok) {
            git.merge_abort(integration, abort_err);
            // Last resort: keep the mainline side for conflicting hunks. The
            // rest of the candidate still merges, so mainline can advance.
            const workspace::GitResult retry_ours = git.run_at(
                integration,
                {"-c", "core.hooksPath=NUL", "merge", "--no-ff", "-X", "ours",
                 commit},
                300000);
            if (!retry_ours.ok) {
                git.merge_abort(integration, abort_err);
                reason = "merge_conflict";
                err = retry_ours.output;
                return false;
            }
            if (auto_merged) *auto_merged = true;
            err = "auto-merged with mainline side for conflicting hunks";
        } else {
            if (auto_merged) *auto_merged = true;
            err.clear();
        }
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
    // Re-check immediately before moving the ref: the user may have edited or
    // switched the view while commit/merge/gate ran. Also reject new paths that
    // would collide with untracked/ignored files in the view; read-tree would
    // refuse untracked collisions but overwrite ignored ones.
    views.clear();
    if (!collect_mainline_views(git, impl_->config.mainline_ref, views, err)) {
        reason = "mainline_view_unreadable";
        return false;
    }
    for (const auto & view : views) {
        if (impl_->internal_workspace(std::filesystem::u8path(view))) {
            reason = "mainline_view_internal";
            err = "internal worktree has mainline checked out: " + view;
            return false;
        }
        std::string view_reason;
        if (!mainline_view_ready(git, view, impl_->config.mainline_ref,
                                 view_reason, err)) {
            reason = view_reason;
            return false;
        }
        bool blocked = false;
        if (!added_paths_clear(git, view, before, merge_head, blocked, err)) {
            reason =
                blocked ? "mainline_view_blocked" : "mainline_view_unreadable";
            return false;
        }
    }

    // Phase 1 is complete: the integration worktree now holds the exact tree
    // that would land on mainline. Do not move the ref yet.
    merge_commit = merge_head;
    integration_path = impl_->integration.u8string();
    reason.clear();
    err.clear();
    return true;
}

bool DuelProject::commit_promotion(const std::string & before,
                                   const std::string & merge_commit, int round,
                                   const std::string & agent_id,
                                   std::string & after, std::string & tag,
                                   std::string & reason, std::string & err) {
    reason.clear();
    err.clear();
    if (!impl_->bootstrapped) {
        err = "duel project is not bootstrapped";
        return false;
    }
    if (before.empty() || merge_commit.empty()) {
        err = "commit_promotion needs before and merge_commit";
        return false;
    }
    workspace::GitRepo git(impl_->config.repo);
    const std::string & merge_head = merge_commit;
    // Re-check immediately before moving the ref: verify may have taken a
    // while and the user/agents may have touched a mainline view since phase 1.
    std::vector<std::string> views;
    if (!collect_mainline_views(git, impl_->config.mainline_ref, views, err)) {
        reason = "mainline_view_unreadable";
        return false;
    }
    for (const auto & view : views) {
        if (impl_->internal_workspace(std::filesystem::u8path(view))) {
            reason = "mainline_view_internal";
            err = "internal worktree has mainline checked out: " + view;
            return false;
        }
        std::string view_reason;
        if (!mainline_view_ready(git, view, impl_->config.mainline_ref,
                                 view_reason, err)) {
            reason = view_reason;
            return false;
        }
        bool blocked = false;
        if (!added_paths_clear(git, view, before, merge_head, blocked, err)) {
            reason =
                blocked ? "mainline_view_blocked" : "mainline_view_unreadable";
            return false;
        }
    }
    if (!git.update_ref_cas(impl_->config.mainline_ref, merge_head, before,
                            err)) {
        std::string current;
        std::string resolve_err;
        if (git.resolve_ref(impl_->config.mainline_ref, current, resolve_err) &&
            current != before) {
            reason = "mainline_moved";
        } else {
            reason = "mainline_update_failed";
        }
        return false;
    }
    tag = "ta/duel/good/r" + std::to_string(round) + "-" + agent_id;
    git.run({"-c", "core.hooksPath=NUL", "tag", "-f", tag, merge_head},
            60000);
    after = merge_head;
    reason.clear();

    // The ref moved. Any worktree still on ta/main has an old index/worktree;
    // advance it with read-tree, which (unlike reset --hard) refuses to
    // overwrite local changes or untracked files. A refresh failure is not a
    // clean success: `after`/`tag` remain valid (mainline advanced), but the
    // caller must stop and surface the reason so the stale view can be repaired
    // before the next promotion.
    std::string warning;
    std::vector<std::string> after_views;
    std::string view_err;
    if (!collect_mainline_views(git, impl_->config.mainline_ref, after_views,
                                view_err)) {
        warning = "mainline updated to " + merge_head +
                  ", but worktrees could not be listed for view refresh: " +
                  view_err;
    } else {
        for (const auto & view : after_views) {
            const workspace::GitResult refresh = git.run_at(
                view,
                {"-c", "core.hooksPath=NUL", "read-tree", "-u", "-m", before,
                 merge_head},
                120000);
            if (!refresh.ok) {
                if (!warning.empty()) warning += "\n";
                warning += "mainline updated to " + merge_head +
                           ", but view " + view + " was not refreshed: " +
                           refresh.output +
                           " (resolve it, then run: git -C \"" + view +
                           "\" read-tree -u -m " + before + " " + merge_head +
                           ")";
            }
        }
    }
    if (!warning.empty()) {
        // The ref advanced, so `after`/`tag` are valid, but the view is stale
        // or partially refreshed. Do not report a clean success: the next
        // promote would see the view as dirty and stop anyway.
        reason = "mainline_view_refresh_failed";
        err = warning;
        return false;
    }
    reason.clear();
    err.clear();
    return true;
}

bool DuelProject::promote(const std::string & agent_id, int round,
                          const std::string & message, std::string & before,
                          std::string & after, std::string & tag,
                          std::string & reason, std::string & err,
                          bool * auto_merged) {
    std::string merge_commit;
    std::string integration_path;
    if (!propose_promotion(agent_id, round, message, before, merge_commit,
                           integration_path, reason, err, auto_merged)) {
        return false;
    }
    return commit_promotion(before, merge_commit, round, agent_id, after, tag,
                            reason, err);
}

bool DuelProject::prepare_synthesis(std::string & before, std::string & path,
                                    std::string & err) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->bootstrapped) {
        err = "duel project is not bootstrapped";
        return false;
    }
    before = impl_->mainline_locked(err);
    if (before.empty()) return false;
    if (!impl_->ensure_worktree_locked("synthesis", impl_->synthesis,
                                       impl_->synthesis_branch, before, err)) {
        return false;
    }
    workspace::GitRepo git(impl_->config.repo);
    const workspace::GitResult reset = git.run_at(
        impl_->synthesis.u8string(), {"reset", "--hard", before}, 120000);
    if (!reset.ok) {
        err = "synthesis reset failed: " + reset.output;
        return false;
    }
    git.run_at(impl_->synthesis.u8string(), {"clean", "-fd"}, 120000);
    impl_->workspaces["@synthesis"] = impl_->synthesis.u8string();
    path = impl_->synthesis.u8string();
    err.clear();
    return true;
}

std::string DuelProject::synthesis_workspace() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto it = impl_->workspaces.find("@synthesis");
    return it == impl_->workspaces.end() ? std::string() : it->second;
}

bool DuelProject::commit_synthesis(const std::string & before, int round,
                                   const std::string & message,
                                   std::string & commit, std::string & reason,
                                   std::string & err) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    reason.clear();
    err.clear();
    if (before.empty()) {
        err = "commit_synthesis needs the mainline base commit";
        return false;
    }
    const auto it = impl_->workspaces.find("@synthesis");
    if (it == impl_->workspaces.end() || it->second.empty()) {
        err = "synthesis workspace is not prepared";
        return false;
    }
    const std::string path = it->second;
    workspace::GitRepo git(impl_->config.repo);
    const workspace::GitResult add = git.run_at(path, {"add", "-A"}, 120000);
    if (!add.ok) {
        err = "synthesis git add failed: " + add.output;
        return false;
    }
    std::string head;
    if (!git.head_at(path, head, err)) {
        reason = "candidate_unreadable";
        return false;
    }
    const bool head_moved = !head.empty() && head != before;
    const workspace::GitResult changed =
        git.run_at(path, {"diff", "--quiet", "HEAD"}, 120000);
    if (changed.exit_code != 0 && changed.exit_code != 1) {
        err = "cannot inspect synthesis changes: " + changed.output;
        return false;
    }
    const bool dirty = changed.exit_code == 1;
    if (!head_moved && !dirty) {
        reason = "no_changes";
        return false;
    }
    for (const auto & command : impl_->config.gate_commands) {
        tools::Context ctx(path);
        const std::string result = tools::run_command_cap(
            ctx, command, impl_->config.gate_timeout_sec * 1000, 64 * 1024);
        if (!command_ok(result)) {
            err = "gate failed: " + command + "\n" + result;
            reason = "gate_failed";
            return false;
        }
    }
    if (dirty) {
        if (!git.commit_all(path, message, commit, err)) {
            reason = "commit_failed";
            return false;
        }
    } else {
        commit = head;
    }
    reason.clear();
    err.clear();
    (void) round;
    return true;
}

bool DuelProject::rollback_mainline(const std::string & after,
                                   const std::string & before,
                                   std::string & err) {
    err.clear();
    if (!impl_->bootstrapped) {
        err = "duel project is not bootstrapped";
        return false;
    }
    if (after.empty() || before.empty()) {
        err = "rollback needs both commits";
        return false;
    }
    workspace::GitRepo git(impl_->config.repo);
    const std::string current = impl_->mainline_locked(err);
    if (current.empty()) return false;
    if (current != after) {
        err = "mainline moved; rollback expected " + after + " but found " + current;
        return false;
    }
    if (!git.update_ref_cas(impl_->config.mainline_ref, before, after, err)) {
        return false;
    }
    const std::string tag = "ta/duel/rollback/" + after.substr(0, 8);
    git.run({"-c", "core.hooksPath=NUL", "tag", "-f", tag, before}, 60000);
    // The promotion tag is created before post-merge verification. A rolled
    // back commit must not keep ta/duel/good/*; otherwise the tag history
    // falsely reports a confirmed mainline generation.
    const workspace::GitResult pointed =
        git.run({"tag", "--points-at", after}, 30000);
    if (pointed.ok) {
        std::istringstream names(body(pointed.output));
        std::string name;
        while (std::getline(names, name)) {
            name = trim(name);
            if (name.rfind("ta/duel/good/", 0) == 0) {
                git.run({"-c", "core.hooksPath=NUL", "tag", "-d", name},
                        30000);
            }
        }
    }
    std::vector<std::string> views;
    std::string view_err;
    if (!collect_mainline_views(git, impl_->config.mainline_ref, views,
                                view_err)) {
        err = "mainline rolled back but views could not be listed: " + view_err;
        return true;
    }
    for (const auto & view : views) {
        const workspace::GitResult refresh = git.run_at(
            view,
            {"-c", "core.hooksPath=NUL", "read-tree", "-u", "-m", after,
             before},
            120000);
        if (!refresh.ok) {
            if (!err.empty()) err += "\n";
            err += "mainline rolled back but view " + view +
                   " was not refreshed: " + refresh.output;
        }
    }
    return true;
}

bool DuelProject::read_mainline_file(const std::string & rel_path,
                                     std::string & out, std::string & err) const {
    out.clear();
    if (!impl_->bootstrapped) {
        err = "duel project is not bootstrapped";
        return false;
    }
    const std::string mainline = impl_->mainline_locked(err);
    if (mainline.empty()) return false;
    // Read the blob directly to a temp file instead of going through the
    // command-output pipe: tools::run_command_cap() converts captured bytes
    // from the OEM code page, which corrupts UTF-8 JSON manifests (e.g.
    // Chinese feature descriptions) and can break JSON parsing.
    std::error_code ec;
    const auto tmp_dir = std::filesystem::temp_directory_path(ec);
    const auto stamp = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
    const auto tmp = (ec ? impl_->run_dir : tmp_dir) /
                     ("ta_mainline_" + std::to_string(stamp) + "_" +
                      std::to_string(reinterpret_cast<uintptr_t>(&out)) +
                      ".tmp");
    auto quote_cmd = [](const std::string & s) {
        return "\"" + s + "\"";
    };
    const std::string command =
        "git -C " + quote_cmd(impl_->config.repo) + " show " +
        quote_cmd(mainline + ":" + rel_path) + " > " +
        quote_cmd(tmp.u8string()) + " 2>nul";
    tools::Context ctx(impl_->config.repo);
    const std::string result =
        tools::run_command_cap(ctx, command, 30000, 1024 * 1024);
    const bool cmd_ok = result.find("[exit code 0]") != std::string::npos;
    if (!cmd_ok) {
        std::filesystem::remove(tmp, ec);
        err = body(result);
        if (err.empty()) err = "not found in mainline: " + rel_path;
        return false;
    }
    std::ifstream in(tmp, std::ios::binary);
    if (!in) {
        std::filesystem::remove(tmp, ec);
        err = "cannot read temporary mainline file: " + tmp.u8string();
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(in),
               std::istreambuf_iterator<char>());
    in.close();
    std::filesystem::remove(tmp, ec);
    err.clear();
    return true;
}

bool DuelProject::sync_workspace(const std::string & agent_id, bool & conflict,
                                 std::string & err, bool * auto_merged) {
    conflict = false;
    if (auto_merged) *auto_merged = false;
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
        // Never force one side here. A single-file deliverable conflicts on
        // every sync once mainline has moved, and "-X ours" would silently
        // discard all mainline changes (the candidate is the current branch).
        // Report the conflict so the caller can reset the candidate to
        // mainline or drop the stale candidate; the worktree is left exactly
        // as it was before the aborted merge.
        conflict = true;
        if (err.empty()) err = out.empty() ? "merge conflict" : out;
        return false;
    }
    err.clear();
    return true;
}

bool DuelProject::adopt_candidate(const std::string & agent_id, int round,
                                  const std::string & message,
                                  std::string & after, std::string & tag,
                                  std::string & reason, std::string & err) {
    reason.clear();
    err.clear();
    if (!impl_->bootstrapped) {
        err = "duel project is not bootstrapped";
        return false;
    }
    const std::string path = impl_->workspace_locked(agent_id);
    if (path.empty()) {
        err = "unknown candidate workspace: " + agent_id;
        reason = "candidate_unreadable";
        return false;
    }
    workspace::GitRepo git(impl_->config.repo);
    std::string before = impl_->mainline_locked(err);
    if (before.empty()) return false;
    std::string candidate;
    if (!commit_candidate(agent_id, round, candidate, err)) {
        reason = "commit_failed";
        return false;
    }
    const workspace::GitResult tree_r =
        git.run_at(path, {"rev-parse", candidate + "^{tree}"}, 30000);
    if (!tree_r.ok) {
        err = "cannot read candidate tree: " + tree_r.output;
        reason = "candidate_unreadable";
        return false;
    }
    const std::string tree = trim(body(tree_r.output));
    if (tree.empty()) {
        err = "candidate tree is empty";
        reason = "candidate_unreadable";
        return false;
    }
    // A promotion must change the deliverable content. Reject candidates whose
    // tree is identical to the current mainline so a no-op iteration can never
    // be counted as a mainline update.
    const workspace::GitResult before_tree_r =
        git.run({"rev-parse", before + "^{tree}"}, 30000);
    if (before_tree_r.ok &&
        trim(body(before_tree_r.output)) == tree) {
        err = "candidate tree is identical to mainline (no effective changes)";
        reason = "no_changes";
        return false;
    }
    const std::string msg =
        message.empty() ? "dev " + agent_id + " mainline adopt round " +
                              std::to_string(round)
                        : message;
    const workspace::GitResult ct = git.run(
        {"-c", "commit.gpgsign=false", "commit-tree", tree, "-p", before,
         "-m", msg},
        30000);
    if (!ct.ok) {
        err = "mainline adopt commit failed: " + ct.output;
        reason = "commit_failed";
        return false;
    }
    const std::string new_commit = trim(body(ct.output));
    if (new_commit.empty()) {
        err = "mainline adopt commit is empty";
        reason = "commit_failed";
        return false;
    }
    return commit_promotion(before, new_commit, round, agent_id, after, tag,
                            reason, err);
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

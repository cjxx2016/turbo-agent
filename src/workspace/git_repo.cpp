#include "git_repo.h"

#include "../tools.h"

#include <cstdio>
#include <cstdlib>
#include <utility>

namespace workspace {
namespace {

bool safe_arg(const std::string & s) {
    return s.find_first_of("\"\r\n%") == std::string::npos;
}

std::string quote(const std::string & s) {
    return "\"" + s + "\"";
}

std::string trim(std::string s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' ||
                     s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

std::string body_after_header(const std::string & output) {
    const size_t nl = output.find('\n');
    std::string body = nl == std::string::npos ? std::string() : output.substr(nl + 1);
    if (trim(body) == "(no output)") {
        return {};
    }
    return body;
}

GitResult parse_result(const std::string & raw) {
    GitResult r;
    r.output = raw;
    const size_t pos = raw.find("[exit code ");
    if (pos != std::string::npos) {
        int code = -1;
        if (sscanf(raw.c_str() + pos, "[exit code %d]", &code) == 1) {
            r.exit_code = code;
            r.ok = code == 0;
        }
    }
    return r;
}

} // namespace

GitRepo::GitRepo(std::string repo) : repo_(std::move(repo)) {}

GitResult GitRepo::run(const std::vector<std::string> & args, int timeout_ms) const {
    return run_at(repo_, args, timeout_ms);
}

GitResult GitRepo::run_at(const std::string & worktree,
                          const std::vector<std::string> & args,
                          int timeout_ms) const {
    const std::string cwd = worktree.empty() ? repo_ : worktree;
    if (cwd.empty()) {
        return {false, -1, "git repository path is empty"};
    }
    std::string command = "git -C " + quote(cwd) + " -c core.longpaths=true";
    for (const auto & arg : args) {
        if (!safe_arg(arg)) {
            return {false, -1, "unsafe git argument"};
        }
        command += " " + quote(arg);
    }
    tools::Context ctx(cwd);
    return parse_result(tools::run_command_cap(ctx, command, timeout_ms, 1024 * 1024));
}

bool GitRepo::head(std::string & out, std::string & err) const {
    const GitResult r = run({"rev-parse", "HEAD"}, 30000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    out = trim(body_after_header(r.output));
    err.clear();
    return !out.empty();
}

bool GitRepo::head_at(const std::string & worktree, std::string & out,
                      std::string & err) const {
    return head_from(worktree, out, err);
}

bool GitRepo::resolve_ref(const std::string & ref, std::string & out,
                          std::string & err) const {
    const GitResult r = run({"rev-parse", "--verify", ref}, 30000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    out = trim(body_after_header(r.output));
    err.clear();
    return !out.empty();
}

bool GitRepo::current_branch(const std::string & worktree, std::string & out,
                             std::string & err) const {
    const GitResult r = run_at(worktree, {"rev-parse", "--abbrev-ref", "HEAD"}, 30000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    out = trim(body_after_header(r.output));
    err.clear();
    return true;
}

bool GitRepo::is_ancestor(const std::string & ancestor, const std::string & descendant,
                          bool & out, std::string & err) const {
    const GitResult r = run({"merge-base", "--is-ancestor", ancestor, descendant}, 30000);
    out = r.ok;
    if (r.exit_code == 128) {
        err = r.output;
        return false;
    }
    err.clear();
    return true;
}

bool GitRepo::is_clean(const std::string & worktree, bool & out,
                       std::string & err) const {
    const GitResult r =
        run_at(worktree,
               {"status", "--porcelain", "--untracked-files=normal",
                "--ignore-submodules=none"},
               60000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    out = trim(body_after_header(r.output)).empty();
    err.clear();
    return true;
}

bool GitRepo::worktree_add(const std::string & base_ref, const std::string & branch,
                           const std::string & path, std::string & err) const {
    // Internal workspaces must not run user checkout/commit hooks.
    GitResult r = run({"-c", "core.hooksPath=NUL", "worktree", "add", "-b",
                       branch, path, base_ref}, 120000);
    if (!r.ok) {
        // Resume case: the branch already exists. Attach a worktree to it.
        GitResult attach = run({"-c", "core.hooksPath=NUL", "worktree", "add",
                                path, branch}, 120000);
        if (!attach.ok) {
            err = r.output + "\n" + attach.output;
            return false;
        }
    }
    err.clear();
    return true;
}

bool GitRepo::worktree_add_detached(const std::string & base_ref,
                                    const std::string & path,
                                    std::string & err) const {
    const GitResult r =
        run({"-c", "core.hooksPath=NUL", "worktree", "add", "--detach", path,
             base_ref},
            120000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    err.clear();
    return true;
}

bool GitRepo::worktree_remove(const std::string & path, bool force,
                              std::string & err) const {
    std::vector<std::string> args = {"worktree", "remove"};
    if (force) args.push_back("--force");
    args.push_back(path);
    const GitResult r = run(args, 120000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    err.clear();
    return true;
}

bool GitRepo::worktree_list(std::string & out, std::string & err) const {
    const GitResult r = run({"worktree", "list", "--porcelain"}, 30000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    out = body_after_header(r.output);
    err.clear();
    return true;
}

bool GitRepo::commit_all(const std::string & worktree, const std::string & message,
                         std::string & commit, std::string & err) const {
    if (!safe_arg(message)) {
        err = "unsafe commit message";
        return false;
    }
    GitResult r = run_at(worktree, {"add", "-A"}, 120000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    r = run_at(worktree,
               {"-c", "commit.gpgsign=false", "-c", "core.hooksPath=NUL",
                "commit", "--no-verify", "-m", message},
               120000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    return head_from(worktree, commit, err);
}

bool GitRepo::head_from(const std::string & worktree, std::string & out,
                        std::string & err) const {
    const GitResult r = run_at(worktree, {"rev-parse", "HEAD"}, 30000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    out = trim(body_after_header(r.output));
    err.clear();
    return !out.empty();
}

bool GitRepo::diff(const std::string & worktree, const std::string & base,
                   const std::string & head, std::string & out,
                   std::string & err) const {
    const GitResult r = run_at(worktree, {"diff", "--binary", base, head}, 120000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    out = body_after_header(r.output);
    err.clear();
    return true;
}

bool GitRepo::diff_stat(const std::string & worktree, const std::string & base,
                        const std::string & head, std::string & out,
                        std::string & err) const {
    const GitResult r = run_at(worktree, {"diff", "--stat", base, head}, 120000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    out = body_after_header(r.output);
    err.clear();
    return true;
}

bool GitRepo::merge(const std::string & worktree, const std::string & commit,
                    std::string & out, std::string & err) const {
    const GitResult r = run_at(
        worktree, {"-c", "core.hooksPath=NUL", "merge", "--no-ff", commit},
        300000);
    out = body_after_header(r.output);
    if (!r.ok) {
        err = out.empty() ? "git merge failed" : out;
        return false;
    }
    err.clear();
    return true;
}

bool GitRepo::merge_abort(const std::string & worktree, std::string & err) const {
    const GitResult r = run_at(worktree, {"merge", "--abort"}, 120000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    err.clear();
    return true;
}

bool GitRepo::conflicts(const std::string & worktree, std::string & out,
                        std::string & err) const {
    const GitResult r = run_at(worktree, {"diff", "--name-only", "--diff-filter=U"},
                               60000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    out = body_after_header(r.output);
    err.clear();
    return true;
}

bool GitRepo::update_ref_cas(const std::string & ref, const std::string & new_commit,
                             const std::string & old_commit, std::string & err) const {
    const GitResult r =
        run({"-c", "core.hooksPath=NUL", "update-ref", ref, new_commit,
             old_commit},
            60000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    err.clear();
    return true;
}

bool GitRepo::tag(const std::string & name, const std::string & commit,
                  std::string & err) const {
    const GitResult r = run({"tag", name, commit}, 60000);
    if (!r.ok) {
        err = r.output;
        return false;
    }
    err.clear();
    return true;
}

} // namespace workspace

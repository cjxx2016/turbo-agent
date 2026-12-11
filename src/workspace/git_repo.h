#pragma once

// Structured git operations for multi-worktree workflows.
//
// The class is intentionally policy-free: it exposes primitives (commit,
// diff, merge, abort, CAS ref update, tag) and never decides when a branch
// should be merged. Callers own branch topology and merge policy.

#include <string>
#include <vector>

namespace workspace {

struct GitResult {
    bool ok = false;
    int exit_code = -1;
    std::string output;
};

class GitRepo {
public:
    explicit GitRepo(std::string repo);

    const std::string & root() const { return repo_; }
    GitResult run(const std::vector<std::string> & args, int timeout_ms = 120000) const;
    GitResult run_at(const std::string & worktree,
                     const std::vector<std::string> & args,
                     int timeout_ms = 120000) const;

    bool head(std::string & out, std::string & err) const;
    bool head_at(const std::string & worktree, std::string & out,
                 std::string & err) const;
    bool resolve_ref(const std::string & ref, std::string & out, std::string & err) const;
    bool current_branch(const std::string & worktree, std::string & out,
                        std::string & err) const;
    bool is_ancestor(const std::string & ancestor, const std::string & descendant,
                     bool & out, std::string & err) const;
    bool is_clean(const std::string & worktree, bool & out, std::string & err) const;

    bool worktree_add(const std::string & base_ref, const std::string & branch,
                      const std::string & path, std::string & err) const;
    bool worktree_add_detached(const std::string & base_ref, const std::string & path,
                               std::string & err) const;
    bool worktree_remove(const std::string & path, bool force, std::string & err) const;
    bool worktree_list(std::string & out, std::string & err) const;

    bool commit_all(const std::string & worktree, const std::string & message,
                    std::string & commit, std::string & err) const;
    bool diff(const std::string & worktree, const std::string & base,
              const std::string & head, std::string & out, std::string & err) const;
    bool diff_stat(const std::string & worktree, const std::string & base,
                   const std::string & head, std::string & out, std::string & err) const;

    bool merge(const std::string & worktree, const std::string & commit,
               std::string & out, std::string & err) const;
    bool merge_abort(const std::string & worktree, std::string & err) const;
    bool conflicts(const std::string & worktree, std::string & out,
                   std::string & err) const;

    bool update_ref_cas(const std::string & ref, const std::string & new_commit,
                        const std::string & old_commit, std::string & err) const;
    bool tag(const std::string & name, const std::string & commit,
             std::string & err) const;

private:
    bool head_from(const std::string & worktree, std::string & out,
                   std::string & err) const;
    std::string repo_;
};

} // namespace workspace

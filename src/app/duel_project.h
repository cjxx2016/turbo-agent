#pragma once

// Git-backed project surface for the scripted duel. It exposes policy-free
// primitives: bootstrap a repo (including empty directories), allocate agent
// worktrees, diff a candidate, promote a candidate through integration/gates/
// mainline CAS, and sync/reset candidate workspaces.
//
// The NL scripts own every decision: when to bootstrap, which agents exist,
// who reviews whom, which candidate wins, and when to sync or reset.

#include <memory>
#include <string>
#include <vector>

namespace app {

struct DuelProjectConfig {
    std::string repo;
    std::string base_ref = "HEAD";
    std::string mainline_ref = "refs/heads/ta/main";
    std::string worktree_root; // empty = <repo>/.turbo-agent/duel/worktrees
    std::string run_dir;       // empty = <repo>/.turbo-agent/duel
    std::vector<std::string> gate_commands; // trusted argv-less shell commands
    int gate_timeout_sec = 300;
    std::string initial_commit_message = "initial commit (turbo-agent)";
};

class DuelProject {
public:
    explicit DuelProject(DuelProjectConfig config);
    ~DuelProject();

    // Idempotent. Creates the directory, initializes git when the target is
    // not already the root of a worktree, commits existing files (or an empty
    // commit) when HEAD is missing, ensures the mainline branch, and excludes
    // the internal run/worktree directory from status.
    bool bootstrap(std::string & err);
    bool bootstrapped() const;

    // Allocates (or reuses) a worktree for an agent. `branch` empty means
    // ta/duel/<agent>; `base` empty means the current mainline commit.
    bool ensure_workspace(const std::string & agent_id, const std::string & branch,
                          const std::string & base, std::string & path,
                          std::string & err);
    std::string workspace_for(const std::string & agent_id) const;
    std::string mainline_commit(std::string & err) const;

    // Stages the candidate and returns its diff against mainline.
    std::string diff_for(const std::string & agent_id, std::string & err) const;
    // Compact `git diff --stat` summary (file names / line counts) so scripts
    // can judge scope and the single-file constraint without the full diff.
    std::string diff_stat_for(const std::string & agent_id,
                              std::string & err) const;

    // Commits the candidate, merges it in an integration worktree, runs the
    // gate commands, updates mainline by compare-and-swap, and tags the merge.
    // A candidate/mainline merge conflict is retried with "-X theirs" so the
    // reviewed candidate can still advance mainline; `auto_merged` reports it.
    // Returns false with reason "no_changes" when the candidate is clean; other
    // failures fill `err` and reason. A clean worktree that has mainline
    // checked out is a supported "mainline view": after the CAS it is advanced
    // with read-tree. A dirty view returns "mainline_view_dirty"; an added path
    // colliding with an untracked/ignored view path returns
    // "mainline_view_blocked"; an unreadable view returns
    // "mainline_view_unreadable". If the view refresh itself fails after the
    // ref has moved, promote returns false with reason
    // "mainline_view_refresh_failed" but still fills `after`/`tag` (mainline
    // did advance). Does NOT sync other candidates.
    bool promote(const std::string & agent_id, int round,
                 const std::string & message, std::string & before,
                 std::string & after, std::string & tag, std::string & reason,
                 std::string & err, bool * auto_merged = nullptr);

    // Merge mainline into a candidate worktree. `conflict` is true when the
    // merge failed and was aborted.
    bool sync_workspace(const std::string & agent_id, bool & conflict,
                        std::string & err, bool * auto_merged = nullptr);
    // Hard reset a candidate to mainline and remove untracked files.
    bool reset_workspace(const std::string & agent_id, std::string & err);

    std::string status_json(std::string & err) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

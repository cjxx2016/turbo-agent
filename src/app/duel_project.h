#pragma once

// Git-backed project surface for the scripted duel. It exposes policy-free
// primitives: bootstrap a repo (including empty directories), allocate agent
// worktrees, diff a candidate, promote a candidate through integration/gates/
// mainline CAS, and sync/reset candidate workspaces.
//
// The NL scripts own every decision: when to bootstrap, which agents exist,
// who reviews whom, which candidate wins, and when to sync or reset.

#include <map>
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
    std::map<std::string, std::string> workspaces_map() const;
    // Host-side completion commit for a developer candidate: stages/commits
    // only the worktree content (scratch files belong in the ignored
    // .turbo-agent/dev/<agent>/ directory). Existing commits are returned.
    bool commit_candidate(const std::string & agent_id, int round,
                          std::string & commit, std::string & err,
                          bool * changed = nullptr);
    std::string mainline_commit(std::string & err) const;
    // Read a text file from the current mainline commit (e.g. the carried
    // forward feature manifest tests/features.json). Returns false when the
    // path does not exist in mainline.
    bool read_mainline_file(const std::string & rel_path, std::string & out,
                            std::string & err) const;
    // True when the mainline commit has a non-empty tree (an existing project
    // counts as having a mainline; a fresh empty repository does not).
    bool mainline_has_content(std::string & err) const;

    // Stages the candidate and returns its diff against mainline.
    std::string diff_for(const std::string & agent_id, std::string & err) const;
    // Starting base of a candidate (merge-base of mainline and the candidate
    // HEAD). When mainline advanced after the candidate started, this is the
    // older commit the candidate actually edited, not the current mainline.
    std::string diff_base_for(const std::string & agent_id,
                              std::string & err) const;
    // Compact `git diff --stat` summary (file names / line counts) so scripts
    // can judge scope and the single-file constraint without the full diff.
    std::string diff_stat_for(const std::string & agent_id,
                              std::string & err) const;

    // First phase of a promotion: commits the candidate, merges it in the
    // integration worktree, and runs optional gate commands, but does NOT move
    // mainline. The returned integration worktree holds the exact tree that
    // would be promoted, so an NL verify agent can accept/reject it before the
    // ref advances. `before`/`merge_commit` feed commit_promotion().
    bool propose_promotion(const std::string & agent_id, int round,
                           const std::string & message, std::string & before,
                           std::string & merge_commit,
                           std::string & integration_path, std::string & reason,
                           std::string & err, bool * auto_merged = nullptr);

    // Second phase: re-checks mainline views, compare-and-swaps mainline to
    // merge_commit, tags the merge, and refreshes views. Call only after the NL
    // verify agent accepted the integration tree. A view-refresh failure still
    // fills `after`/`tag` (mainline advanced) and returns false with
    // "mainline_view_refresh_failed".
    bool commit_promotion(const std::string & before,
                          const std::string & merge_commit, int round,
                          const std::string & agent_id, std::string & after,
                          std::string & tag, std::string & reason,
                          std::string & err);

    // Convenience wrapper: propose + commit without an intermediate agent
    // review. Used by older callers/tests; the duel policy uses the two phases.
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

    // Merge mainline into a candidate worktree without forcing either side.
    // `conflict` is true when the merge failed, was aborted, and left the
    // candidate worktree untouched. Callers that want "start this round from
    // the current mainline" should use reset_workspace() instead.
    bool sync_workspace(const std::string & agent_id, bool & conflict,
                        std::string & err, bool * auto_merged = nullptr);
    // Hard reset a candidate to mainline and remove untracked files.
    bool reset_workspace(const std::string & agent_id, std::string & err);
    // Copy another candidate's committed tree into this candidate workspace
    // (used only when an evaluation judges this candidate FULL_LOSS to peer).
    bool copy_candidate(const std::string & dst_agent,
                        const std::string & src_agent, std::string & err);
    // Unconditionally replace the mainline deliverable with the candidate's
    // tree (creates a new mainline commit on top of the old mainline, CAS,
    // tag, and refreshes mainline views). Used for first-version bootstrap
    // and FULL_WIN adoption after an empty-context evaluation.
    bool adopt_candidate(const std::string & agent_id, int round,
                         const std::string & message, std::string & after,
                         std::string & tag, std::string & reason,
                         std::string & err);

    // Assistant-owned synthesis workspace. prepare_synthesis() resets a clean
    // worktree to the current mainline and returns its path; the NL synthesis
    // context edits that worktree with its tools. commit_synthesis() commits
    // the edited tree without moving mainline, so the normalize/verify/CAS
    // steps can still reject it.
    bool prepare_synthesis(std::string & before, std::string & path,
                           std::string & err);
    std::string synthesis_workspace() const;
    // Accepts both shapes: the agent left uncommitted edits, or the agent
    // committed its own synthesis on the synthesis branch. `before` is the
    // mainline commit the synthesis started from. Never moves mainline.
    bool commit_synthesis(const std::string & before, int round,
                          const std::string & message, std::string & commit,
                          std::string & reason, std::string & err);

    // Undo one promotion after the assistant's post-merge verification says
    // the new mainline is worse/broken. Generic CAS + view refresh; the
    // decision is entirely NL/agent policy.
    bool rollback_mainline(const std::string & after, const std::string & before,
                           std::string & err);

    std::string status_json(std::string & err) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

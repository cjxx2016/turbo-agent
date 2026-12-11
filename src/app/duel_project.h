#pragma once

// Git-backed project surface for the scripted duel. It owns the mainline ref,
// candidate worktrees, integration worktree and the validate/merge/CAS
// transaction. The NL scripts decide which candidate wins; this class only
// performs the requested git transaction.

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
};

class DuelProject {
public:
    explicit DuelProject(DuelProjectConfig config);
    ~DuelProject();

    bool prepare(std::string & err);
    bool prepared() const { return prepared_; }

    std::string workspace_for(const std::string & agent_id) const;
    std::string mainline_commit(std::string & err) const;
    std::string diff_for(const std::string & agent_id, std::string & err) const;
    // Commits the selected candidate, validates the merge, updates mainline by
    // CAS, tags it, and syncs the other candidates. `agent_id` is dev1/dev2/dev3.
    bool commit_and_merge(const std::string & agent_id, int round,
                          std::string & out, std::string & err);
    std::string status_json(std::string & err) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool prepared_ = false;
};

} // namespace app

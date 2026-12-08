#pragma once

// Git worktree lifecycle used by parallel agent workers. Each worker gets its
// own branch/worktree; the main worktree is never mutated by a worker.

#include <string>

namespace workspace {

struct Worktree {
    std::string path;
    std::string branch;
    std::string repo;
};

class WorkspaceManager {
public:
    bool create(const std::string & repo, const std::string & base_dir,
                const std::string & id, Worktree & out, std::string & err) const;
    bool remove(const Worktree & worktree, std::string & err) const;
};

} // namespace workspace

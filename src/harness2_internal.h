#pragma once

// Internal seams for the harness2 engine.
//
// harness2.cpp keeps the prompt/stage/selection/reflection logic; the
// filesystem, harness-tree and isolated-workspace machinery lives in
// harness2_support.cpp. Only the shared types and functions are declared
// here; the public surface stays in harness2.h.

#include "harness2.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace h2 {
namespace detail {

struct Deliverable {
    bool delivered = false;
    std::string text;
};

struct Rollout {
    std::string label;
    Tree harness;
    std::string answer;
    std::string trajectory;
    Deliverable deliverable;
    std::filesystem::path dir;
    bool ok = false;
};

struct PoolEntry {
    std::string label;
    Tree tree;
    std::string diff;
    std::string trajectory;
    std::string deliverable;
};

// Restores the process working directory (and tools::cwd) on scope exit.
struct CwdRestore {
    std::filesystem::path path;
    std::string cwd;
    CwdRestore(std::filesystem::path p, std::string c);
    ~CwdRestore();
};

// text helpers --------------------------------------------------------------
std::string brief(const std::string & s, std::size_t max_len);
std::string tagged(const std::string & text, const std::string & tag);
std::string trim_copy(std::string s);
std::string join_lines(const std::vector<std::string> & parts, const char * sep);
std::string read_text(const std::filesystem::path & p);
bool write_text(const std::filesystem::path & p, const std::string & content,
                std::string & err);
std::string timestamp_id();
bool is_always_on(const std::string & rel);

// harness tree --------------------------------------------------------------
Tree read_tree_at(const std::filesystem::path & dir);
bool write_tree(const std::filesystem::path & dir, const Tree & tree,
                std::string & err);
std::string validate_tree(Tree & tree);
std::string check_harness_dir(const std::filesystem::path & dir);

// isolated workspaces -------------------------------------------------------
bool copy_workspace(const std::filesystem::path & from,
                    const std::filesystem::path & to, std::string & err);
bool apply_workspace_diff(const std::filesystem::path & base,
                          const std::filesystem::path & result,
                          const std::filesystem::path & target,
                          std::string & err);
bool set_agent_cwd(const std::filesystem::path & path);

// rollouts ------------------------------------------------------------------
Rollout run_rollout(const AgentConfig & cfg,
                    const std::filesystem::path & snapshot,
                    const std::filesystem::path & dir,
                    const std::string & label, const Tree & tree,
                    const std::string & task);
PoolEntry entry_of(const Rollout & r, const Tree & baseline);

} // namespace detail
} // namespace h2

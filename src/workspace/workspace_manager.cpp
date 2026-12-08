#include "workspace_manager.h"

#include "../tools.h"

#include <filesystem>

namespace workspace {

namespace {

std::string quote(const std::string & s) {
    return "\"" + s + "\"";
}

bool ok_output(const std::string & output) {
    return output.find("[exit code 0]") != std::string::npos;
}

} // namespace

bool WorkspaceManager::create(const std::string & repo,
                              const std::string & base_dir,
                              const std::string & id,
                              Worktree & out,
                              std::string & err) const {
    err.clear();
    if (repo.empty() || id.empty()) {
        err = "repo and worktree id are required";
        return false;
    }
    const std::filesystem::path repo_path = std::filesystem::u8path(repo);
    const std::filesystem::path target =
        std::filesystem::u8path(base_dir) / std::filesystem::u8path(id);
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);

    tools::Context ctx(repo);
    const std::string branch = "ta/" + id;
    const std::string base = "git -C " + quote(repo_path.u8string()) + " ";

    std::string result = tools::run_command_cap(
        ctx, base + "worktree add -b " + quote(branch) + " " + quote(target.u8string()),
        120000, 32768);
    if (!ok_output(result)) {
        // Branch may already exist; attach a new worktree to it.
        result = tools::run_command_cap(
            ctx, base + "worktree add " + quote(target.u8string()) + " " + quote(branch),
            120000, 32768);
    }
    if (!ok_output(result)) {
        err = result;
        return false;
    }
    out.path = target.u8string();
    out.branch = branch;
    out.repo = repo_path.u8string();
    return true;
}

bool WorkspaceManager::remove(const Worktree & worktree, std::string & err) const {
    err.clear();
    tools::Context ctx(worktree.repo);
    const std::string command =
        "git -C " + quote(worktree.repo) + " worktree remove --force " +
        quote(worktree.path);
    const std::string result = tools::run_command_cap(ctx, command, 120000, 32768);
    if (!ok_output(result)) {
        err = result;
        return false;
    }
    return true;
}

} // namespace workspace

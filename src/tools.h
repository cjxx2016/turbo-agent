#pragma once

// agent tool implementations (Windows)
//
// Tool execution is context-bound: workspace, cancellation and the checkpoint
// belong to one task/agent, not to the process. The legacy overloads at the
// bottom keep older callers working while the runtime is migrated.

#include "core/contract.h"

#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace tools {

struct CheckpointState {
    std::mutex mu;
    bool active = false;
    std::string workspace;
    std::filesystem::path root;
};

struct Context {
    std::string workspace;
    std::atomic<bool> * cancel = nullptr;
    CheckpointState * checkpoint = nullptr;
    core::ToolPolicy tool_policy;
    // 0 keeps each tool's historical default; Agent sets a context-budget
    // derived slice for model-visible tool output.
    size_t output_cap_bytes = 0;

    Context() = default;
    explicit Context(std::string ws) : workspace(std::move(ws)) {}
    Context(const Context &) = delete;
    Context & operator=(const Context &) = delete;
};

// Resolve a path and enforce the context's read/write roots. Empty roots mean
// "the workspace is the only root"; absolute paths outside it are rejected.
bool path_allowed(const Context & ctx, const std::string & path, bool write,
                  std::string & err);

// Policy checks used by the agent dispatcher before invoking a tool.
bool write_allowed(const Context & ctx, std::string & err);
bool run_allowed(const Context & ctx, std::string & err);
bool web_allowed(const Context & ctx, std::string & err);
bool git_write_allowed(const Context & ctx, std::string & err);

// The agent installs its cancellation flag here; run_command polls it and
// terminates the whole process tree instead of leaving children behind.
void set_cancel_flag(std::atomic<bool> * flag);
bool cancel_requested();

// Lightweight task checkpoint for files changed through the file tools.
// run_command side effects are not captured; this covers the common
// write_file/append_file/edit_file path without copying an entire repository.
bool begin_checkpoint(const std::string & workspace, std::string & err);
void end_checkpoint();
bool restore_last_checkpoint(const std::string & workspace, int & restored,
                             int & removed, std::string & err);

bool begin_checkpoint(Context & ctx, std::string & err);
void end_checkpoint(Context & ctx);
bool restore_last_checkpoint(Context & ctx, int & restored, int & removed,
                             std::string & err);

// read UTF-8 text file, return line-numbered slice; offset/limit are 1-based line units
std::string read_file(Context & ctx, const std::string & path, int offset,
                      int limit, std::string & err);

// Create or replace a file atomically (same-directory temp + rename).
bool write_file(Context & ctx, const std::string & path,
                const std::string & content, std::string & err);

// create the file when missing, then append content at the end
// Append to a file, creating it (and parents) when missing.
bool append_file(Context & ctx, const std::string & path,
                 const std::string & content, std::string & err);

// exact-match search & replace; returns status message
// Exact-match replace with CRLF tolerance; returns a display summary.
std::string edit_file(Context & ctx, const std::string & path,
                      const std::string & old_text, const std::string & new_text,
                      bool replace_all, std::string & err);

// List directory entries (dirs end with "/"); empty on error.
std::string list_dir(Context & ctx, const std::string & path);

// recursive case-insensitive text search, skips VCS/build dirs and binary files
std::string search_text(Context & ctx, const std::string & root,
                        const std::string & pattern, int max_results);

// recursive file name search with * and ? wildcards (case-insensitive)
std::string find_files(Context & ctx, const std::string & root,
                       const std::string & pattern, int max_results);

// run a shell command (cmd.exe /c), capture merged stdout+stderr with exit code
std::string run_command(Context & ctx, const std::string & cmd, int timeout_ms);

// same, but caller controls the output cap (bytes)
std::string run_command_cap(Context & ctx, const std::string & cmd, int timeout_ms,
                           size_t cap = 16384);

// locate MSVC vcvars64.bat via vswhere; empty when not found
std::string detect_msvc_env();

// run "<script> && set" once and overlay the resulting variables onto this
// process, so every later run_command child inherits that environment
bool apply_env_script(const std::string & script);

// Read a text file for a console diff preview. Returns false for missing,
// binary or oversized files.
bool read_text_for_diff(Context & ctx, const std::string & path, size_t max_bytes,
                        std::string & out);

// Exposed for deterministic pagination tests; offsets are UTF-8 byte positions.
std::string web_text_window(const std::string & text, size_t offset, size_t max_bytes);

// Fetch URL and convert HTML to plain text. Return a UTF-8-safe byte window;
// next_offset in the result continues the same page when more detail is needed.
std::string web_fetch(const std::string & url, size_t offset = 0,
                      size_t max_bytes = 16384);

// Bing HTML search; returns numbered title/url/snippet blocks
std::string web_search(const std::string & query, int max_results);

// Git repository inspection/commit helpers. `paths` are repository-relative
// or absolute paths inside the work tree; commit requires an explicit list.
std::string git_run(Context & ctx, const std::string & action,
                    const std::string & path, bool staged,
                    const std::string & message,
                    const std::vector<std::string> & paths);
std::string git_root(const std::string & cwd);
std::string git_branch(const std::string & cwd);
std::string git_head(const std::string & cwd);

std::string html_to_text(const std::string & html);

// keep head + tail when over limit, insert a skip marker in the middle
std::string truncate_middle(const std::string & s, size_t max_bytes);

// current working directory used by legacy callers and the UI banner
extern std::string cwd;

// ---- legacy context-free overloads (tests, harness2, migration callers) ----
std::string read_file(const std::string & path, int offset, int limit, std::string & err);
bool write_file(const std::string & path, const std::string & content, std::string & err);
bool append_file(const std::string & path, const std::string & content, std::string & err);
std::string edit_file(const std::string & path, const std::string & old_text,
                      const std::string & new_text, bool replace_all, std::string & err);
std::string list_dir(const std::string & path);
std::string search_text(const std::string & root, const std::string & pattern, int max_results);
std::string find_files(const std::string & root, const std::string & pattern, int max_results);
std::string run_command(const std::string & cmd, int timeout_ms);
std::string run_command_cap(const std::string & cmd, int timeout_ms, size_t cap);
bool read_text_for_diff(const std::string & path, size_t max_bytes, std::string & out);
std::string git_run(const std::string & action, const std::string & path,
                    bool staged, const std::string & message,
                    const std::vector<std::string> & paths);

} // namespace tools

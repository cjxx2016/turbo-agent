#pragma once

// Static safety policy for tool calls.
//
// This is deliberately a deterministic, inspectable policy, not a model
// judgement. It answers three questions:
//   * Safe     - inside the workspace and not destructive
//   * Confirm  - touches a system/user path, deletes a file, or writes outside
//                the workspace; the user must approve it
//   * Severe   - destructive system operation; always rejected in auto mode
//
// The policy is conservative but not a sandbox: `run_command` can execute
// arbitrary programs. It is the first guardrail, not a replacement for OS
// isolation.

#include "json.hpp"

#include <string>

namespace policy {

enum class Risk {
    Safe,
    Confirm,
    Severe,
};

enum class Decision {
    Deny,
    AllowOnce,
    Always,      // this approval key for the rest of the session
    AllowRound,  // all remaining confirmations for the current task
};

struct Request {
    Risk risk = Risk::Safe;
    std::string tool;
    std::string summary; // short, display-safe description
    std::string target;  // normalized path or command
    std::string reason;  // why confirmation/rejection is needed
    std::string key;     // key used by "always allow" for this session
};

// Classify one tool call. `cwd` is the workspace root (tools::cwd).
Request classify(const std::string & tool, const nlohmann::json & args,
                 const std::string & cwd);

// True for tools that can modify the filesystem or run a process.
bool is_mutating_tool(const std::string & tool);

const char * risk_label(Risk risk);

// Exposed for policy tests and diagnostics.
std::string normalize_path(const std::string & path, const std::string & cwd);
bool path_within(const std::string & path, const std::string & root);
bool is_system_path(const std::string & path);
bool is_user_path(const std::string & path);
bool is_destructive_command(const std::string & command);

} // namespace policy

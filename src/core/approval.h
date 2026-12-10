#pragma once

// Shell-facing approval contract.
//
// The UI must be able to ask the user about a dangerous tool call without
// knowing how the policy implementation classifies or records it. This header
// is the only approval vocabulary shared by the shell and the runtime bridge;
// the concrete policy (risk rules, logging, "always allow" bookkeeping) stays
// in src/policy.h and is adapted at the endpoint boundary.

#include <functional>
#include <string>

namespace core {

enum class ApprovalRisk {
    Safe,
    Confirm,
    Severe,
};

enum class ApprovalDecision {
    Deny,
    AllowOnce,
    Always,      // this approval key for the rest of the session
    AllowRound,  // all remaining confirmations for the current task
};

struct ApprovalRequest {
    ApprovalRisk risk = ApprovalRisk::Safe;
    std::string tool;
    std::string summary; // short, display-safe description
    std::string target;  // normalized path or command
    std::string reason;  // why confirmation/rejection is needed
    std::string key;     // key used by "always allow" for this session
};

using ApprovalHandler =
    std::function<ApprovalDecision(const ApprovalRequest &)>;

} // namespace core

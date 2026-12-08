#pragma once

// Composition helper for the first migration slice. It wires a borrowed
// Agent into a LocalAgentEndpoint, registers it, and runs SingleAgentFlow.
// The interactive TUI still uses the legacy path until the shell is migrated.

#include "../agent.h"
#include "../policy.h"

#include <functional>
#include <memory>
#include <string>

namespace app {

struct FlowRunOptions {
    std::string agent_id = "local";
    std::string role = "developer";
    std::function<policy::Decision(const policy::Request &)> approval;
    std::shared_ptr<AgentObserver> legacy_observer;
};

int run_single_flow(Agent & agent, const std::string & prompt,
                    const FlowRunOptions & options);

} // namespace app

#pragma once

// Real local AI slot for Say scripts. It runs the native Agent tool loop in
// yolo mode inside the workspace assigned to the logical agent. The slot keeps
// one context::Manager per Say agent so conversations survive across calls.

#include "../agent.h"
#include "../runtime/agent_session.h"

#include <functional>
#include <string>

namespace app {

class LocalAgentSlot {
public:
    // The workspace can depend on the NLSay context: the assistant uses the
    // same agent for synthesis and verification, but the synthesis context
    // must edit the integration/synthesis tree instead of its own worktree.
    using WorkspaceResolver = std::function<std::string(
        const std::string & agent_id, const std::string & context)>;

    LocalAgentSlot(AgentConfig base, WorkspaceResolver workspace_for);

    // `context` is the agent's active NLSay context. Each context keeps its
    // own model session so work/self-review/cross-review do not pollute each
    // other.
    std::string run(const std::string & agent_id, const std::string & context,
                    const std::string & prompt, std::string & err);

private:
    AgentConfig base_;
    WorkspaceResolver workspace_for_;
    runtime::AgentSessions sessions_;
};

} // namespace app

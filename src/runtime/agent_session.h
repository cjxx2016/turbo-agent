#pragma once

// Logical agent identity, independent of any execution slot.
//
// An AgentSession owns (via the shared context store) the conversation state
// and the base configuration for one logical agent. A slot constructs an Agent
// for each task using this session's context and a task-specific workspace.
// The session mutex serializes tasks for the same agent even if they are
// submitted to different slots.

#include "../agent.h"
#include "../context/store.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace runtime {

struct AgentSession {
    std::string id;
    std::string context_id;
    context::Manager * context = nullptr;
    AgentConfig base;
    std::mutex run_mu;
};

class AgentSessions {
public:
    // Create on first use. `context_id` defaults to `agent_id`; `sessions_dir`
    // defaults to base.sessions_dir, then <base.workspace>/.turbo-agent/sessions.
    std::shared_ptr<AgentSession> get_or_create(const std::string & agent_id,
                                                const std::string & context_id,
                                                const AgentConfig & base,
                                                const std::string & sessions_dir,
                                                std::string & err);

    std::shared_ptr<AgentSession> find(const std::string & agent_id) const;
    std::vector<std::string> ids() const;
    size_t size() const;

private:
    mutable std::mutex mu_;
    context::Store contexts_;
    std::map<std::string, std::shared_ptr<AgentSession>> sessions_;
};

} // namespace runtime

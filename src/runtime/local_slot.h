#pragma once

// Local execution slot backed by llama-server / an OpenAI-compatible endpoint.
// Unlike LocalAgentEndpoint, it does not own a long-lived Agent: each task is
// constructed with Task.workspace and the AgentSession's context, so the same
// logical agent can move between slots and candidate worktrees.

#include "../core/contract.h"
#include "agent_session.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace runtime {

class LocalSlot : public core::AgentEndpoint {
public:
    LocalSlot(core::SlotId id, std::string role, AgentConfig base,
              AgentSessions & sessions);
    ~LocalSlot() override;

    core::AgentInfo info() const override;
    bool healthy(std::string & err) override;
    void start(const core::Task & task, core::EventSink sink,
               core::ResultCallback done) override;
    void cancel(const core::TaskId & task_id) override;

private:
    void refresh_info();

    core::SlotId id_;
    std::string role_;
    AgentConfig base_;
    AgentSessions & sessions_;
    core::AgentInfo info_;

    std::mutex mu_;
    std::thread worker_;
    bool busy_ = false;
    core::TaskId current_task_;
    std::atomic<bool> cancelled_{false};
    Agent * active_agent_ = nullptr;
};

} // namespace runtime

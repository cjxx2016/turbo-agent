#pragma once

// Local agent endpoint: adapts the existing Agent loop to core::AgentEndpoint.
//
// It owns or borrows one Agent and runs one task at a time; the orchestration
// layer never touches Agent internals. The legacy AgentObserver bridge keeps
// console output intact while events are also available to projections. The
// shell's core::ApprovalHandler is translated to the policy types here, so the
// UI never includes policy.h.

#include "../core/approval.h"
#include "../core/contract.h"
#include "../agent.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace runtime {

class LocalAgentEndpoint : public core::AgentEndpoint {
public:
    // Borrow an Agent owned by the caller (used by the existing CLI path).
    LocalAgentEndpoint(core::AgentId id, std::string role, Agent & agent);
    // Own an Agent constructed from a config (used by future multi-agent flows).
    LocalAgentEndpoint(core::AgentId id, std::string role, AgentConfig cfg);
    ~LocalAgentEndpoint() override;

    core::AgentInfo info() const override;
    bool healthy(std::string & err) override;
    void start(const core::Task & task, core::EventSink sink,
               core::ResultCallback done) override;
    void cancel(const core::TaskId & task_id) override;

    // The shell speaks the core approval vocabulary. The endpoint adapts it
    // to the policy types used by the Agent loop; neither side sees the other.
    void set_approval_handler(core::ApprovalHandler handler);
    void set_legacy_observer(std::shared_ptr<AgentObserver> observer);

private:
    void refresh_info();

    core::AgentInfo info_;
    std::unique_ptr<Agent> owned_;
    Agent * agent_ = nullptr;

    std::mutex mu_;
    std::shared_ptr<AgentObserver> legacy_;
    core::ApprovalHandler approval_;
    std::thread worker_;
    bool busy_ = false;
    core::TaskId current_task_;
    std::atomic<bool> cancelled_{false};
};

} // namespace runtime

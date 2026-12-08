#pragma once

// Local agent endpoint: adapts the existing Agent loop to core::AgentEndpoint.
//
// This is the first runtime adapter. It owns or borrows one Agent and runs one
// task at a time; the orchestration layer never touches Agent internals. The
// legacy AgentObserver bridge keeps the current console/TUI output intact
// while events are also available to projections.

#include "../core/contract.h"
#include "../agent.h"
#include "../policy.h"

#include <atomic>
#include <functional>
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

    void set_approval_handler(
        std::function<policy::Decision(const policy::Request &)> handler);
    void set_legacy_observer(std::shared_ptr<AgentObserver> observer);

private:
    void refresh_info();

    core::AgentInfo info_;
    std::unique_ptr<Agent> owned_;
    Agent * agent_ = nullptr;

    std::mutex mu_;
    std::shared_ptr<AgentObserver> legacy_;
    std::function<policy::Decision(const policy::Request &)> approval_;
    std::thread worker_;
    bool busy_ = false;
    core::TaskId current_task_;
    std::atomic<bool> cancelled_{false};
};

} // namespace runtime

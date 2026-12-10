#pragma once

// Single-agent flow used by every shell mode: it turns one prompt into one
// core::Task and aggregates the endpoint's semantic events and terminal
// result. The flow never knows which concrete Agent or process implements the
// endpoint.

#include "flow.h"

#include <string>

namespace orchestration {

class SingleAgentFlow : public Flow {
public:
    explicit SingleAgentFlow(core::AgentId agent_id);

    std::string id() const override { return "single"; }
    FlowOutcome run(const FlowRequest & request,
                    core::EndpointRegistry & endpoints,
                    core::EventBus & events) override;

private:
    core::AgentId agent_id_;
};

} // namespace orchestration

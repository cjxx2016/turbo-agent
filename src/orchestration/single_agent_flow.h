#pragma once

// Minimal flow used by the first migration slice: one endpoint, one task.
// It proves the Agent -> Event/Result -> EventBus path without changing the
// existing interactive REPL/TUI wiring.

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

#pragma once

// Orchestration contracts. A flow is a component that turns a user request
// into one or more AgentEndpoint tasks; it never renders and never touches a
// concrete Agent class.

#include "../core/contract.h"
#include "../core/endpoint_registry.h"
#include "../core/event_bus.h"

#include <string>

namespace orchestration {

struct FlowRequest {
    std::string run_id;
    std::string prompt;
    std::string workspace;
    nlohmann::json params = nlohmann::json::object();
};

struct FlowOutcome {
    bool ok = false;
    core::Result result;
    std::string error;
};

class Flow {
public:
    virtual ~Flow() = default;
    virtual std::string id() const = 0;
    virtual FlowOutcome run(const FlowRequest & request,
                            core::EndpointRegistry & endpoints,
                            core::EventBus & events) = 0;
};

} // namespace orchestration

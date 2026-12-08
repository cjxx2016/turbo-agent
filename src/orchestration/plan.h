#pragma once

// Declarative flow plan: steps, dependencies and per-step configuration.
// FlowEngine executes the DAG; step executors are plugins.

#include "../core/contract.h"
#include "../core/endpoint_registry.h"
#include "../core/event_bus.h"

#include <map>
#include <string>
#include <vector>

namespace orchestration {

struct Step {
    std::string id;
    std::string type = "agent"; // agent | custom registered type
    std::string agent_id;
    std::string prompt;         // supports {{input}} and {{steps.<id>}}
    std::vector<std::string> needs;
    nlohmann::json config = nlohmann::json::object();
};

struct FlowPlan {
    std::string id = "plan";
    std::vector<Step> steps;
    nlohmann::json policy = nlohmann::json::object();
};

struct StepResult {
    bool ok = false;
    std::string text;
    core::Result result;
};

struct FlowContext {
    core::EndpointRegistry & endpoints;
    core::EventBus & events;
    std::string input;
    std::map<std::string, StepResult> results;

    FlowContext(core::EndpointRegistry & e, core::EventBus & b)
        : endpoints(e), events(b) {}
};

} // namespace orchestration

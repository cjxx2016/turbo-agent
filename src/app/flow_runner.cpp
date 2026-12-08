#include "flow_runner.h"

#include "../core/endpoint_registry.h"
#include "../core/event_bus.h"
#include "../orchestration/single_agent_flow.h"
#include "../runtime/local_agent_endpoint.h"

#include <cstdio>
#include <filesystem>
#include <memory>

namespace app {

int run_single_flow(Agent & agent, const std::string & prompt,
                    const FlowRunOptions & options) {
    core::EventBus events;
    core::EndpointRegistry endpoints;

    auto endpoint = std::make_shared<runtime::LocalAgentEndpoint>(
        options.agent_id, options.role, agent);
    endpoint->set_legacy_observer(options.legacy_observer);
    if (options.approval) {
        endpoint->set_approval_handler(options.approval);
    }
    endpoints.add(endpoint);

    orchestration::SingleAgentFlow flow(options.agent_id);
    orchestration::FlowRequest request;
    request.run_id = "cli-" + std::to_string(core::now_ms());
    request.prompt = prompt;
    request.workspace = std::filesystem::current_path().u8string();

    const orchestration::FlowOutcome outcome = flow.run(request, endpoints, events);
    if (!outcome.ok) {
        std::fprintf(stderr, "[flow] %s\n", outcome.error.c_str());
        return 1;
    }
    if (!options.legacy_observer && !outcome.result.summary.empty()) {
        std::printf("%s\n", outcome.result.summary.c_str());
    }
    return 0;
}

} // namespace app

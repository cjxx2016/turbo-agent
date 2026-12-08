#include "single_agent_flow.h"

#include <atomic>
#include <exception>
#include <future>
#include <memory>
#include <utility>

namespace orchestration {

SingleAgentFlow::SingleAgentFlow(core::AgentId agent_id)
    : agent_id_(std::move(agent_id)) {}

FlowOutcome SingleAgentFlow::run(const FlowRequest & request,
                                 core::EndpointRegistry & endpoints,
                                 core::EventBus & events) {
    FlowOutcome outcome;
    const auto endpoint = endpoints.get(agent_id_);
    if (!endpoint) {
        outcome.error = "no endpoint registered as '" + agent_id_ + "'";
        outcome.result.status = "failed";
        outcome.result.summary = outcome.error;
        return outcome;
    }

    const std::string run_id = request.run_id.empty()
        ? "flow-" + std::to_string(core::now_ms()) : request.run_id;
    core::Task task;
    task.id = run_id + ":task:1";
    task.run_id = run_id;
    task.agent_id = agent_id_;
    task.prompt = request.prompt;
    task.workspace = request.workspace;
    task.input = request.params;

    // Keep the promise alive through the callback even if an endpoint returns
    // late or start() throws after scheduling the worker.
    auto promise = std::make_shared<std::promise<core::Result>>();
    auto future = promise->get_future();
    auto completed = std::make_shared<std::atomic<bool>>(false);

    try {
        endpoint->start(
            task,
            [&events](const core::Event & event) { events.publish(event); },
            [promise, completed](const core::Result & result) {
                if (!completed->exchange(true)) {
                    promise->set_value(result);
                }
            });
    } catch (const std::exception & e) {
        outcome.error = std::string("endpoint start failed: ") + e.what();
        outcome.result.task_id = task.id;
        outcome.result.run_id = task.run_id;
        outcome.result.agent_id = task.agent_id;
        outcome.result.status = "failed";
        outcome.result.summary = outcome.error;
        return outcome;
    } catch (...) {
        outcome.error = "endpoint start failed";
        outcome.result.task_id = task.id;
        outcome.result.run_id = task.run_id;
        outcome.result.agent_id = task.agent_id;
        outcome.result.status = "failed";
        outcome.result.summary = outcome.error;
        return outcome;
    }

    outcome.result = future.get();
    outcome.ok = outcome.result.ok;
    if (!outcome.ok) {
        outcome.error = outcome.result.summary.empty()
            ? "task " + outcome.result.status : outcome.result.summary;
    }
    return outcome;
}

} // namespace orchestration

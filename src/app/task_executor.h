#pragma once

// Task execution seam for the interactive shell. The default implementation
// keeps the current Agent path; FlowTaskExecutor routes the same prompt through
// SingleAgentFlow + LocalAgentEndpoint so the shell can opt into the new kernel
// without changing its rendering/approval code yet.

#include "../agent.h"
#include "../core/endpoint_registry.h"
#include "../core/event_bus.h"
#include "../orchestration/single_agent_flow.h"
#include "../presentation/event_log.h"
#include "../presentation/transcript_projection.h"
#include "../runtime/local_agent_endpoint.h"

#include <functional>
#include <memory>
#include <string>

namespace app {

class TaskExecutor {
public:
    virtual ~TaskExecutor() = default;
    virtual std::string run(const std::string & prompt) = 0;
    virtual void cancel() = 0;
};

class AgentTaskExecutor : public TaskExecutor {
public:
    explicit AgentTaskExecutor(Agent & agent) : agent_(agent) {}
    std::string run(const std::string & prompt) override;
    void cancel() override;

private:
    Agent & agent_;
};

class FlowTaskExecutor : public TaskExecutor {
public:
    using ViewModelSink = std::function<void(const presentation::ViewModel &)>;

    FlowTaskExecutor(Agent & agent, std::shared_ptr<AgentObserver> legacy,
                     std::function<policy::Decision(const policy::Request &)> approval,
                     ViewModelSink view_sink = {});
    ~FlowTaskExecutor() override;

    std::string run(const std::string & prompt) override;
    void cancel() override;

private:
    Agent & agent_;
    std::shared_ptr<AgentObserver> legacy_;
    core::EventBus events_;
    core::EndpointRegistry endpoints_;
    std::shared_ptr<runtime::LocalAgentEndpoint> endpoint_;
    orchestration::SingleAgentFlow flow_;
    presentation::TranscriptProjection projection_;
    std::unique_ptr<presentation::EventLog> event_log_;
    ViewModelSink view_sink_;
    core::EventBus::Subscription projection_sub_ = 0;
};

} // namespace app

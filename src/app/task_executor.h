#pragma once

// Task execution seam for the interactive shell.
//
// The shell does not run an Agent loop. It submits a prompt through
// FlowTaskExecutor, which owns the flow kernel wiring (endpoint registry,
// event bus, projection and event log) behind a pimpl. Agent and runtime
// headers are therefore absent from this interface: the composition root
// supplies the concrete Agent, and the shell only sees prompts, cancels and
// read-model snapshots.

#include "../core/approval.h"
#include "../presentation/view_model.h"

#include <functional>
#include <memory>
#include <string>

struct Agent;
class AgentObserver;

namespace app {

class TaskExecutor {
public:
    virtual ~TaskExecutor() = default;
    virtual std::string run(const std::string & prompt) = 0;
    virtual void cancel() = 0;
};

class FlowTaskExecutor : public TaskExecutor {
public:
    using ViewModelSink = std::function<void(const presentation::ViewModel &)>;

    // mode selects the endpoint task inside the flow: "task" (the normal
    // interactive loop) or "harness2" (the recursive harnessing workflow).
    FlowTaskExecutor(Agent & agent, std::shared_ptr<AgentObserver> legacy,
                     core::ApprovalHandler approval,
                     ViewModelSink view_sink = {},
                     std::string mode = "task");
    ~FlowTaskExecutor() override;

    std::string run(const std::string & prompt) override;
    void cancel() override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

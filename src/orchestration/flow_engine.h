#pragma once

#include "plan.h"
#include "step_executor.h"

#include <map>
#include <memory>
#include <string>

namespace orchestration {

class FlowEngine {
public:
    void register_executor(std::shared_ptr<StepExecutor> executor);
    bool run(const FlowPlan & plan, FlowContext & ctx, std::string & err);

private:
    std::map<std::string, std::shared_ptr<StepExecutor>> executors_;
};

} // namespace orchestration

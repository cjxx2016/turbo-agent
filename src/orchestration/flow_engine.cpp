#include "flow_engine.h"

#include <set>
#include <utility>

namespace orchestration {

void FlowEngine::register_executor(std::shared_ptr<StepExecutor> executor) {
    if (!executor) {
        return;
    }
    executors_[executor->type()] = std::move(executor);
}

bool FlowEngine::run(const FlowPlan & plan, FlowContext & ctx, std::string & err) {
    std::set<std::string> done;
    while (done.size() < plan.steps.size()) {
        bool progress = false;
        for (const Step & step : plan.steps) {
            if (done.count(step.id)) {
                continue;
            }
            bool ready = true;
            for (const std::string & need : step.needs) {
                if (!done.count(need)) {
                    ready = false;
                    break;
                }
            }
            if (!ready) {
                continue;
            }
            const auto it = executors_.find(step.type);
            if (it == executors_.end()) {
                err = "no executor registered for step type '" + step.type + "'";
                return false;
            }
            StepResult result;
            std::string step_err;
            if (!it->second->execute(step, ctx, result, step_err)) {
                err = "step '" + step.id + "' failed: " + step_err;
                return false;
            }
            ctx.results[step.id] = std::move(result);
            done.insert(step.id);
            progress = true;
        }
        if (!progress) {
            err = "flow has a dependency cycle or a missing dependency";
            return false;
        }
    }
    return true;
}

} // namespace orchestration

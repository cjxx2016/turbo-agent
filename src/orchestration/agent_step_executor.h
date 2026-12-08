#pragma once

#include "step_executor.h"

namespace orchestration {

// Runs one agent endpoint for a plan step. Prompt placeholders:
// {{input}} -> FlowContext::input; {{steps.ID}} -> prior step text.
class AgentStepExecutor : public StepExecutor {
public:
    std::string type() const override { return "agent"; }
    bool execute(const Step & step, FlowContext & ctx,
                 StepResult & result, std::string & err) override;
};

std::string expand_step_prompt(const std::string & prompt, const FlowContext & ctx);

} // namespace orchestration

#include "agent_step_executor.h"

#include "single_agent_flow.h"

namespace orchestration {

std::string expand_step_prompt(const std::string & prompt, const FlowContext & ctx) {
    std::string out = prompt;
    const std::string input_token = "{{input}}";
    size_t pos = 0;
    while ((pos = out.find(input_token, pos)) != std::string::npos) {
        out.replace(pos, input_token.size(), ctx.input);
        pos += ctx.input.size();
    }
    for (const auto & kv : ctx.results) {
        const std::string token = "{{steps." + kv.first + "}}";
        pos = 0;
        while ((pos = out.find(token, pos)) != std::string::npos) {
            out.replace(pos, token.size(), kv.second.text);
            pos += kv.second.text.size();
        }
    }
    return out;
}

bool AgentStepExecutor::execute(const Step & step, FlowContext & ctx,
                                StepResult & result, std::string & err) {
    if (step.agent_id.empty()) {
        err = "step '" + step.id + "' has no agent_id";
        return false;
    }
    SingleAgentFlow flow(step.agent_id);
    FlowRequest request;
    request.run_id = "step-" + step.id + "-" + std::to_string(core::now_ms());
    request.prompt = expand_step_prompt(step.prompt, ctx);
    if (step.config.contains("workspace") && step.config["workspace"].is_string()) {
        request.workspace = step.config["workspace"].get<std::string>();
    }
    const FlowOutcome outcome = flow.run(request, ctx.endpoints, ctx.events);
    result.result = outcome.result;
    result.ok = outcome.ok;
    result.text = outcome.result.summary;
    if (!outcome.ok) {
        err = outcome.error;
    }
    return outcome.ok;
}

} // namespace orchestration

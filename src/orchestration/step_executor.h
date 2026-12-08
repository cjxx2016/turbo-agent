#pragma once

#include "plan.h"

#include <string>

namespace orchestration {

class StepExecutor {
public:
    virtual ~StepExecutor() = default;
    virtual std::string type() const = 0;
    virtual bool execute(const Step & step, FlowContext & ctx,
                         StepResult & result, std::string & err) = 0;
};

} // namespace orchestration

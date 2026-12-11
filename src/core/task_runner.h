#pragma once

// Execution port implemented by runtime adapters. It lives in core so an
// adapter (runtime) depends inward on the contract, not outward on the
// orchestration layer.

#include "contract.h"

namespace core {

class TaskRunner {
public:
    virtual ~TaskRunner() = default;
    virtual Result run(const Task & task, EventSink sink) = 0;
    virtual void cancel(const TaskId & task_id) = 0;
};

} // namespace core

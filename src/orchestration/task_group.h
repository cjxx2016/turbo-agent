#pragma once

// Generic fan-out/join over independent agent tasks. No round, review or
// convergence semantics live here; a protocol layer builds those on top.

#include "task_runner.h"

#include <vector>

namespace orchestration {

class TaskGroup {
public:
    explicit TaskGroup(TaskRunner & runner) : runner_(runner) {}
    // Runs all tasks concurrently and waits for all of them. A failing task
    // produces a failed Result and does not cancel the other tasks.
    std::vector<core::Result> run(const std::vector<core::Task> & tasks,
                                  core::EventSink sink);

private:
    TaskRunner & runner_;
};

} // namespace orchestration

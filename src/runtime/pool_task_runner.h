#pragma once

// TaskRunner backed by SlotPool. It serializes tasks per logical agent, leases
// one compatible slot per task, and waits for the endpoint's terminal Result.

#include "../core/task_runner.h"
#include "slot_pool.h"

#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>

namespace runtime {

class PoolTaskRunner : public core::TaskRunner {
public:
    explicit PoolTaskRunner(SlotPool & pool) : pool_(pool) {}

    core::Result run(const core::Task & task, core::EventSink sink) override;
    void cancel(const core::TaskId & task_id) override;

private:
    std::shared_ptr<std::mutex> agent_mutex(const std::string & agent_id);

    SlotPool & pool_;
    std::mutex mu_;
    std::map<std::string, std::shared_ptr<std::mutex>> agent_mutexes_;
    std::set<core::TaskId> cancelled_;
};

} // namespace runtime

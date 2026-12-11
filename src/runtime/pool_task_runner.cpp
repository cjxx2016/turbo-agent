#include "pool_task_runner.h"

#include <atomic>
#include <chrono>
#include <exception>
#include <future>
#include <utility>

namespace runtime {

std::shared_ptr<std::mutex> PoolTaskRunner::agent_mutex(const std::string & agent_id) {
    const std::string key = agent_id.empty() ? "__default" : agent_id;
    std::lock_guard<std::mutex> lock(mu_);
    auto & slot = agent_mutexes_[key];
    if (!slot) {
        slot = std::make_shared<std::mutex>();
    }
    return slot;
}

core::Result PoolTaskRunner::run(const core::Task & task, core::EventSink sink) {
    core::Result failed;
    failed.task_id = task.id;
    failed.run_id = task.run_id;
    failed.agent_id = task.agent_id;
    failed.workspace = task.workspace;
    failed.status = "failed";
    failed.ok = false;

    // Serialize the same logical agent before taking a slot. A waiting agent
    // must not occupy execution capacity that another agent could use.
    auto agent_lock_mutex = agent_mutex(task.agent_id);
    std::unique_lock<std::mutex> agent_lock(*agent_lock_mutex);

    {
        std::lock_guard<std::mutex> lock(mu_);
        if (cancelled_.count(task.id)) {
            failed.status = "cancelled";
            failed.summary = "task was cancelled before it started";
            return failed;
        }
    }

    SlotRequest request;
    request.agent_id = task.agent_id;
    request.needs_tools = true;
    request.needs_caller_workspace = !task.workspace.empty();
    request.needs_git = false;
    if (task.input.is_object()) {
        if (task.input.contains("needs_tools") && task.input["needs_tools"].is_boolean()) {
            request.needs_tools = task.input["needs_tools"].get<bool>();
        }
        if (task.input.value("needs_git", false)) request.needs_git = true;
        if (task.input.contains("needs_vision") && task.input["needs_vision"].is_boolean()) {
            request.needs_vision = task.input["needs_vision"].get<bool>();
        }
        if (task.input.contains("preferred_slot") && task.input["preferred_slot"].is_string()) {
            request.preferred_slot = task.input["preferred_slot"].get<std::string>();
        }
        if (task.input.contains("affinity") && task.input["affinity"].is_string()) {
            const std::string a = task.input["affinity"].get<std::string>();
            request.affinity = a == "hard" ? Affinity::Hard
                : (a == "none" ? Affinity::None : Affinity::Soft);
        }
    }
    for (const auto & tag : task.tags) {
        if (tag == "git") request.needs_git = true;
        if (tag == "vision") request.needs_vision = true;
    }
    if (task.limits.is_object() && task.limits.contains("context_limit") &&
        task.limits["context_limit"].is_number()) {
        request.context_limit = (int) task.limits["context_limit"].get<double>();
    }

    SlotLease lease;
    std::string slot_err;
    const auto cancelled = [this, &task]() {
        std::lock_guard<std::mutex> lock(mu_);
        return cancelled_.count(task.id) != 0;
    };
    if (!pool_.acquire(request, cancelled, lease, slot_err)) {
        failed.summary = slot_err;
        failed.diagnostics.push_back({"error", "slot", slot_err, {}});
        return failed;
    }

    core::Task actual = task;
    actual.slot_id = lease.id;
    auto promise = std::make_shared<std::promise<core::Result>>();
    auto future = promise->get_future();
    auto completed = std::make_shared<std::atomic<bool>>(false);

    try {
        lease.endpoint->start(
            actual,
            std::move(sink),
            [promise, completed](const core::Result & result) {
                if (!completed->exchange(true)) {
                    try { promise->set_value(result); } catch (...) {}
                }
            });
    } catch (const std::exception & e) {
        core::Result result = failed;
        result.slot_id = lease.id;
        result.summary = std::string("endpoint start failed: ") + e.what();
        result.diagnostics.push_back({"error", "endpoint", result.summary, {}});
        pool_.release(lease);
        return result;
    } catch (...) {
        core::Result result = failed;
        result.slot_id = lease.id;
        result.summary = "endpoint start failed";
        result.diagnostics.push_back({"error", "endpoint", result.summary, {}});
        pool_.release(lease);
        return result;
    }

    const int timeout_ms = task.timeout_ms > 0 ? task.timeout_ms : 0;
    bool timed_out = false;
    if (timeout_ms > 0) {
        if (future.wait_for(std::chrono::milliseconds(timeout_ms)) !=
            std::future_status::ready) {
            timed_out = true;
            lease.endpoint->cancel(actual.id);
            future.wait_for(std::chrono::seconds(2));
        }
    } else {
        future.wait();
    }

    core::Result result = failed;
    result.slot_id = lease.id;
    if (future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
        result = future.get();
        if (result.slot_id.empty()) result.slot_id = lease.id;
        if (result.workspace.empty()) result.workspace = actual.workspace;
        if (result.agent_id.empty()) result.agent_id = actual.agent_id;
    } else if (timed_out) {
        result.summary = "task timed out after " + std::to_string(timeout_ms) + " ms";
        result.status = "failed";
        result.diagnostics.push_back({"error", "timeout", result.summary, {}});
    } else {
        result.summary = "task produced no terminal result";
        result.diagnostics.push_back({"error", "no_result", result.summary, {}});
    }

    pool_.release(lease);
    {
        std::lock_guard<std::mutex> lock(mu_);
        cancelled_.erase(task.id);
    }
    return result;
}

void PoolTaskRunner::cancel(const core::TaskId & task_id) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        cancelled_.insert(task_id);
    }
    pool_.cancel(task_id);
}

} // namespace runtime

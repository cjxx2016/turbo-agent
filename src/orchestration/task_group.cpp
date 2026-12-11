#include "task_group.h"

#include <exception>
#include <thread>
#include <utility>

namespace orchestration {

std::vector<core::Result> TaskGroup::run(const std::vector<core::Task> & tasks,
                                         core::EventSink sink) {
    std::vector<core::Result> results(tasks.size());
    std::vector<std::thread> threads;
    threads.reserve(tasks.size());
    for (size_t i = 0; i < tasks.size(); ++i) {
        const core::Task task = tasks[i];
        threads.emplace_back([this, task, sink, i, &results]() {
            try {
                results[i] = runner_.run(task, sink);
            } catch (const std::exception & e) {
                results[i].task_id = task.id;
                results[i].run_id = task.run_id;
                results[i].agent_id = task.agent_id;
                results[i].slot_id = task.slot_id;
                results[i].workspace = task.workspace;
                results[i].status = "failed";
                results[i].ok = false;
                results[i].summary = std::string("task runner exception: ") + e.what();
                results[i].diagnostics.push_back(
                    {"error", "task_runner_exception", results[i].summary, {}});
            } catch (...) {
                results[i].task_id = task.id;
                results[i].run_id = task.run_id;
                results[i].agent_id = task.agent_id;
                results[i].slot_id = task.slot_id;
                results[i].workspace = task.workspace;
                results[i].status = "failed";
                results[i].ok = false;
                results[i].summary = "task runner exception";
                results[i].diagnostics.push_back(
                    {"error", "task_runner_exception", results[i].summary, {}});
            }
        });
    }
    for (auto & thread : threads) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    return results;
}

} // namespace orchestration

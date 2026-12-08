#pragma once

// Process endpoint: an independent CLI agent owns its tools/workspace. The
// parent writes one JSON task file, runs the command, and reads one JSON result
// file. Arguments may contain {task_file} and {result_file}; when neither is
// present, both paths are appended in that order.

#include "../core/contract.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace runtime {

struct ProcessEndpointConfig {
    core::AgentId id = "process";
    std::string role = "worker";
    std::string command;
    std::vector<std::string> args;
    std::string working_dir;
    int timeout_sec = 600;
    core::AgentCaps caps;
};

class ProcessAgentEndpoint : public core::AgentEndpoint {
public:
    explicit ProcessAgentEndpoint(ProcessEndpointConfig config);
    ~ProcessAgentEndpoint() override;

    core::AgentInfo info() const override;
    bool healthy(std::string & err) override;
    void start(const core::Task & task, core::EventSink sink,
               core::ResultCallback done) override;
    void cancel(const core::TaskId & task_id) override;

private:
    ProcessEndpointConfig config_;
    core::AgentInfo info_;
    std::mutex mu_;
    std::thread worker_;
    bool busy_ = false;
    core::TaskId current_task_;
    std::atomic<bool> cancelled_{false};
};

} // namespace runtime

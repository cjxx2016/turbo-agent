#pragma once

// Remote HTTP agent endpoint. The remote service owns its tools/workspace and
// accepts one JSON task envelope, returning a JSON result envelope.

#include "../core/contract.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace runtime {

struct HttpEndpointConfig {
    core::AgentId id = "remote";
    std::string role = "worker";
    std::string host = "127.0.0.1";
    int port = 9000;
    std::string path = "/v1/agent/tasks";
    int timeout_sec = 600;
    core::AgentCaps caps;
};

class HttpAgentEndpoint : public core::AgentEndpoint {
public:
    explicit HttpAgentEndpoint(HttpEndpointConfig config);
    ~HttpAgentEndpoint() override;

    core::AgentInfo info() const override;
    bool healthy(std::string & err) override;
    void start(const core::Task & task, core::EventSink sink,
               core::ResultCallback done) override;
    void cancel(const core::TaskId & task_id) override;

private:
    HttpEndpointConfig config_;
    core::AgentInfo info_;
    std::mutex mu_;
    std::thread worker_;
    bool busy_ = false;
    core::TaskId current_task_;
    std::atomic<bool> cancelled_{false};
    std::atomic<void *> active_client_{nullptr};
};

} // namespace runtime

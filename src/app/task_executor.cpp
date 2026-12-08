#include "task_executor.h"

#include <filesystem>
#include <stdexcept>
#include <utility>

namespace app {

std::string AgentTaskExecutor::run(const std::string & prompt) {
    return agent_.run_task(prompt);
}

void AgentTaskExecutor::cancel() {
    agent_.cancel();
}

FlowTaskExecutor::FlowTaskExecutor(
    Agent & agent, std::shared_ptr<AgentObserver> legacy,
    std::function<policy::Decision(const policy::Request &)> approval,
    ViewModelSink view_sink)
    : agent_(agent),
      legacy_(std::move(legacy)),
      endpoint_(std::make_shared<runtime::LocalAgentEndpoint>(
          "local", "developer", agent)),
      flow_("local"),
      projection_(presentation::DisplayPolicy{presentation::Detail::Full}),
      view_sink_(std::move(view_sink)) {
    endpoint_->set_legacy_observer(legacy_);
    if (approval) {
        endpoint_->set_approval_handler(std::move(approval));
    }
    endpoints_.add(endpoint_);
    const std::filesystem::path log_dir =
        std::filesystem::u8path(agent_.workspace_) / ".turbo-agent";
    std::error_code ec;
    std::filesystem::create_directories(log_dir, ec);
    if (!ec) {
        event_log_ = std::make_unique<presentation::EventLog>(
            (log_dir / "events.ndjson").u8string());
    }
    if (view_sink_ || event_log_) {
        projection_sub_ = events_.subscribe([this](const core::Event & event) {
            if (event_log_) {
                std::string err;
                event_log_->append(event, err);
            }
            projection_.on_event(event);
            if (view_sink_) {
                view_sink_(projection_.snapshot());
            }
        });
    }
}

FlowTaskExecutor::~FlowTaskExecutor() {
    if (projection_sub_ != 0) {
        events_.unsubscribe(projection_sub_);
    }
}

std::string FlowTaskExecutor::run(const std::string & prompt) {
    orchestration::FlowRequest request;
    request.run_id = "tui-" + std::to_string(core::now_ms());
    request.prompt = prompt;
    request.workspace = std::filesystem::current_path().u8string();

    const orchestration::FlowOutcome outcome = flow_.run(request, endpoints_, events_);
    if (!outcome.ok) {
        if (outcome.result.status == "cancelled") {
            return {};
        }
        throw std::runtime_error(outcome.error.empty()
            ? "flow task failed" : outcome.error);
    }
    return outcome.result.summary;
}

void FlowTaskExecutor::cancel() {
    if (endpoint_) {
        endpoint_->cancel(std::string());
    }
}

} // namespace app

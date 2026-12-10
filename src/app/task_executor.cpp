#include "task_executor.h"

#include "../agent.h"
#include "../core/endpoint_registry.h"
#include "../core/event_bus.h"
#include "../orchestration/single_agent_flow.h"
#include "../presentation/event_log.h"
#include "../presentation/transcript_projection.h"
#include "../runtime/local_agent_endpoint.h"

#include <filesystem>
#include <stdexcept>
#include <utility>

namespace app {

struct FlowTaskExecutor::Impl {
    Impl(Agent & agent, std::shared_ptr<AgentObserver> legacy,
         core::ApprovalHandler approval, ViewModelSink view_sink, std::string mode)
        : agent_(agent),
          legacy_(std::move(legacy)),
          endpoint_(std::make_shared<runtime::LocalAgentEndpoint>(
              "local", "developer", agent)),
          flow_("local"),
          projection_(presentation::DisplayPolicy{presentation::Detail::Full}),
          view_sink_(std::move(view_sink)),
          mode_(std::move(mode)) {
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

    ~Impl() {
        if (projection_sub_ != 0) {
            events_.unsubscribe(projection_sub_);
        }
    }

    Agent & agent_;
    std::shared_ptr<AgentObserver> legacy_;
    core::EventBus events_;
    core::EndpointRegistry endpoints_;
    std::shared_ptr<runtime::LocalAgentEndpoint> endpoint_;
    orchestration::SingleAgentFlow flow_;
    presentation::TranscriptProjection projection_;
    std::unique_ptr<presentation::EventLog> event_log_;
    ViewModelSink view_sink_;
    core::EventBus::Subscription projection_sub_ = 0;
    std::string mode_;
};

FlowTaskExecutor::FlowTaskExecutor(Agent & agent,
                                   std::shared_ptr<AgentObserver> legacy,
                                   core::ApprovalHandler approval,
                                   ViewModelSink view_sink,
                                   std::string mode)
    : impl_(std::make_unique<Impl>(agent, std::move(legacy), std::move(approval),
                                   std::move(view_sink), std::move(mode))) {}

FlowTaskExecutor::~FlowTaskExecutor() = default;

std::string FlowTaskExecutor::run(const std::string & prompt) {
    orchestration::FlowRequest request;
    request.run_id = "flow-" + std::to_string(core::now_ms());
    request.prompt = prompt;
    request.workspace = std::filesystem::current_path().u8string();
    request.params["mode"] = impl_->mode_;

    const orchestration::FlowOutcome outcome =
        impl_->flow_.run(request, impl_->endpoints_, impl_->events_);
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
    if (impl_->endpoint_) {
        impl_->endpoint_->cancel(std::string());
    }
}

} // namespace app

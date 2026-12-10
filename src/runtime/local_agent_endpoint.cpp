#include "local_agent_endpoint.h"

#include "../policy.h"
#include "legacy_observer_adapter.h"

#include <chrono>
#include <exception>
#include <utility>

namespace runtime {

namespace {

int measured(int value) {
    return value > 0 ? value : 0;
}

core::ApprovalRisk to_core_risk(policy::Risk risk) {
    switch (risk) {
    case policy::Risk::Safe:    return core::ApprovalRisk::Safe;
    case policy::Risk::Confirm: return core::ApprovalRisk::Confirm;
    case policy::Risk::Severe:  return core::ApprovalRisk::Severe;
    }
    return core::ApprovalRisk::Confirm;
}

core::ApprovalRequest to_core_request(const policy::Request & req) {
    core::ApprovalRequest out;
    out.risk = to_core_risk(req.risk);
    out.tool = req.tool;
    out.summary = req.summary;
    out.target = req.target;
    out.reason = req.reason;
    out.key = req.key;
    return out;
}

policy::Decision to_policy_decision(core::ApprovalDecision decision) {
    switch (decision) {
    case core::ApprovalDecision::AllowOnce:  return policy::Decision::AllowOnce;
    case core::ApprovalDecision::Always:     return policy::Decision::Always;
    case core::ApprovalDecision::AllowRound: return policy::Decision::AllowRound;
    case core::ApprovalDecision::Deny:       break;
    }
    return policy::Decision::Deny;
}

} // namespace

LocalAgentEndpoint::LocalAgentEndpoint(core::AgentId id, std::string role, Agent & agent)
    : agent_(&agent) {
    info_.id = std::move(id);
    info_.kind = "local";
    info_.role = std::move(role);
    refresh_info();
}

LocalAgentEndpoint::LocalAgentEndpoint(core::AgentId id, std::string role, AgentConfig cfg)
    : owned_(std::make_unique<Agent>(std::move(cfg))) {
    agent_ = owned_.get();
    info_.id = std::move(id);
    info_.kind = "local";
    info_.role = std::move(role);
    refresh_info();
}

LocalAgentEndpoint::~LocalAgentEndpoint() {
    if (agent_) {
        agent_->cancel();
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void LocalAgentEndpoint::refresh_info() {
    if (!agent_) {
        return;
    }
    const AgentConfig & cfg = agent_->cfg;
    info_.caps.tools = cfg.tools_enabled;
    info_.caps.vision = cfg.caps.vision;
    info_.caps.approvals = cfg.approval_mode != "yolo";
    info_.caps.context_limit = cfg.n_ctx;
    info_.caps.max_output = cfg.max_tokens;
    info_.caps.max_parallel = 1;
    info_.caps.protocol = cfg.protocol;
    info_.caps.model = cfg.model;
}

core::AgentInfo LocalAgentEndpoint::info() const {
    return info_;
}

bool LocalAgentEndpoint::healthy(std::string & err) {
    err.clear();
    if (!agent_) {
        err = "local endpoint has no Agent";
        return false;
    }
    if (!agent_->api().health()) {
        err = "local Agent API is not healthy";
        return false;
    }
    return true;
}

void LocalAgentEndpoint::set_approval_handler(core::ApprovalHandler handler) {
    std::lock_guard<std::mutex> lock(mu_);
    approval_ = std::move(handler);
}

void LocalAgentEndpoint::set_legacy_observer(std::shared_ptr<AgentObserver> observer) {
    std::lock_guard<std::mutex> lock(mu_);
    legacy_ = std::move(observer);
}

void LocalAgentEndpoint::start(const core::Task & task, core::EventSink sink,
                               core::ResultCallback done) {
    core::Task actual = task;
    if (actual.run_id.empty()) {
        actual.run_id = "local-" + std::to_string(core::now_ms());
    }
    if (actual.id.empty()) {
        actual.id = actual.run_id + ":task";
    }
    if (actual.agent_id.empty()) {
        actual.agent_id = info_.id;
    }
    if (actual.role.empty()) {
        actual.role = info_.role;
    }

    std::shared_ptr<AgentObserver> legacy;
    core::ApprovalHandler approval;
    std::thread previous;
    bool reject = false;
    core::Result rejected;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (busy_) {
            rejected.task_id = actual.id;
            rejected.run_id = actual.run_id;
            rejected.agent_id = actual.agent_id;
            rejected.status = "failed";
            rejected.ok = false;
            rejected.summary = "local endpoint is busy";
            rejected.diagnostics.push_back({"error", "busy", rejected.summary, {}});
            reject = true;
        } else {
            // Join the previous worker outside the lock: its done() callback
            // may still be running even though busy_ was already cleared.
            previous = std::move(worker_);
            busy_ = true;
            current_task_ = actual.id;
            cancelled_.store(false);
            legacy = legacy_;
            approval = approval_;
        }
    }
    if (reject) {
        if (done) {
            done(rejected);
        }
        return;
    }
    if (previous.joinable()) {
        previous.join();
    }

    auto adapter = std::make_shared<LegacyObserverAdapter>(
        actual, std::move(sink), legacy.get());
    AgentObserver * previous_observer = agent_->observer;

    agent_->set_observer(adapter.get());
    if (approval) {
        // Keep the policy-facing handler inside the runtime adapter. The
        // shell's handler only ever sees core::ApprovalRequest/Decision.
        agent_->approval_handler = [approval](const policy::Request & req) {
            return to_policy_decision(approval(to_core_request(req)));
        };
    }

    worker_ = std::thread([this, actual, adapter, done, previous_observer]() {
        const auto started = std::chrono::steady_clock::now();
        std::string answer;
        std::string error;
        // The flow carries the requested agent mode in the task input; the
        // runtime adapter selects the concrete loop without the orchestrator
        // knowing what "harness2" means.
        std::string mode = "task";
        const auto mode_it = actual.input.find("mode");
        if (mode_it != actual.input.end() && mode_it->is_string()) {
            mode = mode_it->get<std::string>();
        }
        try {
            answer = mode == "harness2"
                ? agent_->run_harness2_task(actual.prompt)
                : agent_->run_task(actual.prompt);
        } catch (const std::exception & e) {
            error = e.what();
        } catch (...) {
            error = "unknown exception in local agent";
        }

        core::Result result;
        result.task_id = actual.id;
        result.run_id = actual.run_id;
        result.agent_id = actual.agent_id;
        result.status = !error.empty() ? "failed"
            : (cancelled_.load() || agent_->cancelled() ? "cancelled" : "completed");
        result.ok = result.status == "completed";
        result.summary = error.empty() ? answer : error;
        result.output = {{"text", answer}};
        result.metrics.prompt_tokens = measured(agent_->prompt_tokens_measured);
        result.metrics.completion_tokens = measured(agent_->completion_tokens_measured);
        result.metrics.elapsed_ms = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count();
        if (result.metrics.elapsed_ms > 0 && result.metrics.completion_tokens > 0) {
            result.metrics.tokens_per_second =
                result.metrics.completion_tokens * 1000.0 / result.metrics.elapsed_ms;
        }
        if (!error.empty()) {
            result.diagnostics.push_back({"error", "agent_exception", error, {}});
        }

        adapter->emit_task_finished(result);
        // Restore whatever observer the caller had before this task (TUI,
        // plain renderer, or Agent's default) while the adapter is alive.
        agent_->set_observer(previous_observer);

        // Publish completion before invoking the owner callback: the caller
        // may release the endpoint as soon as done() returns. No `this` access
        // is allowed after done().
        {
            std::lock_guard<std::mutex> lock(mu_);
            busy_ = false;
            current_task_.clear();
        }
        if (done) {
            try {
                done(result);
            } catch (...) {
            }
        }
    });
}

void LocalAgentEndpoint::cancel(const core::TaskId & task_id) {
    bool apply = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        apply = task_id.empty() || task_id == current_task_;
    }
    if (apply) {
        cancelled_.store(true);
        if (agent_) {
            agent_->cancel();
        }
    }
}

} // namespace runtime

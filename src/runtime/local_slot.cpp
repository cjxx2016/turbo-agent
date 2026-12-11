#include "local_slot.h"

#include "../core/structured_output.h"
#include "legacy_observer_adapter.h"

#include <chrono>
#include <exception>
#include <utility>

namespace runtime {

LocalSlot::LocalSlot(core::SlotId id, std::string role, AgentConfig base,
                     AgentSessions & sessions)
    : id_(std::move(id)), role_(std::move(role)), base_(std::move(base)),
      sessions_(sessions) {
    refresh_info();
}

LocalSlot::~LocalSlot() {
    cancel(std::string());
    if (worker_.joinable()) {
        worker_.join();
    }
}

void LocalSlot::refresh_info() {
    info_.id = id_;
    info_.kind = "local";
    info_.role = role_;
    info_.caps.tools = base_.tools_enabled;
    info_.caps.vision = base_.caps.vision;
    info_.caps.approvals = base_.approval_mode != "yolo";
    info_.caps.context_limit = base_.n_ctx;
    info_.caps.max_output = base_.max_tokens;
    info_.caps.max_parallel = 1;
    info_.caps.protocol = base_.protocol;
    info_.caps.model = base_.model;
}

core::AgentInfo LocalSlot::info() const {
    return info_;
}

bool LocalSlot::healthy(std::string & err) {
    err.clear();
    if (base_.host.empty() || base_.port <= 0) {
        err = "local slot has no host/port";
        return false;
    }
    ApiClient api(base_.host, base_.port, base_.protocol);
    if (!api.health()) {
        err = "local slot endpoint is not healthy";
        return false;
    }
    return true;
}

void LocalSlot::start(const core::Task & task, core::EventSink sink,
                      core::ResultCallback done) {
    core::Task actual = task;
    if (actual.run_id.empty()) {
        actual.run_id = "local-" + std::to_string(core::now_ms());
    }
    if (actual.id.empty()) {
        actual.id = actual.run_id + ":task";
    }
    if (actual.agent_id.empty()) {
        actual.agent_id = id_;
    }
    if (actual.role.empty()) {
        actual.role = role_;
    }
    actual.slot_id = id_;

    std::string session_err;
    auto session = sessions_.get_or_create(actual.agent_id, actual.context_id, base_,
                                           base_.sessions_dir, session_err);
    if (!session) {
        core::Result rejected;
        rejected.task_id = actual.id;
        rejected.run_id = actual.run_id;
        rejected.agent_id = actual.agent_id;
        rejected.slot_id = id_;
        rejected.workspace = actual.workspace;
        rejected.status = "failed";
        rejected.ok = false;
        rejected.summary = "cannot create agent session: " + session_err;
        rejected.diagnostics.push_back({"error", "session", rejected.summary, {}});
        if (done) done(rejected);
        return;
    }

    std::thread previous;
    bool reject = false;
    core::Result rejected;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (busy_) {
            rejected.task_id = actual.id;
            rejected.run_id = actual.run_id;
            rejected.agent_id = actual.agent_id;
            rejected.slot_id = id_;
            rejected.workspace = actual.workspace;
            rejected.status = "failed";
            rejected.ok = false;
            rejected.summary = "local slot is busy";
            rejected.diagnostics.push_back({"error", "busy", rejected.summary, {}});
            reject = true;
        } else {
            previous = std::move(worker_);
            busy_ = true;
            current_task_ = actual.id;
            cancelled_.store(false);
        }
    }
    if (reject) {
        if (done) done(rejected);
        return;
    }
    if (previous.joinable()) {
        previous.join();
    }

    worker_ = std::thread([this, actual, session, sink, done]() {
        const auto started = std::chrono::steady_clock::now();
        std::string answer;
        std::string error;
        std::string structured_err;
        nlohmann::json structured_output;

        std::unique_lock<std::mutex> session_lock(session->run_mu);
        AgentConfig cfg = session->base;
        // The slot owns the execution endpoint; the session owns identity and
        // context. Endpoint fields from the slot take precedence.
        if (!base_.host.empty()) cfg.host = base_.host;
        if (base_.port > 0) cfg.port = base_.port;
        if (!base_.protocol.empty()) cfg.protocol = base_.protocol;
        if (!base_.model.empty()) cfg.model = base_.model;
        if (cfg.n_ctx == 0 && base_.n_ctx > 0) cfg.n_ctx = base_.n_ctx;
        if (!cfg.caps.vision && base_.caps.vision) cfg.caps.vision = true;
        if (!cfg.caps.tools && base_.caps.tools) cfg.caps.tools = true;
        if (base_.response_format_enabled) cfg.response_format_enabled = true;
        cfg.workspace = actual.workspace.empty() ? cfg.workspace : actual.workspace;
        if (cfg.workspace.empty()) cfg.workspace = base_.workspace;
        cfg.tool_policy = actual.tool_policy;
        cfg.output_schema = actual.output_schema;
        cfg.fast_reply_enabled = false;
        cfg.quiet = false;
        if (actual.budget_tokens > 0) {
            cfg.token_budget = actual.budget_tokens;
        }
        std::string prompt = actual.prompt;
        if (cfg.output_schema.is_object() && !cfg.output_schema.empty()) {
            prompt += "\n\nReturn only a JSON value that matches this JSON schema:\n" +
                      cfg.output_schema.dump();
        }

        auto adapter = std::make_shared<LegacyObserverAdapter>(actual, std::move(sink));
        try {
            Agent agent(cfg, session->context);
            agent.set_observer(adapter.get());
            {
                std::lock_guard<std::mutex> lock(mu_);
                active_agent_ = &agent;
                if (cancelled_.load()) {
                    agent.cancel();
                }
            }
            answer = agent.run_task(prompt);
            if (actual.output_schema.is_object() && !actual.output_schema.empty()) {
                if (!core::parse_structured_output(answer, actual.output_schema,
                                                   structured_output, structured_err)) {
                    error = "invalid structured output: " + structured_err;
                }
            }
            {
                std::lock_guard<std::mutex> lock(mu_);
                active_agent_ = nullptr;
            }

            core::Result result;
            result.task_id = actual.id;
            result.run_id = actual.run_id;
            result.agent_id = actual.agent_id;
            result.slot_id = id_;
            result.workspace = cfg.workspace;
            result.branch = tools::git_branch(cfg.workspace);
            result.head_commit = tools::git_head(cfg.workspace);
            result.status = !error.empty() ? "failed"
                : (cancelled_.load() || agent.cancelled() ? "cancelled" : "completed");
            result.ok = result.status == "completed";
            result.summary = error.empty() ? answer : error;
            result.output = {{"text", answer}};
            result.structured_output = structured_output;
            result.metrics.prompt_tokens = agent.prompt_tokens_measured > 0
                ? agent.prompt_tokens_measured : 0;
            result.metrics.completion_tokens = agent.completion_tokens_measured > 0
                ? agent.completion_tokens_measured : 0;
            result.metrics.elapsed_ms = (int64_t) std::chrono::duration_cast<
                std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
            if (result.metrics.elapsed_ms > 0 && result.metrics.completion_tokens > 0) {
                result.metrics.tokens_per_second =
                    result.metrics.completion_tokens * 1000.0 / result.metrics.elapsed_ms;
            }
            if (!error.empty()) {
                result.diagnostics.push_back({"error", "structured_output", error, {}});
            }
            adapter->emit_task_finished(result);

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
        } catch (const std::exception & e) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                active_agent_ = nullptr;
                busy_ = false;
                current_task_.clear();
            }
            core::Result result;
            result.task_id = actual.id;
            result.run_id = actual.run_id;
            result.agent_id = actual.agent_id;
            result.slot_id = id_;
            result.workspace = cfg.workspace;
            result.status = "failed";
            result.ok = false;
            result.summary = std::string("local slot exception: ") + e.what();
            result.diagnostics.push_back({"error", "slot_exception", result.summary, {}});
            adapter->emit_task_finished(result);
            if (done) {
                try { done(result); } catch (...) {}
            }
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                active_agent_ = nullptr;
                busy_ = false;
                current_task_.clear();
            }
            core::Result result;
            result.task_id = actual.id;
            result.run_id = actual.run_id;
            result.agent_id = actual.agent_id;
            result.slot_id = id_;
            result.workspace = cfg.workspace;
            result.status = "failed";
            result.ok = false;
            result.summary = "local slot exception";
            result.diagnostics.push_back({"error", "slot_exception", result.summary, {}});
            adapter->emit_task_finished(result);
            if (done) {
                try { done(result); } catch (...) {}
            }
        }
    });
}

void LocalSlot::cancel(const core::TaskId & task_id) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!task_id.empty() && task_id != current_task_) {
        return;
    }
    cancelled_.store(true);
    if (active_agent_) {
        active_agent_->cancel();
    }
}

} // namespace runtime

#include "http_agent_endpoint.h"

#include "../httplib.h"
#include "../json.hpp"

#include <chrono>
#include <utility>

namespace runtime {

namespace {

std::string str(const nlohmann::json & j, const char * key,
                const std::string & dflt = {}) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : dflt;
}

core::Artifact artifact(const nlohmann::json & j) {
    core::Artifact a;
    a.id = str(j, "id");
    a.kind = str(j, "kind");
    a.uri = str(j, "uri");
    a.media_type = str(j, "media_type");
    const auto meta = j.find("meta");
    if (meta != j.end() && meta->is_object()) {
        a.meta = *meta;
    }
    return a;
}

void emit(const core::EventSink & sink, const core::Task & task,
          core::EventKind kind, nlohmann::json payload) {
    if (!sink) return;
    core::Event e;
    e.run_id = task.run_id;
    e.task_id = task.id;
    e.agent_id = task.agent_id;
    e.agent_role = task.role;
    e.timestamp_ms = core::now_ms();
    e.event_id = task.id + ":" + std::to_string(e.timestamp_ms);
    e.kind = kind;
    e.payload = std::move(payload);
    sink(e);
}

} // namespace

HttpAgentEndpoint::HttpAgentEndpoint(HttpEndpointConfig config)
    : config_(std::move(config)) {
    info_.id = config_.id;
    info_.kind = "http";
    info_.role = config_.role;
    info_.caps = config_.caps;
    info_.caps.max_parallel = 1;
}

HttpAgentEndpoint::~HttpAgentEndpoint() {
    cancel({});
    if (worker_.joinable()) {
        worker_.join();
    }
}

core::AgentInfo HttpAgentEndpoint::info() const {
    return info_;
}

bool HttpAgentEndpoint::healthy(std::string & err) {
    err.clear();
    if (config_.host.empty() || config_.port <= 0) {
        err = "HTTP endpoint host/port is invalid";
        return false;
    }
    httplib::Client cli(config_.host, config_.port);
    cli.set_connection_timeout(2, 0);
    const auto res = cli.Get("/health");
    if (res && res->status >= 200 && res->status < 300) {
        return true;
    }
    // A remote agent may not expose /health; reachability is enough.
    const auto any = cli.Get(config_.path.c_str());
    if (any) {
        return true;
    }
    err = "HTTP endpoint is unreachable";
    return false;
}

void HttpAgentEndpoint::start(const core::Task & task, core::EventSink sink,
                              core::ResultCallback done) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (busy_) {
            core::Result r;
            r.task_id = task.id;
            r.run_id = task.run_id;
            r.agent_id = config_.id;
            r.status = "failed";
            r.summary = "HTTP endpoint is busy";
            if (done) done(r);
            return;
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        busy_ = true;
        current_task_ = task.id;
        cancelled_.store(false);
    }

    worker_ = std::thread([this, task, sink, done]() {
        const auto started = std::chrono::steady_clock::now();
        core::Result result;
        result.task_id = task.id;
        result.run_id = task.run_id;
        result.agent_id = config_.id;

        emit(sink, task, core::EventKind::TaskAccepted,
             {{"prompt", task.prompt}, {"state", "running"}});

        httplib::Client cli(config_.host, config_.port);
        cli.set_connection_timeout(10, 0);
        cli.set_read_timeout(config_.timeout_sec, 0);
        cli.set_write_timeout(30, 0);
        active_client_.store(&cli);

        const nlohmann::json envelope = {
            {"version", 1},
            {"task_id", task.id},
            {"run_id", task.run_id},
            {"agent_id", config_.id},
            {"role", task.role.empty() ? config_.role : task.role},
            {"prompt", task.prompt},
            {"workspace", task.workspace},
            {"input", task.input},
        };
        nlohmann::json parsed;
        if (!cancelled_.load()) {
            const auto res = cli.Post(config_.path.c_str(), envelope.dump(),
                                      "application/json");
            if (res && res->status >= 200 && res->status < 300) {
                parsed = nlohmann::json::parse(res->body, nullptr, false);
            } else if (res) {
                result.status = "failed";
                result.summary = "HTTP " + std::to_string(res->status) + ": " +
                                 res->body.substr(0, 400);
            } else {
                result.status = "failed";
                result.summary = "HTTP request failed: " +
                                 httplib::to_string(res.error());
            }
        }
        active_client_.store(nullptr);

        if (cancelled_.load()) {
            result.status = "cancelled";
            result.ok = false;
            result.summary = "cancelled by user";
        } else if (parsed.is_object()) {
            result.ok = parsed.value("ok", true);
            result.status = parsed.value("status",
                result.ok ? "completed" : "failed");
            result.summary = parsed.value("text", parsed.value("summary", ""));
            if (parsed.contains("output")) result.output = parsed["output"];
            if (parsed.contains("artifacts") && parsed["artifacts"].is_array()) {
                for (const auto & a : parsed["artifacts"]) {
                    if (a.is_object()) result.artifacts.push_back(artifact(a));
                }
            }
        } else if (result.summary.empty()) {
            result.status = "failed";
            result.summary = "invalid JSON response from remote agent";
        }

        result.metrics.elapsed_ms = (int64_t) std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        if (!result.summary.empty()) {
            emit(sink, task, core::EventKind::MessageDelta,
                 {{"role", "assistant"}, {"channel", "content"}, {"text", result.summary}});
        }
        emit(sink, task, core::EventKind::TaskFinished,
             {{"status", result.status}, {"ok", result.ok}, {"summary", result.summary}});

        {
            std::lock_guard<std::mutex> lock(mu_);
            busy_ = false;
            current_task_.clear();
        }
        if (done) {
            try { done(result); } catch (...) {}
        }
    });
}

void HttpAgentEndpoint::cancel(const core::TaskId & task_id) {
    bool apply = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        apply = task_id.empty() || task_id == current_task_;
    }
    if (!apply) {
        return;
    }
    cancelled_.store(true);
    auto * client = static_cast<httplib::Client *>(active_client_.load());
    if (client) {
        client->stop();
    }
}

} // namespace runtime

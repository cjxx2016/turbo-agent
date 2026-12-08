#include "process_agent_endpoint.h"

#include "../tools.h"
#include "../json.hpp"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

namespace runtime {

namespace {

std::string quote(const std::string & s) {
    return "\"" + s + "\"";
}

std::string read_file_text(const std::filesystem::path & path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

core::Artifact parse_artifact(const nlohmann::json & j) {
    core::Artifact a;
    if (j.contains("id") && j["id"].is_string()) a.id = j["id"].get<std::string>();
    if (j.contains("kind") && j["kind"].is_string()) a.kind = j["kind"].get<std::string>();
    if (j.contains("uri") && j["uri"].is_string()) a.uri = j["uri"].get<std::string>();
    if (j.contains("media_type") && j["media_type"].is_string()) {
        a.media_type = j["media_type"].get<std::string>();
    }
    if (j.contains("meta") && j["meta"].is_object()) a.meta = j["meta"];
    return a;
}

void emit(const core::EventSink & sink, const core::Task & task, core::EventKind kind,
          nlohmann::json payload) {
    if (!sink) {
        return;
    }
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

ProcessAgentEndpoint::ProcessAgentEndpoint(ProcessEndpointConfig config)
    : config_(std::move(config)) {
    info_.id = config_.id;
    info_.kind = "process";
    info_.role = config_.role;
    info_.caps = config_.caps;
    info_.caps.max_parallel = 1;
}

ProcessAgentEndpoint::~ProcessAgentEndpoint() {
    cancelled_.store(true);
    if (worker_.joinable()) {
        worker_.join();
    }
}

core::AgentInfo ProcessAgentEndpoint::info() const {
    return info_;
}

bool ProcessAgentEndpoint::healthy(std::string & err) {
    err.clear();
    if (config_.command.empty()) {
        err = "process endpoint has no command";
        return false;
    }
    return true;
}

void ProcessAgentEndpoint::start(const core::Task & task, core::EventSink sink,
                                 core::ResultCallback done) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (busy_) {
            core::Result r;
            r.task_id = task.id;
            r.run_id = task.run_id;
            r.agent_id = config_.id;
            r.status = "failed";
            r.summary = "process endpoint is busy";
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

        const std::string suffix = std::to_string(GetCurrentProcessId()) + "-" +
                                   std::to_string(GetTickCount64());
        const std::filesystem::path temp =
            std::filesystem::temp_directory_path() / ("ta-process-" + suffix);
        std::error_code ec;
        std::filesystem::create_directories(temp, ec);
        const std::filesystem::path task_file = temp / "task.json";
        const std::filesystem::path result_file = temp / "result.json";

        nlohmann::json envelope = {
            {"version", 1},
            {"task_id", task.id},
            {"run_id", task.run_id},
            {"agent_id", config_.id},
            {"role", task.role.empty() ? config_.role : task.role},
            {"prompt", task.prompt},
            {"workspace", task.workspace.empty() ? config_.working_dir : task.workspace},
            {"input", task.input},
        };
        {
            std::ofstream out(task_file, std::ios::binary);
            out << envelope.dump();
        }

        emit(sink, task, core::EventKind::TaskAccepted,
             {{"prompt", task.prompt}, {"state", "running"}});

        std::vector<std::string> args;
        bool has_task_placeholder = false;
        bool has_result_placeholder = false;
        for (const std::string & arg : config_.args) {
            std::string expanded = arg;
            const std::string tf = "{task_file}";
            const std::string rf = "{result_file}";
            const size_t p1 = expanded.find(tf);
            if (p1 != std::string::npos) {
                expanded.replace(p1, tf.size(), task_file.u8string());
                has_task_placeholder = true;
            }
            const size_t p2 = expanded.find(rf);
            if (p2 != std::string::npos) {
                expanded.replace(p2, rf.size(), result_file.u8string());
                has_result_placeholder = true;
            }
            args.push_back(expanded);
        }
        if (!has_task_placeholder) args.push_back(task_file.u8string());
        if (!has_result_placeholder) args.push_back(result_file.u8string());

        // Use a temporary batch wrapper instead of passing a quoted executable
        // straight to `cmd /c`; cmd's quote stripping is unreliable when both
        // the command and its arguments are quoted.
        const std::filesystem::path wrapper = temp / "run.bat";
        {
            std::ofstream bat(wrapper, std::ios::binary);
            bat << "@echo off\r\n";
            bat << quote(config_.command);
            for (const std::string & arg : args) {
                bat << " " << quote(arg);
            }
            bat << "\r\n";
        }

        tools::Context run_ctx(temp.u8string());
        run_ctx.cancel = &cancelled_;
        const std::string output = tools::run_command_cap(
            run_ctx, wrapper.u8string(), config_.timeout_sec * 1000, 64 * 1024);

        std::string body = read_file_text(result_file);
        nlohmann::json parsed = nlohmann::json::parse(body, nullptr, false);
        if (parsed.is_object()) {
            result.ok = parsed.value("ok", true);
            result.status = parsed.value("status",
                result.ok ? "completed" : "failed");
            result.summary = parsed.value("text", parsed.value("summary", ""));
            if (parsed.contains("output")) result.output = parsed["output"];
            if (parsed.contains("artifacts") && parsed["artifacts"].is_array()) {
                for (const auto & a : parsed["artifacts"]) {
                    if (a.is_object()) result.artifacts.push_back(parse_artifact(a));
                }
            }
        } else if (output.find("[exit code 0]") != std::string::npos) {
            result.ok = true;
            result.status = "completed";
            result.summary = output;
        } else {
            result.ok = false;
            result.status = output.find("[CANCELLED") != std::string::npos
                ? "cancelled" : "failed";
            result.summary = output;
        }
        if (cancelled_.load() && result.status == "completed") {
            result.status = "cancelled";
            result.ok = false;
        }
        result.metrics.elapsed_ms = (int64_t) std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        if (!result.summary.empty()) {
            emit(sink, task, core::EventKind::MessageDelta,
                 {{"role", "assistant"}, {"channel", "content"}, {"text", result.summary}});
        }
        emit(sink, task, core::EventKind::TaskFinished,
             {{"status", result.status}, {"ok", result.ok}, {"summary", result.summary}});

        std::filesystem::remove_all(temp, ec);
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

void ProcessAgentEndpoint::cancel(const core::TaskId & task_id) {
    bool apply = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        apply = task_id.empty() || task_id == current_task_;
    }
    if (apply) {
        cancelled_.store(true);
    }
}

} // namespace runtime

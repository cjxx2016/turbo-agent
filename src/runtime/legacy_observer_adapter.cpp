#include "legacy_observer_adapter.h"

#include <utility>

namespace runtime {

namespace {

const char * notice_name(NoticeLevel level) {
    switch (level) {
    case NoticeLevel::Debug: return "debug";
    case NoticeLevel::Info:  return "info";
    case NoticeLevel::Warn:  return "warn";
    case NoticeLevel::Error: return "error";
    }
    return "info";
}

} // namespace

LegacyObserverAdapter::LegacyObserverAdapter(core::Task task, core::EventSink sink,
                                             AgentObserver * legacy)
    : task_(std::move(task)), sink_(std::move(sink)), legacy_(legacy) {}

void LegacyObserverAdapter::emit(core::EventKind kind, nlohmann::json payload,
                                 std::vector<std::string> tags) {
    if (!sink_) {
        return;
    }
    std::lock_guard<std::mutex> lock(mu_);
    core::Event event;
    event.run_id = task_.run_id;
    event.task_id = task_.id;
    event.agent_id = task_.agent_id;
    event.slot_id = task_.slot_id;
    event.agent_role = task_.role;
    event.seq = ++seq_;
    event.timestamp_ms = core::now_ms();
    event.event_id = task_.id + ":" + std::to_string(event.seq);
    event.kind = kind;
    event.payload = std::move(payload);
    event.tags = std::move(tags);
    // Artifact ids are part of the contract; fill a stable per-task id when
    // the legacy callback did not carry one.
    if (event.kind == core::EventKind::ArtifactCreated) {
        auto id = event.payload.find("artifact_id");
        if (id == event.payload.end() ||
            (id->is_string() && id->get<std::string>().empty())) {
            event.payload["artifact_id"] =
                task_.id + ":artifact:" + std::to_string(event.seq);
        }
    }
    try {
        sink_(event);
    } catch (...) {
        // display/projection failures must not abort the agent loop
    }
}

void LegacyObserverAdapter::forward_legacy(const std::function<void()> & fn) {
    if (!legacy_) {
        return;
    }
    try {
        fn();
    } catch (...) {
    }
}

void LegacyObserverAdapter::emit_task_finished(const core::Result & result) {
    emit(core::EventKind::TaskFinished, {
        {"status", result.status},
        {"ok", result.ok},
        {"summary", result.summary},
        {"output", result.output},
        {"artifacts", (int64_t) result.artifacts.size()},
    });
}

void LegacyObserverAdapter::on_task_start(const std::string & user_text) {
    emit(core::EventKind::TaskAccepted, {
        {"prompt", user_text.empty() ? task_.prompt : user_text},
        {"state", "running"},
    });
    forward_legacy([&] { legacy_->on_task_start(user_text); });
}

void LegacyObserverAdapter::on_task_end() {
    emit(core::EventKind::StateChanged, {{"state", "finishing"}});
    forward_legacy([&] { legacy_->on_task_end(); });
}

void LegacyObserverAdapter::on_fast_reply_delta(const std::string & text) {
    emit(core::EventKind::MessageDelta, {
        {"role", "assistant"},
        {"channel", "preview_delta"},
        {"text", text},
    });
    forward_legacy([&] { legacy_->on_fast_reply_delta(text); });
}

void LegacyObserverAdapter::on_fast_reply(const std::string & text) {
    emit(core::EventKind::MessageDelta, {
        {"role", "assistant"},
        {"channel", "preview"},
        {"final", true},
        {"text", text},
    });
    forward_legacy([&] { legacy_->on_fast_reply(text); });
}

void LegacyObserverAdapter::on_chat_start(int iteration, int prompt_tokens_est) {
    emit(core::EventKind::StateChanged, {
        {"state", "thinking"},
        {"iteration", iteration},
        {"prompt_tokens_est", prompt_tokens_est},
    });
    forward_legacy([&] { legacy_->on_chat_start(iteration, prompt_tokens_est); });
}

void LegacyObserverAdapter::on_first_token() {
    emit(core::EventKind::StateChanged, {{"state", "streaming"}});
    forward_legacy([&] { legacy_->on_first_token(); });
}

void LegacyObserverAdapter::on_reasoning_delta(const std::string & text) {
    emit(core::EventKind::ReasoningDelta, {{"text", text}});
    forward_legacy([&] { legacy_->on_reasoning_delta(text); });
}

void LegacyObserverAdapter::on_content_delta(const std::string & text) {
    emit(core::EventKind::MessageDelta, {
        {"role", "assistant"},
        {"channel", "content"},
        {"text", text},
    });
    forward_legacy([&] { legacy_->on_content_delta(text); });
}

void LegacyObserverAdapter::on_chat_end(const std::string & finish_reason,
                                        int prompt_tokens, int completion_tokens) {
    emit(core::EventKind::Metric, {
        {"name", "chat"},
        {"value", completion_tokens},
        {"unit", "tokens"},
        {"finish_reason", finish_reason},
        {"prompt_tokens", prompt_tokens},
        {"completion_tokens", completion_tokens},
    });
    forward_legacy([&] { legacy_->on_chat_end(finish_reason, prompt_tokens, completion_tokens); });
}

void LegacyObserverAdapter::on_tool_round_start() {
    emit(core::EventKind::StateChanged, {{"state", "tools"}});
    forward_legacy([&] { legacy_->on_tool_round_start(); });
}

void LegacyObserverAdapter::on_tool_call(const std::string & name,
                                         const std::string & args_brief) {
    emit(core::EventKind::ToolCall, {
        {"name", name},
        {"args_brief", args_brief},
    });
    forward_legacy([&] { legacy_->on_tool_call(name, args_brief); });
}

void LegacyObserverAdapter::on_tool_result(const std::string & name, size_t bytes,
                                           int64_t elapsed_ms, bool ok) {
    emit(core::EventKind::ToolResult, {
        {"name", name},
        {"bytes", (int64_t) bytes},
        {"elapsed_ms", elapsed_ms},
        {"ok", ok},
    });
    forward_legacy([&] { legacy_->on_tool_result(name, bytes, elapsed_ms, ok); });
}

void LegacyObserverAdapter::on_file_diff(const diff::FileDiff & d) {
    nlohmann::json lines = nlohmann::json::array();
    for (const auto & line : d.lines) {
        lines.push_back({
            {"kind", (int) line.kind},
            {"old_no", line.old_no},
            {"new_no", line.new_no},
            {"text", line.text},
        });
    }
    emit(core::EventKind::ArtifactCreated, {
        {"artifact_id", ""},
        {"kind", "diff"},
        {"uri", d.path},
        {"media_type", "text/x-diff"},
        {"meta", {
            {"added", d.added},
            {"removed", d.removed},
            {"truncated", d.truncated},
            {"lines", std::move(lines)},
        }},
    });
    forward_legacy([&] { legacy_->on_file_diff(d); });
}

void LegacyObserverAdapter::on_todos(const std::string & rendered) {
    emit(core::EventKind::ArtifactCreated, {
        {"artifact_id", ""},
        {"kind", "todos"},
        {"uri", ""},
        {"media_type", "text/plain"},
        {"meta", {{"rendered", rendered}}},
    });
    forward_legacy([&] { legacy_->on_todos(rendered); });
}

void LegacyObserverAdapter::on_notice(NoticeLevel level, const std::string & text) {
    emit(core::EventKind::Diagnostic, {
        {"level", notice_name(level)},
        {"code", "notice"},
        {"message", text},
    });
    forward_legacy([&] { legacy_->on_notice(level, text); });
}

} // namespace runtime

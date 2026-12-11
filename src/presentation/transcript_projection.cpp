#include "transcript_projection.h"

#include <algorithm>
#include <cstddef>

namespace presentation {

namespace {

std::string str_value(const nlohmann::json & j, const char * key,
                      const std::string & dflt = {}) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : dflt;
}

int64_t num_value(const nlohmann::json & j, const char * key, int64_t dflt = 0) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? (int64_t) it->get<double>() : dflt;
}

bool bool_value(const nlohmann::json & j, const char * key, bool dflt = false) {
    const auto it = j.find(key);
    return it != j.end() && it->is_boolean() ? it->get<bool>() : dflt;
}

std::string truncate(std::string s, size_t max) {
    if (s.size() <= max) {
        return s;
    }
    s.resize(max);
    s += "...";
    return s;
}

std::string detail_text(const std::string & text, Detail detail) {
    if (detail == Detail::Hidden) {
        return {};
    }
    if (detail == Detail::Summary) {
        return truncate(text, 400);
    }
    return text;
}

} // namespace

Detail DisplayPolicy::message_detail(const std::string & role) const {
    const auto it = role_message.find(role);
    return it == role_message.end() ? message : it->second;
}

TranscriptProjection::TranscriptProjection(DisplayPolicy policy)
    : policy_(std::move(policy)) {}

AgentLane & TranscriptProjection::lane_for(const core::Event & event) {
    const std::string id = event.agent_id.empty() ? "unknown" : event.agent_id;
    for (auto & lane : model_.lanes) {
        if (lane.agent_id == id) {
            if (lane.role.empty() && !event.agent_role.empty()) {
                lane.role = event.agent_role;
            }
            if (!event.slot_id.empty()) {
                lane.slot_id = event.slot_id;
            }
            return lane;
        }
    }
    AgentLane lane;
    lane.agent_id = id;
    lane.slot_id = event.slot_id;
    lane.role = event.agent_role.empty() ? "agent" : event.agent_role;
    model_.lanes.push_back(std::move(lane));
    return model_.lanes.back();
}

void TranscriptProjection::on_event(const core::Event & event) {
    std::lock_guard<std::mutex> lock(mu_);
    if (model_.run_id.empty()) {
        model_.run_id = event.run_id;
    }
    AgentLane & lane = lane_for(event);
    const nlohmann::json & p = event.payload;

    switch (event.kind) {
    case core::EventKind::TaskAccepted: {
        lane.state = "running";
        lane.task_start_index = lane.messages.size();
        const std::string prompt = str_value(p, "prompt");
        if (!prompt.empty() && policy_.message_detail(lane.role) != Detail::Hidden) {
            lane.messages.push_back({"user", "task",
                detail_text(prompt, policy_.message_detail(lane.role)), event.seq});
        }
        break;
    }
    case core::EventKind::StateChanged:
        lane.state = str_value(p, "state", lane.state);
        break;
    case core::EventKind::MessageDelta:
    case core::EventKind::ReasoningDelta: {
        const std::string channel = event.kind == core::EventKind::ReasoningDelta
            ? "reasoning" : str_value(p, "channel", "content");
        if (event.kind == core::EventKind::MessageDelta && channel == "preview_delta") {
            model_.live_preview += str_value(p, "text");
            break;
        }
        if (event.kind == core::EventKind::MessageDelta && channel == "preview" &&
            bool_value(p, "final", false)) {
            model_.live_preview.clear();
            if (policy_.message_detail(lane.role) != Detail::Hidden) {
                lane.messages.push_back({"assistant", "preview",
                    detail_text(str_value(p, "text"), policy_.message_detail(lane.role)),
                    event.seq});
            }
            break;
        }
        const Detail detail = channel == "reasoning"
            ? policy_.reasoning : policy_.message_detail(lane.role);
        if (detail == Detail::Hidden) {
            break;
        }
        const std::string text = detail_text(str_value(p, "text"), detail);
        if (text.empty()) {
            break;
        }
        const std::string role = str_value(p, "role", "assistant");
        const std::string kind = channel == "reasoning" ? "reasoning"
            : (channel == "preview" ? "preview" : "content");
        if (!lane.messages.empty() && lane.messages.back().role == role &&
            lane.messages.back().kind == kind) {
            lane.messages.back().text += text;
            lane.messages.back().seq = event.seq;
        } else {
            lane.messages.push_back({role, kind, text, event.seq});
        }
        break;
    }
    case core::EventKind::ToolCall: {
        const std::string name = str_value(p, "name", "tool");
        std::string args = str_value(p, "args_brief");
        if (policy_.tool_args == Detail::Hidden) {
            args.clear();
        } else if (policy_.tool_args == Detail::Summary) {
            args = truncate(args, 160);
        }
        ToolView tv;
        tv.call_id = str_value(p, "call_id", "tool-" + std::to_string(event.seq));
        tv.name = name;
        tv.args_brief = args;
        lane.tools.push_back(std::move(tv));
        break;
    }
    case core::EventKind::ToolResult: {
        if (policy_.tool_results == Detail::Hidden) {
            break;
        }
        const std::string call_id = str_value(p, "call_id");
        const std::string name = str_value(p, "name");
        ToolView * target = nullptr;
        if (!call_id.empty()) {
            for (auto & tool : lane.tools) {
                if (tool.call_id == call_id) {
                    target = &tool;
                    break;
                }
            }
        }
        if (!target) {
            for (auto it = lane.tools.rbegin(); it != lane.tools.rend(); ++it) {
                if (!it->done && (name.empty() || it->name == name)) {
                    target = &*it;
                    break;
                }
            }
        }
        if (!target) {
            lane.tools.push_back({call_id.empty() ? "tool-" + std::to_string(event.seq) : call_id,
                                  name.empty() ? "tool" : name, {}, false, false, 0, 0});
            target = &lane.tools.back();
        }
        target->done = true;
        target->ok = bool_value(p, "ok", false);
        target->bytes = (size_t) std::max<int64_t>(0, num_value(p, "bytes"));
        target->elapsed_ms = num_value(p, "elapsed_ms");
        break;
    }
    case core::EventKind::ArtifactCreated:
        if (policy_.show_artifacts) {
            ArtifactView av;
            av.id = str_value(p, "artifact_id", "artifact-" + std::to_string(event.seq));
            av.kind = str_value(p, "kind");
            av.uri = str_value(p, "uri");
            av.media_type = str_value(p, "media_type");
            const auto meta = p.find("meta");
            if (meta != p.end() && meta->is_object()) {
                av.meta = *meta;
            }
            lane.artifacts.push_back(std::move(av));
        }
        break;
    case core::EventKind::ApprovalRequested: {
        ApprovalView av;
        av.approval_id = str_value(p, "approval_id", "approval-" + std::to_string(event.seq));
        av.agent_id = lane.agent_id;
        av.action = str_value(p, "action");
        av.summary = str_value(p, "summary");
        av.risk = (int) num_value(p, "risk");
        const auto options = p.find("options");
        if (options != p.end() && options->is_array()) {
            for (const auto & option : *options) {
                if (option.is_string()) {
                    av.options.push_back(option.get<std::string>());
                }
            }
        }
        lane.approvals.push_back(std::move(av));
        break;
    }
    case core::EventKind::ApprovalResolved: {
        const std::string id = str_value(p, "approval_id");
        const std::string decision = str_value(p, "decision");
        for (auto & approval : lane.approvals) {
            if (approval.approval_id == id) {
                approval.resolved = true;
                approval.decision = decision;
                break;
            }
        }
        break;
    }
    case core::EventKind::Metric: {
        const std::string name = str_value(p, "name");
        if (!name.empty()) {
            const auto value = p.find("value");
            if (value != p.end()) {
                lane.metrics[name] = *value;
            }
        }
        break;
    }
    case core::EventKind::Diagnostic: {
        const std::string level = str_value(p, "level", "info");
        const std::string message = str_value(p, "message");
        if (level == "error" || level == "warn") {
            lane.last_error = message;
        }
        if (!message.empty() && policy_.message_detail(lane.role) != Detail::Hidden) {
            lane.messages.push_back({"system", "diagnostic",
                detail_text("[" + level + "] " + message, policy_.message_detail(lane.role)),
                event.seq});
        }
        break;
    }
    case core::EventKind::TaskFinished: {
        model_.live_preview.clear();
        lane.state = str_value(p, "status", "finished");
        // Non-streaming endpoints may only provide the final output. Add it
        // when no content delta was projected, so every endpoint produces a
        // usable transcript.
        const auto output = p.find("output");
        if (output != p.end() && output->is_object()) {
            const std::string text = str_value(*output, "text");
            if (!text.empty()) {
                const Detail detail = policy_.message_detail(lane.role);
                const std::string display = detail_text(text, detail);
                bool has_content = false;
                bool has_same_preview = false;
                const size_t begin = std::min(lane.task_start_index, lane.messages.size());
                for (size_t i = begin; i < lane.messages.size(); ++i) {
                    const auto & message = lane.messages[i];
                    if (message.kind == "content" && !message.text.empty()) {
                        has_content = true;
                    }
                    if (message.kind == "preview" &&
                        (message.text == text || message.text == display)) {
                        has_same_preview = true;
                    }
                }
                // A final fast preview is already the answer; only add output
                // for endpoints that produced no content and no matching preview.
                if (!has_content && !has_same_preview && detail != Detail::Hidden) {
                    lane.messages.push_back({"assistant", "content", display, event.seq});
                }
            }
        }
        break;
    }
    }
}

ViewModel TranscriptProjection::snapshot() const {
    std::lock_guard<std::mutex> lock(mu_);
    return model_;
}

} // namespace presentation

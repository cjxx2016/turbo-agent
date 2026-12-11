#include "event_json.h"

namespace presentation {

namespace {

const char * tag_name(core::EventKind kind) {
    return core::event_kind_name(kind);
}

} // namespace

nlohmann::json event_to_json(const core::Event & event) {
    return {
        {"event_id", event.event_id},
        {"run_id", event.run_id},
        {"task_id", event.task_id},
        {"agent_id", event.agent_id},
        {"slot_id", event.slot_id},
        {"agent_role", event.agent_role},
        {"seq", event.seq},
        {"timestamp_ms", event.timestamp_ms},
        {"kind", tag_name(event.kind)},
        {"payload", event.payload},
        {"tags", event.tags},
    };
}

core::EventKind event_kind_from_name(const std::string & name) {
    for (core::EventKind kind : {
             core::EventKind::TaskAccepted,
             core::EventKind::StateChanged,
             core::EventKind::MessageDelta,
             core::EventKind::ReasoningDelta,
             core::EventKind::ToolCall,
             core::EventKind::ToolResult,
             core::EventKind::ArtifactCreated,
             core::EventKind::ApprovalRequested,
             core::EventKind::ApprovalResolved,
             core::EventKind::Metric,
             core::EventKind::Diagnostic,
             core::EventKind::TaskFinished,
         }) {
        if (name == core::event_kind_name(kind)) {
            return kind;
        }
    }
    return core::EventKind::Diagnostic;
}

core::Event event_from_json(const nlohmann::json & j) {
    core::Event e;
    if (!j.is_object()) {
        return e;
    }
    e.event_id = j.value("event_id", "");
    e.run_id = j.value("run_id", "");
    e.task_id = j.value("task_id", "");
    e.agent_id = j.value("agent_id", "");
    e.slot_id = j.value("slot_id", "");
    e.agent_role = j.value("agent_role", "");
    e.seq = j.value("seq", (int64_t) 0);
    e.timestamp_ms = j.value("timestamp_ms", (int64_t) 0);
    e.kind = event_kind_from_name(j.value("kind", "diagnostic"));
    if (j.contains("payload")) e.payload = j["payload"];
    if (j.contains("tags") && j["tags"].is_array()) {
        for (const auto & tag : j["tags"]) {
            if (tag.is_string()) e.tags.push_back(tag.get<std::string>());
        }
    }
    return e;
}

} // namespace presentation

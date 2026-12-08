#pragma once

// Core contracts shared by agent endpoints, orchestrators and projections.
//
// This layer is deliberately dependency-free: no UI, no Win32, no HTTP, no
// policy implementation. Payloads are semantic data; formatting and display
// policy belong to the presentation layer.

#include "../json.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace core {

using TaskId = std::string;
using RunId = std::string;
using AgentId = std::string;

struct AgentCaps {
    bool streaming = true;
    bool tools = false;
    bool vision = false;
    bool approvals = false;
    int context_limit = 0;
    int max_output = 0;
    int max_parallel = 1;
    std::string protocol;
    std::string model;
    nlohmann::json extra = nlohmann::json::object();
};

struct AgentInfo {
    AgentId id;
    std::string kind = "local";  // local | process | http
    std::string role = "developer";
    AgentCaps caps;
};

struct Artifact {
    std::string id;
    std::string kind;        // diff | file | report | patch | json | todos
    std::string uri;
    std::string media_type;
    nlohmann::json meta = nlohmann::json::object();
};

struct Task {
    TaskId id;
    RunId run_id;
    AgentId agent_id;
    std::string role;
    std::string prompt;
    std::string workspace;
    std::string context_id;
    nlohmann::json input = nlohmann::json::object();
    nlohmann::json limits = nlohmann::json::object();
    std::vector<Artifact> inputs;
};

enum class EventKind {
    TaskAccepted,
    StateChanged,
    MessageDelta,
    ReasoningDelta,
    ToolCall,
    ToolResult,
    ArtifactCreated,
    ApprovalRequested,
    ApprovalResolved,
    Metric,
    Diagnostic,
    TaskFinished,
};

inline const char * event_kind_name(EventKind kind) {
    switch (kind) {
    case EventKind::TaskAccepted:       return "task_accepted";
    case EventKind::StateChanged:       return "state_changed";
    case EventKind::MessageDelta:       return "message_delta";
    case EventKind::ReasoningDelta:     return "reasoning_delta";
    case EventKind::ToolCall:           return "tool_call";
    case EventKind::ToolResult:         return "tool_result";
    case EventKind::ArtifactCreated:    return "artifact_created";
    case EventKind::ApprovalRequested:  return "approval_requested";
    case EventKind::ApprovalResolved:   return "approval_resolved";
    case EventKind::Metric:             return "metric";
    case EventKind::Diagnostic:         return "diagnostic";
    case EventKind::TaskFinished:       return "task_finished";
    }
    return "unknown";
}

struct Event {
    std::string event_id;
    RunId run_id;
    TaskId task_id;
    AgentId agent_id;
    std::string agent_role;
    int64_t seq = 0;
    int64_t timestamp_ms = 0;
    EventKind kind = EventKind::StateChanged;
    nlohmann::json payload = nlohmann::json::object();
    std::vector<std::string> tags;
};

struct Diagnostic {
    std::string level = "info"; // debug | info | warn | error
    std::string code;
    std::string message;
    nlohmann::json detail = nlohmann::json::object();
};

struct Metrics {
    int prompt_tokens = 0;
    int completion_tokens = 0;
    int64_t elapsed_ms = 0;
    double tokens_per_second = 0.0;
    nlohmann::json extra = nlohmann::json::object();
};

struct Result {
    TaskId task_id;
    RunId run_id;
    AgentId agent_id;
    std::string status = "failed"; // completed | failed | cancelled | blocked
    bool ok = false;
    std::string summary;
    nlohmann::json output = nlohmann::json::object();
    std::vector<Artifact> artifacts;
    std::vector<Diagnostic> diagnostics;
    Metrics metrics;
};

using EventSink = std::function<void(const Event &)>;
using ResultCallback = std::function<void(const Result &)>;

inline int64_t now_ms() {
    using namespace std::chrono;
    return (int64_t) duration_cast<milliseconds>(
        system_clock::now().time_since_epoch()).count();
}

// An endpoint is a task executor. start() must be non-blocking; it may invoke
// the sink and done callback from any thread. Exactly one terminal Result is
// delivered per accepted task.
class AgentEndpoint {
public:
    virtual ~AgentEndpoint() = default;
    virtual AgentInfo info() const = 0;
    virtual bool healthy(std::string & err) = 0;
    virtual void start(const Task & task, EventSink sink, ResultCallback done) = 0;
    virtual void cancel(const TaskId & task_id) = 0;
};

} // namespace core

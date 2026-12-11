#pragma once

// Read model consumed by a shell. It contains no rendering instructions: a
// view chooses layout, colour, ordering and visibility from these structures.

#include "../core/contract.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace presentation {

struct MessageView {
    std::string role;   // user | assistant | system
    std::string kind;   // task | content | reasoning | preview | diagnostic
    std::string text;
    int64_t seq = 0;
};

struct ToolView {
    std::string call_id;
    std::string name;
    std::string args_brief;
    bool ok = false;
    bool done = false;
    size_t bytes = 0;
    int64_t elapsed_ms = 0;
};

struct ArtifactView {
    std::string id;
    std::string kind;
    std::string uri;
    std::string media_type;
    nlohmann::json meta = nlohmann::json::object();
};

struct ApprovalView {
    std::string approval_id;
    std::string agent_id;
    std::string action;
    std::string summary;
    int risk = 0;
    std::vector<std::string> options;
    bool resolved = false;
    std::string decision;
};

struct AgentLane {
    std::string agent_id;
    std::string slot_id; // execution slot that produced the latest event
    std::string role;
    std::string state = "idle";
    size_t task_start_index = 0; // first message of the current task
    std::vector<MessageView> messages;
    std::vector<ToolView> tools;
    std::vector<ArtifactView> artifacts;
    std::vector<ApprovalView> approvals;
    nlohmann::json metrics = nlohmann::json::object();
    std::string last_error;
};

struct ViewModel {
    std::string run_id;
    std::string live_preview; // streaming fast reply, not yet committed
    std::vector<AgentLane> lanes;
    nlohmann::json status = nlohmann::json::object();
};

} // namespace presentation

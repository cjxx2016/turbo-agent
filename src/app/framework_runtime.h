#pragma once

// Composition root for multi-agent execution. It wires logical AgentSessions,
// execution slots and the task runner. Protocol code (duel/review) is not
// implemented here; it receives the runner and registries from this object.

#include "../orchestration/task_group.h"
#include "../runtime/agent_session.h"
#include "../runtime/pool_task_runner.h"
#include "../runtime/slot_pool.h"

#include <memory>
#include <string>
#include <vector>

namespace app {

struct RuntimeAgentDef {
    std::string id;
    std::string context_id;
    AgentConfig config;
};

struct RuntimeSlotDef {
    std::string id;
    std::string kind = "local";
    std::string role = "worker";
    AgentConfig local;
    core::SlotInfo info;
    // Process/HTTP adapters are configured by the caller when used; the
    // framework only requires their SlotInfo and endpoint object.
    std::shared_ptr<core::AgentEndpoint> endpoint;
};

struct RuntimeConfig {
    std::vector<RuntimeAgentDef> agents;
    std::vector<RuntimeSlotDef> slots;

    // Load agents/slots from a JSON file. Local slots are built from the
    // `local` object; process/http entries must provide an endpoint object
    // (the built-in adapters can be constructed by the caller).
    static bool load_file(const std::string & path, RuntimeConfig & out,
                          std::string & err);
};

class FrameworkRuntime {
public:
    bool build(const RuntimeConfig & config, std::string & err);

    runtime::AgentSessions & sessions() { return sessions_; }
    runtime::SlotPool & slots() { return slots_; }
    runtime::PoolTaskRunner & runner() { return runner_; }
    orchestration::TaskGroup & group() { return group_; }

private:
    runtime::AgentSessions sessions_;
    runtime::SlotPool slots_;
    runtime::PoolTaskRunner runner_{slots_};
    orchestration::TaskGroup group_{runner_};
};

} // namespace app

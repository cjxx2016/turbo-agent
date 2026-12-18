#pragma once

// Composition root for the scripted duel: Say runtime + three local Agent
// slots + git project + assistant/developer scripts + periodic tick.

#include "duel_project.h"
#include "local_agent_slot.h"
#include "say_duel_service.h"
#include "../say/say_runtime.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace app {

struct DuelRuntimeConfig {
    std::string repo;
    std::string base_ref = "HEAD";
    std::string mainline_ref = "refs/heads/ta/main";
    std::string worktree_root;
    std::string run_dir;
    std::string script_dir = "scripts/duel";
    std::vector<std::string> gate_commands;
    int tick_ms = 5000;
    int idle_limit = 0; // 0 = run until cancelled
    int slot_count = 3; // remote/llama-server slots; all share slot_base
    int developer_count = 0; // 0 = existing/default blueprint; >0 = N developer blueprint
    int max_rounds = 0; // 0 = infinite; test/ops cap
    int target_promotions = 0; // 0 = infinite; stop after N mainline updates
    AgentConfig slot_base;
};

class SayDuelRuntime {
public:
    SayDuelRuntime();
    ~SayDuelRuntime();

    bool start(const DuelRuntimeConfig & config, std::string & err);
    bool submit(const std::string & input, std::string & out, std::string & err);
    std::string status(std::string & err);
    void set_event_sink(std::function<void(const nlohmann::json &)> sink);
    void cancel();
    void stop();

    // Localhost blueprint console. The server starts with the runtime so it
    // captures the whole run; this opens/returns its URL.
    bool open_web_console(std::string & url, std::string & err);
    void stop_web_console();
    nlohmann::json blueprint_state();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

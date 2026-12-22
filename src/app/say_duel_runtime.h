#pragma once

// Composition root for the scripted duel: Say runtime + three local Agent
// slots + git project + assistant/developer scripts + periodic tick.

#include "duel_project.h"
#include "local_agent_slot.h"
#include "say_duel_service.h"
#include "../runtime/slot_manager.h"
#include "../say/say_runtime.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace app {

class BlueprintStore;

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
    // Cap for the local endpoint's slots; 0 = use the endpoint config's slot
    // count (or 3 when no endpoint config exists).
    int slot_count = 0;
    int developer_count = 0; // 0 = existing/default blueprint; >0 = N developer blueprint
    int max_rounds = 0; // 0 = infinite; test/ops cap
    int target_promotions = 0; // 0 = infinite; stop after N mainline updates
    AgentConfig slot_base;
    // Endpoint registry preloaded at client startup. When null the runtime
    // seeds a single local endpoint from slot_base / endpoints_config_path.
    std::shared_ptr<runtime::SlotManager> slot_manager;
    std::string endpoints_config_path;
    // Optional persistently owned blueprint store (used by the interactive
    // ConsoleWeb so the webpage and duel share one live configuration).
    BlueprintStore * shared_blueprint = nullptr;
    // Interactive console sessions host the web page in ConsoleWeb instead.
    bool enable_web_console = true;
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
    std::shared_ptr<runtime::SlotManager> slot_manager() const;
    std::string web_url() const;
    int slot_count() const;
    // Hot-sync Say slots after endpoint edits (returns warnings).
    nlohmann::json sync_endpoint_slots();
    // Drain and remove a deleted blueprint node's agent, if materialized.
    void remove_agent(const std::string & id);
    // Queue an operator adjustment message for a node's next iteration.
    bool push_node_message(const std::string & id, const std::string & text);
    // Relay a message consumed from the console assistant inbox (optional).
    void on_console_input_applied(const std::string & text);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

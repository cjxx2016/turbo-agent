#pragma once

// Always-available blueprint console for the interactive shells.
//
// Unlike SayDuelRuntime's own web console (which only exists while a duel is
// active), ConsoleWeb can be started at any time via Ctrl+G / /web. It owns a
// persistent BlueprintStore (also shared with SayDuelRuntime while a duel is
// running) and serves the same blueprint page plus a composite state that
// includes the live console snapshot (status, transcript, server log) so the
// page is a superset of what the console displays.

#include "blueprint.h"
#include "../runtime/slot_manager.h"

#include <functional>
#include <memory>
#include <string>

namespace app {

struct ConsoleWebDeps {
    std::shared_ptr<runtime::SlotManager> slot_manager;
    std::string endpoints_config_path;
    std::string repo_dir;          // working directory / duel target
    std::string script_dir = "scripts/duel";
    // Current console snapshot: {status_text, transcript, server_log, meta...}.
    std::function<nlohmann::json()> console_state;
    // Active duel state (SayDuelRuntime::blueprint_state) or an empty object.
    std::function<nlohmann::json()> duel_state;
    // Real execution entry points: submit text into the console loop and send
    // an adjustment message to a specific node (assistant = main chat).
    std::function<bool(const std::string & text, std::string & err)> console_input;
    std::function<bool(const std::string & node_id, const std::string & text,
                       std::string & err)>
        node_input;
    // Optional hooks when endpoints or blueprint nodes change in a live duel.
    std::function<void()> sync_endpoint_slots;
    std::function<void(const std::string &)> on_node_removed;
};

class ConsoleWeb {
public:
    explicit ConsoleWeb(ConsoleWebDeps deps);
    ~ConsoleWeb();
    ConsoleWeb(const ConsoleWeb &) = delete;
    ConsoleWeb & operator=(const ConsoleWeb &) = delete;

    // Start the loopback server on first use and return its URL.
    bool ensure_started(std::string & url, std::string & err);
    bool running() const;
    std::string url() const;
    void stop();
    void on_event(const nlohmann::json & event);
    void reset_live();
    BlueprintStore * store();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

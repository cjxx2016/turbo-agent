#pragma once

// Slash-command registry shared by the plain REPL and the TUI.
// Commands only manipulate the agent/session; they never depend on a
// particular renderer. Each command returns text for the caller to display.

#include <functional>
#include <string>
#include <vector>

struct Agent;

struct ReplCommandInfo {
    std::string name;  // "/help"
    std::string args;  // "[path]"
    std::string desc;
};

struct ReplServices {
    // return the tail of the llama-server log; arg is the optional argument
    // after "/serverlog" (for example "200")
    std::function<std::string(const std::string & arg)> server_log;
    // multi-line text for "/status"
    std::function<std::string()> status;
    // toggle reasoning expansion; returns a short confirmation message
    std::function<std::string()> toggle_thinking;
    // restart the packaged server in a mode; vision_override -1 keeps mode default
    std::function<std::string(const std::string & mode, int vision_override)> restart_server;
    std::function<bool()> duel_active;
    // copy the TUI transcript to the clipboard (empty when unavailable)
    std::function<std::string()> copy_transcript;
    // clear the TUI transcript when switching conversations
    std::function<void()> clear_transcript;
    // open (and return a message containing) the blueprint web console URL
    std::function<std::string()> open_web_console;
    // stop the local llama-server and return a display message
    std::function<std::string()> shutdown_server;
    // spawn the updater; true means the client must exit so files can be replaced
    std::function<bool()> update_self;
};

struct ReplResult {
    bool handled = false; // true when the line was a slash command
    bool exit = false;    // the caller should leave the REPL
    std::string output;   // text to print (may contain newlines)
};

// Slash-command table used by help and the TUI completion menu.
const std::vector<ReplCommandInfo> & repl_commands();

// Execute one slash command; handled=false means it is a normal task.
ReplResult repl_execute(Agent & agent, const std::string & line, const ReplServices & services);

// help text for the REPL, shared by --help and /help
std::string repl_help_text();

#include "repl.h"

#include "agent.h"
#include "server_control.h"

#include <cctype>
#include <sstream>

namespace {

std::string lower_copy(std::string s) {
    for (char & c : s) {
        c = (char) std::tolower((unsigned char) c);
    }
    return s;
}

bool is_effort_level(const std::string & v) {
    return v == "off" || v == "low" || v == "high" || v == "xhigh";
}

std::string trim(const std::string & s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) {
        --e;
    }
    return s.substr(b, e - b);
}

std::string history_text(const Agent & a) {
    std::ostringstream out;
    int i = 0;
    for (const auto & m : a.history) {
        std::string role = m.contains("role") && m["role"].is_string()
            ? m["role"].get<std::string>() : "";
        std::string c = m.contains("content") && m["content"].is_string()
            ? m["content"].get<std::string>() : "";
        std::string line;
        for (char ch : c) {
            line += (ch == '\n') ? ' ' : ch;
            if (line.size() > 100) {
                line += "...";
                break;
            }
        }
        out << (i < 10 ? " " : "") << i++ << " [" << role << "] " << line;
        const std::string calls = tool_call_summary(m);
        if (!calls.empty()) {
            out << "  calls: " << calls;
        }
        out << "\n";
    }
    return out.str();
}

} // namespace

const std::vector<ReplCommandInfo> & repl_commands() {
    static const std::vector<ReplCommandInfo> cmds = {
        {"/help",      "",         "show this help"},
        {"/new",       "[title]",  "start a new conversation (saves the current one)"},
        {"/resume",    "[n|id]",   "list saved conversations or resume one"},
        {"/compact",   "",         "compress the conversation history now"},
        {"/tokens",    "",         "show raw and active context usage"},
        {"/compressions", "",      "list derived context compressions"},
        {"/history",   "",         "list the conversation messages"},
        {"/save",      "[path]",   "save the session to JSON"},
        {"/load",      "[path]",   "load a session from JSON"},
        {"/model",     "[name]",   "show or switch the model alias"},
        {"/sys",       "[text]",   "show or replace the system prompt"},
        {"/effort",    "[level]",  "set thinking effort: off|low|high|xhigh"},
        {"/approval",  "[mode]",   "show/set safety mode: auto|ask|yolo"},
        {"/image",     "[path]",   "attach image to next task (vision model)"},
        {"/power",     "[mode|N]", "switch: fast|daily|redblue|duel or integer N (N-developer iteration blueprint)"},
        {"/web",       "",         "open the blueprint web console (same as Ctrl+G)"},
        {"/vision",    "[on|off]", "restart server with vision on/off"},
        {"/undo",      "",         "restore files changed by the last task"},
        {"/copy",      "",         "copy the console transcript to clipboard"},
        {"/status",    "",         "show server, model and session status"},
        {"/serverlog", "[lines]",  "show the tail of the llama-server log"},
        {"/thinking",  "",         "expand/collapse the last reasoning block"},
        {"/shutdown",  "",         "stop the local server and exit the client"},
        {"/update",    "",         "download the latest release and exit"},
        {"/exit",      "",         "quit the REPL (alias /quit)"},
    };
    return cmds;
}

std::string repl_help_text() {
    std::ostringstream out;
    out << "turbo-agent REPL\n\n";
    out << "  <text>                  run a task\n";
    out << "  /command                see commands below\n\n";
    for (const auto & c : repl_commands()) {
        std::string left = c.name;
        if (!c.args.empty()) {
            left += " " + c.args;
        }
        out << "  " << left;
        for (size_t i = left.size(); i < 26; ++i) {
            out << ' ';
        }
        out << c.desc << "\n";
    }
    out << "\nCLI options: run turbo-agent --help\n";
    return out.str();
}

ReplResult repl_execute(Agent & agent, const std::string & line, const ReplServices & services) {
    ReplResult r;
    const std::string s = trim(line);
    if (s.empty() || s[0] != '/') {
        return r; // not a command
    }
    r.handled = true;

    size_t sp = s.find_first_of(" \t");
    std::string cmd = sp == std::string::npos ? s : s.substr(0, sp);
    std::string arg = sp == std::string::npos ? "" : trim(s.substr(sp + 1));

    if (cmd == "/help" || cmd == "/?") {
        r.output = repl_help_text();
    } else if (cmd == "/shutdown") {
        r.output = services.shutdown_server ? services.shutdown_server()
                                            : "server shutdown unavailable";
        r.exit = true;
    } else if (cmd == "/update") {
        if (services.update_self) {
            const bool spawned = services.update_self();
            r.output = spawned
                ? "正在退出客户端并启动自动更新..."
                : "自动更新启动失败，请检查 client update.ps1";
            r.exit = spawned;
        } else {
            r.output = "自动更新不可用";
        }
    } else if (cmd == "/exit" || cmd == "/quit") {
        r.exit = true;
    } else if (cmd == "/new" || cmd == "/clear") {
        std::string err;
        agent.new_session(arg, err);
        if (!err.empty()) {
            r.output = "new conversation failed: " + err;
        } else {
            if (services.clear_transcript) {
                services.clear_transcript();
            }
            r.output = "new conversation " + agent.current_session().id +
                       " · " + agent.current_session().title +
                       "（使用 /resume 查看之前的会话）";
        }
    } else if (cmd == "/resume") {
        std::string err;
        if (arg.empty()) {
            r.output = agent.session_list_text(err);
        } else if (agent.resume_session(arg, err)) {
            if (services.clear_transcript) {
                services.clear_transcript();
            }
            r.output = "resumed " + agent.current_session().id + " · " +
                       agent.current_session().title + " · " +
                       std::to_string(agent.history.size()) + " messages";
        } else {
            r.output = "resume failed: " + err;
        }
    } else if (cmd == "/compact") {
        const int before = agent.estimate_tokens();
        agent.compact();
        r.output = "raw tokens: " + std::to_string(before) + "\n" +
                   agent.context_summary();
    } else if (cmd == "/tokens") {
        r.output = agent.context_summary();
    } else if (cmd == "/compressions") {
        r.output = agent.compression_list_text();
    } else if (cmd == "/history") {
        r.output = history_text(agent);
    } else if (cmd == "/save") {
        const std::string path = arg.empty() ? "turbo-session.json" : arg;
        std::string err;
        r.output = agent.save(path, err) ? ("saved " + path) : ("save failed: " + err);
    } else if (cmd == "/load") {
        const std::string path = arg.empty() ? "turbo-session.json" : arg;
        std::string err;
        if (agent.load(path, err)) {
            if (services.clear_transcript) {
                services.clear_transcript();
            }
            r.output = "loaded " + path + " (" +
                       std::to_string(agent.history.size()) + " messages)";
        } else {
            r.output = "load failed: " + err;
        }
    } else if (cmd == "/model") {
        if (!arg.empty()) {
            agent.cfg.model = arg;
        }
        r.output = "model = " + agent.cfg.model;
    } else if (cmd == "/sys") {
        if (!arg.empty()) {
            agent.sys_prompt = arg;
            r.output = "system prompt updated";
        } else {
            r.output = agent.sys_prompt;
        }
    } else if (cmd == "/effort") {
        if (arg.empty()) {
            r.output = "reasoning effort = " + agent.cfg.reasoning_effort +
                       " (available: off, low, high, xhigh)";
        } else {
            const std::string v = lower_copy(arg);
            if (is_effort_level(v)) {
                agent.cfg.reasoning_effort = v;
                r.output = "reasoning effort = " + v;
            } else {
                r.output = "invalid effort '" + arg + "' (available: off, low, high, xhigh)";
            }
        }
    } else if (cmd == "/approval") {
        if (arg.empty()) {
            r.output = "approval = " + agent.cfg.approval_mode +
                       " (available: auto, ask, yolo)";
        } else {
            const std::string v = lower_copy(arg);
            if (v == "auto" || v == "ask" || v == "yolo") {
                agent.cfg.approval_mode = v;
                if (v == "yolo") {
                    r.output = "approval = yolo (no confirmation, including severe-risk "
                               "operations; decisions are logged)";
                } else {
                    r.output = "approval = " + v;
                }
            } else {
                r.output = "invalid approval mode '" + arg +
                           "' (available: auto, ask, yolo)";
            }
        }
    } else if (cmd == "/image") {
        if (arg.empty()) {
            r.output = std::to_string(agent.pending_image_count()) +
                       " image(s) attached to the next task";
        } else {
            std::string err;
            if (agent.attach_image(arg, err)) {
                r.output = "image attached: " + arg + " (" +
                           std::to_string(agent.pending_image_count()) + " total)";
            } else {
                r.output = "image not attached: " + err;
            }
        }
    } else if (cmd == "/power") {
        if (arg.empty()) {
            r.output = "power = " + std::string(server_control::mode_label(agent.power_mode())) +
                       " (" + agent.power_mode() + ") · vision " +
                       (agent.vision_enabled() ? "on" : "off") +
                       " (available: fast/daily/redblue/duel/N · 低占用/日常/双路/3槽迭代/整数N= N个开发者迭代)";
        } else {
            const std::string trimmed = trim(arg);
            int numeric = 0;
            bool numeric_ok = !trimmed.empty() && trimmed.size() <= 3;
            if (numeric_ok) {
                for (char c : trimmed) {
                    if (!std::isdigit(static_cast<unsigned char>(c))) {
                        numeric_ok = false;
                        break;
                    }
                }
                if (numeric_ok) numeric = atoi(trimmed.c_str());
                if (numeric <= 0) numeric_ok = false;
            }
            if (numeric_ok) {
                if (!services.restart_server) {
                    r.output = "server control unavailable";
                } else {
                    r.output = services.restart_server(std::to_string(numeric), -1);
                }
            } else {
            std::string v = lower_copy(arg);
            if (v == "低占用" || v == "低占用模式" || v == "fast") v = "fast";
            else if (v == "日常" || v == "daily") v = "daily";
            else if (v == "双路" || v == "双路模式" || v == "redblue") v = "redblue";
            else if (v == "3槽迭代" || v == "三槽迭代" || v == "3槽" ||
                     v == "三槽" || v == "迭代" || v == "duel" ||
                     v == "3slot") v = "duel";
            // keep the previous aliases working for existing scripts
            else if (v == "急速") v = "fast";
            else if (v == "红黑对抗" || v == "红黑") v = "redblue";
            if (v != "fast" && v != "daily" && v != "redblue" && v != "duel") {
                r.output = "invalid power '" + arg +
                           "' (fast/daily/redblue/duel/N · 低占用/日常/双路/3槽迭代/整数N)";
            } else if (!services.restart_server) {
                r.output = "server control unavailable";
            } else if (v == "duel") {
                // 3-slot iteration never restarts the local service: it uses
                // the already configured endpoints when they provide > 3
                // usable slots (the entry handler validates and starts).
                r.output = services.restart_server(v, -1);
            } else {
                // /power is a mode switch, not a forced restart: keep the
                // running server when it already has the requested mode and
                // the mode's default vision setting. Never trust cached caps:
                // the server may have been stopped or restarted externally.
                const bool server_up = agent.api().health();
                bool caps_ok = false;
                if (server_up) {
                    std::string cap_err;
                    caps_ok = agent.refresh_caps(cap_err);
                    // The override is a client-side label. Drop it so the
                    // check below reflects the server that is actually
                    // running, then restore it if we skip while in duel.
                    agent.cfg.power_override.clear();
                }
                const bool same_mode = v == agent.power_mode();
                const bool want_vision = v == "daily" || v == "redblue" || v == "duel";
                const bool duel_running =
                    services.duel_active ? services.duel_active() : false;
                const bool mode_ready =
                    v == "duel" ? duel_running : !duel_running;
                if (server_up && caps_ok && same_mode && mode_ready &&
                    agent.vision_enabled() == want_vision) {
                    if (v == "duel") agent.cfg.power_override = "duel";
                    r.output = "power = " + std::string(server_control::mode_label(v)) +
                               " (" + v + ") · ctx " +
                               std::to_string(agent.cfg.n_ctx) +
                               (want_vision ? " · vision on" : " · vision off") +
                               " (already)";
                } else {
                    r.output = services.restart_server(v, -1);
                }
            }
            }
        }
    } else if (cmd == "/vision") {
        if (arg.empty()) {
            r.output = std::string("vision = ") + (agent.vision_enabled() ? "on" : "off") +
                       " (use /vision on|off; restarts the server)";
        } else {
            const std::string v = lower_copy(arg);
            if (v != "on" && v != "off") {
                r.output = "invalid vision '" + arg + "' (on|off)";
            } else if (!services.restart_server) {
                r.output = "server control unavailable";
            } else if (agent.vision_enabled() == (v == "on")) {
                r.output = std::string("vision = ") + v + " (already)";
            } else {
                r.output = services.restart_server(agent.power_mode(), v == "on" ? 1 : 0);
            }
        }
    } else if (cmd == "/copy") {
        r.output = services.copy_transcript ? services.copy_transcript()
                                            : "clipboard copy is only available in the TUI";
    } else if (cmd == "/web" || cmd == "/blueprint") {
        r.output = services.open_web_console
                       ? services.open_web_console()
                       : "blueprint web console unavailable";
    } else if (cmd == "/undo") {
        std::string msg;
        agent.undo_last(msg);
        r.output = msg;
    } else if (cmd == "/status") {
        r.output = services.status ? services.status() : "status unavailable";
    } else if (cmd == "/serverlog") {
        r.output = services.server_log ? services.server_log(arg.empty() ? "40" : arg)
                                       : "server log unavailable";
    } else if (cmd == "/thinking") {
        r.output = services.toggle_thinking ? services.toggle_thinking()
                                            : "reasoning view is only available in the TUI";
    } else {
        r.output = "unknown command, try /help";
    }
    return r;
}

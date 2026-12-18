#include "agent.h"
#include "app/mode_task_executor.h"
#include "app/say_duel_runtime.h"
#include "app/say_task_executor.h"
#include "app/task_executor.h"
#include "app/update_launcher.h"
#include "context/store.h"
#include "plain_observer.h"
#include "presentation/plain_view.h"
#include "repl.h"
#include "server_control.h"
#include "tools.h"
#include "ui/agent_ui.h"
#include "ui/log_tail.h"
#include "ui/terminal.h"
#include "version.h"

#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <cctype>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

// Windows argv arrives in the ANSI codepage; rebuild it as UTF-8 from the
// wide command line so non-ASCII tasks/options survive JSON serialization
std::vector<std::string> utf8_argv() {
    std::vector<std::string> out;
    int argc_w = 0;
    LPWSTR * argv_w = CommandLineToArgvW(GetCommandLineW(), &argc_w);
    if (!argv_w) {
        for (int i = 0; i < __argc; ++i) {
            out.push_back(__argv[i]);
        }
        return out;
    }
    for (int i = 0; i < argc_w; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, argv_w[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t) (n > 0 ? n - 1 : 0), '\0');
        if (n > 1) {
            WideCharToMultiByte(CP_UTF8, 0, argv_w[i], -1, &s[0], n, nullptr, nullptr);
        }
        out.push_back(std::move(s));
    }
    LocalFree(argv_w);
    return out;
}

std::string wu8(const std::wstring & w) {
    if (w.empty()) {
        return {};
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t) n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

LONG WINAPI crash_logger(EXCEPTION_POINTERS * info) {
    // last-resort breadcrumb; the TUI's threads catch and report exceptions
    // themselves, so reaching this filter means something truly unexpected
    if (info && info->ExceptionRecord) {
        FILE * f = fopen("turbo-agent-crash.log", "a");
        if (f) {
            fprintf(f, "crash code=0x%08lX address=%p\n",
                    (unsigned long) info->ExceptionRecord->ExceptionCode,
                    info->ExceptionRecord->ExceptionAddress);
            fclose(f);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void terminate_logger() {
    FILE * f = fopen("turbo-agent-crash.log", "a");
    if (f) {
        fputs("std::terminate\n", f);
        fclose(f);
    }
    abort();
}

void enable_vt_console() {
    SetConsoleOutputCP(CP_UTF8);
    for (DWORD which : { STD_OUTPUT_HANDLE, STD_ERROR_HANDLE }) {
        HANDLE h = GetStdHandle(which);
        DWORD mode = 0;
        if (GetConsoleMode(h, &mode)) {
            SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }
}

bool read_line_utf8(std::string & out);

std::string trim_ascii_copy(const std::string & s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

const char * risk_label(core::ApprovalRisk risk) {
    switch (risk) {
    case core::ApprovalRisk::Safe:    return "safe";
    case core::ApprovalRisk::Confirm: return "confirm";
    case core::ApprovalRisk::Severe:  return "severe";
    }
    return "unknown";
}

core::ApprovalDecision plain_approval(const core::ApprovalRequest & req) {
    fprintf(stderr, "\n[安全确认] %s\n  %s\n  %s\n",
            risk_label(req.risk), req.reason.c_str(), req.summary.c_str());
    fprintf(stderr, "  [y] 允许一次  [a] 本次会话  [r] 本轮全自动  [n] 拒绝 > ");
    fflush(stderr);
    std::string line;
    if (!read_line_utf8(line)) {
        fprintf(stderr, "[已选择] 拒绝（输入结束）\n");
        return core::ApprovalDecision::Deny;
    }
    const std::string s = trim_ascii_copy(line);
    core::ApprovalDecision decision = core::ApprovalDecision::Deny;
    const char * label = "拒绝";
    if (!s.empty() && (s[0] == 'y' || s[0] == 'Y')) {
        decision = core::ApprovalDecision::AllowOnce;
        label = "允许一次";
    } else if (!s.empty() && (s[0] == 'a' || s[0] == 'A')) {
        decision = core::ApprovalDecision::Always;
        label = "本次会话始终允许";
    } else if (!s.empty() && (s[0] == 'r' || s[0] == 'R')) {
        decision = core::ApprovalDecision::AllowRound;
        label = "本轮全自动（本任务后续确认自动通过）";
    }
    fprintf(stderr, "[已选择] %s\n", label);
    fflush(stderr);
    return decision;
}

bool read_line_utf8(std::string & out) {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (GetFileType(in) == FILE_TYPE_CHAR) {
        std::wstring w;
        wchar_t buf[256];
        while (true) {
            DWORD got = 0;
            if (!ReadConsoleW(in, buf, 256, &got, nullptr) || got == 0) {
                out = wu8(w);
                return !out.empty();
            }
            w.append(buf, got);
            if (w.find(L'\n') != std::wstring::npos) {
                break;
            }
        }
        size_t nl = w.find(L'\n');
        if (nl != std::wstring::npos) {
            w = w.substr(0, nl);
        }
        if (!w.empty() && w.back() == L'\r') {
            w.pop_back();
        }
        out = wu8(w);
        return true;
    }
    // piped stdin
    std::string line;
    int c;
    while ((c = getchar()) != EOF && c != '\n') {
        line += (char) c;
    }
    out = line;
    return c != EOF || !line.empty();
}

void print_help() {
    printf("turbo-agent %s - fast local coding agent for llama-server\n",
           app::current_version().c_str());
    printf(
        "\n"
        "usage: turbo-agent [options] [--task \"one-shot task\"]\n"
        "  --url HOST:PORT   server address        (default 127.0.0.1:9001)\n"
        "  --protocol NAME   API protocol          (openai or anthropic; default openai)\n"
        "  --skills DIR      on-demand skills dir  (default .turbo-agent/skills)\n"
        "  --model NAME      model alias           (default qwen3-coder)\n"
        "  --temp T          temperature           (default 0.2)\n"
        "  --effort LEVEL    thinking effort       (off|low|high|xhigh; default: high)\n"
        "  --max-tokens N    completion cap        (default: n_ctx/2, min 4096)\n"
        "  --budget N        context token budget  (default: n_ctx - max_tokens - 1024)\n"
        "  --keep N          recent msgs kept on compact (default 6)\n"
        "  --max-iters N     optional explicit tool-call cap   (default 0 = unlimited; prompt-guided)\n"
        "  --task-time-limit N  task wall-clock budget seconds  (default 1800; 0 = unlimited)\n"
        "  --flow NAME       deprecated; the flow kernel is always used (single)\n"
        "  --harness2        recursive harness refinement for one-shot tasks\n"
        "  --harness-k N     task-level recursion budget (default 1, max 5)\n"
        "  --harness-mode M  parallel or sequential (default parallel)\n"
        "  --harness-domain D  experience-library group (default default)\n"
        "  --harness-task-id ID  evidence dir name under .turbo-agent/h2\n"
        "  --task-file F    one-shot task read from a UTF-8 file\n"
        "  --image PATH      attach an image to the next task (vision model)\n"
        "  --fast-url H:P    dedicated fast-reply server (default: same server)\n"
        "  --warmup          enable background prompt-cache warmup\n"
        "  --no-warmup       disable background prompt-cache warmup\n"
        "  --warmup-only     warm the prompt cache and exit\n"
        "  --no-fast         disable context-aware fast previews\n"
        "  --fast-parallel   start formal task immediately (preview may run slower)\n"
        "  --timeout N       command timeout sec   (default 120)\n"
        "  --cwd DIR         working directory     (default current)\n"
        "  --sessions-dir D  saved conversation dir (default .turbo-agent/sessions)\n"
        "  --env-script F    apply env script (e.g. vcvars64.bat) to all commands\n"
        "  --no-env          skip MSVC environment auto-detection\n"
        "  --approval MODE   auto|ask|yolo (default auto)\n"
        "                    auto: static risk check, prompt for sensitive ops\n"
        "                    ask:  prompt for every file write / command\n"
        "                    yolo: no approval checks\n"
        "  --plain           force line-oriented output (no interactive TUI)\n"
        "  --say-script F    NLSay agent flow script (default scripts/default_agent.nl)\n"
        "  --duel            run the scripted assistant + N-developer duel (default N=3)\n"
        "  --duel-repo D     repository for the duel (required with --duel)\n"
        "  --duel-base REF   base ref (default HEAD)\n"
        "  --duel-mainline B mainline branch (default ta/main)\n"
        "  --duel-gate CMD   optional trusted gate command, repeatable\n"
        "  --duel-run-dir D  run/worktree state directory\n"
        "  --duel-script-dir D assistant/developer NL scripts (default scripts/duel)\n"
        "  --duel-slots N    execution slots sharing --url (default 3)\n"
        "  --duel-max-rounds N  stop after N batches (default 0 = infinite)\n"
        "  --duel-target-promotions N  stop after N successful mainline CAS (default 0)\n"
        "  --duel-developers N  developer nodes in iteration blueprint (default 3; alias --power N)\n"
        "  --no-color        disable ANSI colours in the TUI (NO_COLOR also works)\n"
        "\n"
        "REPL commands: /help lists them all (also /status /serverlog /thinking)\n");
}

std::string trim_config(const std::string & v) {
    size_t b = 0;
    while (b < v.size() && (v[b] == ' ' || v[b] == '\t' || v[b] == '\r' || v[b] == '\n')) ++b;
    size_t e = v.size();
    while (e > b && (v[e - 1] == ' ' || v[e - 1] == '\t' || v[e - 1] == '\r' || v[e - 1] == '\n')) --e;
    return v.substr(b, e - b);
}

// The client reads the same server/config/common.env as the server: HOST/PORT
// locate the API and ALIAS selects the model. Explicit CLI flags still win.
void apply_package_config(AgentConfig & cfg) {
    wchar_t buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    if (n == 0 || n >= 4096) return;
    std::filesystem::path dir = std::filesystem::path(std::wstring(buf, n)).parent_path();
    std::filesystem::path config;
    for (int i = 0; i < 4 && !dir.empty(); ++i) {
        const auto candidate = dir / "server" / "config" / "common.env";
        if (std::filesystem::exists(candidate)) {
            config = candidate;
            break;
        }
        dir = dir.parent_path();
    }
    if (config.empty()) return;
    std::ifstream in(config, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        line = trim_config(line);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim_config(line.substr(0, eq));
        const std::string value = trim_config(line.substr(eq + 1));
        if (key == "HOST" && !value.empty()) {
            cfg.host = (value == "0.0.0.0" || value == "::") ? "127.0.0.1" : value;
        } else if (key == "PORT") {
            const int port = atoi(value.c_str());
            if (port > 0 && port < 65536) cfg.port = port;
        } else if (key == "ALIAS" && !value.empty()) {
            cfg.model = value;
        }
    }
}

std::string default_server_log_path() {
    wchar_t buf[4096];
    const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    const std::filesystem::path exe(std::wstring(buf, n));
    const std::filesystem::path exe_dir = exe.parent_path();

    // package layout: <root>\client\turbo-agent.exe -> <root>\server\server.log
    // walk a few levels up so development builds can also find the file
    std::filesystem::path dir = exe_dir;
    for (int i = 0; i < 4 && !dir.empty(); ++i) {
        const std::filesystem::path candidate = dir / "server" / "server.log";
        if (std::filesystem::exists(candidate)) {
            return candidate.u8string();
        }
        dir = dir.parent_path();
    }
    return (exe_dir.parent_path() / "server" / "server.log").u8string();
}

std::string tail_arg(const std::string & path, const std::string & arg) {
    int n = arg.empty() ? 40 : atoi(arg.c_str());
    if (n <= 0) {
        n = 40;
    }
    return ui::tail_file(path, n);
}

std::string plain_status(Agent & agent, const std::string & host, int port,
                         const std::string & log_path) {
    std::ostringstream out;
    const bool ok = agent.api().health();
    out << "server: " << host << ":" << port << (ok ? " (ready)" : " (down)") << "\n";
    out << "model: " << agent.cfg.model;
    if (agent.cfg.n_ctx > 0) {
        out << " · ctx " << agent.cfg.n_ctx;
    }
    out << "\n";
    out << "effort: " << agent.cfg.reasoning_effort << "\n";
    out << "session: " << agent.current_session().id << " · "
        << agent.current_session().title << "\n";
    out << "approval: " << agent.cfg.approval_mode << "\n";
    out << "context: " << agent.context_summary() << "\n";
    if (agent.prompt_tokens_measured >= 0) {
        out << "last chat: prompt " << agent.prompt_tokens_measured
            << " · completion " << agent.completion_tokens_measured << "\n";
    }
    out << "server log: " << log_path;
    return out.str();
}

bool parse_positive_int(const std::string & text, int & out) {
    if (text.empty()) return false;
    long long value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + (c - '0');
        if (value > 1000) return false;
    }
    if (value <= 0) return false;
    out = static_cast<int>(value);
    return true;
}

bool is_local_host(std::string host) {
    for (char & c : host) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return host.empty() || host == "127.0.0.1" || host == "localhost" ||
           host == "::1" || host == "[::1]";
}

int run_plain_repl(Agent & agent, const std::string & host, int port,
                   const std::string & log_path, const std::string & say_script,
                   int duel_slots, int duel_developers) {
    // Execution always goes through the flow kernel. Plain mode keeps the
    // historical line renderer so reasoning/diff/tool output is unchanged.
    app::FlowTaskExecutor flow(
        agent, std::make_shared<PlainObserver>(),
        [](const core::ApprovalRequest & req) { return plain_approval(req); });
    app::SayTaskExecutor say_executor(flow, say_script);
    app::ModeTaskExecutor executor(say_executor, agent.cfg);
    executor.set_duel_slots(duel_slots);
    executor.set_duel_developers(duel_developers);
    executor.set_event_sink([](const nlohmann::json & event) {
        const std::string type = event.value("type", "");
        if (type == "slot_start") {
            fprintf(stderr, "[duel] %s/%s slot=%s thinking...\n",
                    event.value("agent_id", "?").c_str(),
                    event.value("context", "default").c_str(),
                    event.value("slot_id", "?").c_str());
        } else if (type == "slot_result") {
            fprintf(stderr, "[duel] %s/%s slot=%s %zu bytes\n",
                    event.value("agent_id", "?").c_str(),
                    event.value("context", "default").c_str(),
                    event.value("slot_id", "?").c_str(),
                    event.value("result", std::string()).size());
        } else if (type == "log") {
            fprintf(stderr, "[duel] %s %s\n",
                    event.value("agent_id", "?").c_str(),
                    event.value("text", "").c_str());
        } else if (type == "slot_reclaim_requested" || type == "slot_reclaimed" ||
                   type == "agent_create_error" || type == "agent_reload_error" ||
                   type == "agent_error" || type == "script_error") {
            fprintf(stderr, "[duel] %s %s\n", type.c_str(),
                    event.dump().substr(0, 200).c_str());
        }
    });
    ReplServices svc;
    svc.duel_active = [&executor]() { return executor.duel_active(); };
    svc.server_log = [log_path](const std::string & arg) {
        return tail_arg(log_path, arg);
    };
    svc.status = [&agent, host, port, log_path]() {
        return plain_status(agent, host, port, log_path);
    };
    svc.toggle_thinking = []() {
        return std::string("reasoning view is only available in the interactive TUI");
    };
    svc.restart_server = [&agent, &executor](const std::string & mode, int vision) {
        std::string err;
        int requested_devs = 0;
        const bool numeric_devs = parse_positive_int(mode, requested_devs);
        if (mode == "duel" || numeric_devs) {
            if (requested_devs <= 0) requested_devs = executor.duel_developers();
            if (is_local_host(agent.cfg.host)) {
                if (!server_control::switch_mode("duel", vision, agent.cfg.host,
                                                 agent.cfg.port, err)) {
                    return "server switch failed: " + err;
                }
            } else if (!agent.api().health()) {
                return "server not reachable: " + agent.cfg.host + ":" +
                       std::to_string(agent.cfg.port);
            }
            std::string cap_err;
            agent.cfg.power_override.clear();
            if (!agent.refresh_caps(cap_err)) {
                return std::string("caps refresh failed: ") + cap_err;
            }
            if (!executor.enter_duel("", agent.cfg, {}, 5000, err, requested_devs)) {
                return std::to_string(requested_devs) + "开发者迭代启动失败: " + err;
            }
            agent.cfg.power_override = "duel";
            return "power = " + std::to_string(requested_devs) + "开发者迭代 (duel) · repo=" +
                   executor.duel_repo() +
                   " · slots " + std::to_string(executor.duel_slots()) +
                   " · ctx " + std::to_string(agent.cfg.n_ctx) +
                   " · 输入内容将进入竞争迭代流程";
        }

        executor.leave_duel();
        agent.cfg.power_override.clear();
        const std::string current = agent.power_mode();
        const bool current_vision = agent.vision_enabled();
        if (vision < 0 && mode == current) {
            return std::string("already in ") + server_control::mode_label(mode) + " mode";
        }
        if (vision >= 0 && mode == current && (vision != 0) == current_vision) {
            return std::string("already in ") + server_control::mode_label(mode) +
                   " mode with vision " + (current_vision ? "on" : "off");
        }
        if (!server_control::switch_mode(mode, vision, agent.cfg.host, agent.cfg.port, err)) {
            return "server switch failed: " + err;
        }
        std::string cap_err;
        if (!agent.refresh_caps(cap_err)) {
            return std::string("server switched but caps refresh failed: ") + cap_err;
        }
        return "power = " + std::string(server_control::mode_label(agent.power_mode())) +
               " (" + agent.power_mode() + ") · ctx " + std::to_string(agent.cfg.n_ctx) +
               " · vision " + (agent.vision_enabled() ? "on" : "off");
    };
    svc.copy_transcript = []() {
        return std::string("clipboard copy is only available in the interactive TUI");
    };
    svc.shutdown_server = [&agent]() {
        std::string err;
        if (server_control::stop_server(agent.cfg.host, agent.cfg.port, err)) {
            return std::string("server stopped; exiting");
        }
        return "server shutdown failed: " + err;
    };
    svc.update_self = []() {
        std::string err;
        if (!app::spawn_self_update(err)) {
            std::fprintf(stderr, "[update] %s\n", err.c_str());
            return false;
        }
        return true;
    };

    printf("type a task, or /help\n\n");
    std::string line;
    while (true) {
        fputs("\x1b[1mturbo>\x1b[0m ", stdout);
        fflush(stdout);
        if (!read_line_utf8(line)) {
            break;
        }
        if (line.empty()) {
            continue;
        }
        ReplResult r = repl_execute(agent, line, svc);
        if (r.handled) {
            if (!r.output.empty()) {
                printf("%s\n", r.output.c_str());
            }
            if (r.exit) {
                break;
            }
            continue;
        }
        try {
            const std::string answer = executor.run(line);
            if (executor.duel_active() && !answer.empty()) {
                printf("%s\n", answer.c_str());
            }
        } catch (const std::exception & e) {
            fprintf(stderr, "[error] %s\n", e.what());
        }
        printf("\n\n");
    }
    printf("bye\n");
    return 0;
}

int run_tui(Agent & agent, ui::AgentUiOptions opts, const std::string & banner,
            const std::string & one_shot_task, bool one_shot,
            const std::string & say_script, int duel_slots,
            int duel_developers) {
    ui::AgentUi ui(std::move(opts));
    std::string err;
    if (!ui.start(err)) {
        fprintf(stderr, "[warn] TUI unavailable: %s; using plain mode\n", err.c_str());
        return -1;
    }
    agent.set_observer(&ui);
    // The interactive TUI is a ViewModel shell: task execution always goes
    // through the flow kernel, while input/approval remain shell concerns.
    app::FlowTaskExecutor::ViewModelSink view_sink =
        [&ui](const presentation::ViewModel & model) {
            ui.consume_view_model(model);
        };
    app::FlowTaskExecutor flow(
        agent, nullptr,
        [&ui](const core::ApprovalRequest & req) {
            return ui.request_approval(req);
        },
        view_sink);
    app::SayTaskExecutor say_executor(flow, say_script);
    auto mode_executor =
        std::make_unique<app::ModeTaskExecutor>(say_executor, agent.cfg);
    app::ModeTaskExecutor * mode = mode_executor.get();
    mode->set_duel_slots(duel_slots);
    mode->set_duel_developers(duel_developers);
    mode->set_event_sink([&ui](const nlohmann::json & event) {
        const std::string type = event.value("type", "");
        if (type == "slot_start") {
            const std::string agent = event.value("agent_id", "?");
            const std::string ctx = event.value("context", "default");
            ui.show_system("[duel] " + agent + "/" + ctx + " 思考中...", false);
        } else if (type == "slot_result") {
            const std::string agent = event.value("agent_id", "?");
            const std::string ctx = event.value("context", "default");
            ui.show_system("[duel] " + agent + "/" + ctx + " 回复 " +
                               std::to_string(
                                   event.value("result", std::string()).size()) +
                               " 字节", false);
        } else if (type == "log") {
            const std::string agent = event.value("agent_id", "?");
            const std::string text = event.value("text", "");
            ui.show_system("[duel] " + agent + " " + text, false);
        } else if (type == "slot_reclaim_requested" || type == "slot_reclaimed" ||
                   type == "agent_create_error" || type == "agent_reload_error" ||
                   type == "agent_error" || type == "script_error") {
            ui.show_system("[duel] " + event.dump().substr(0, 240), false);
        }
    });
    std::unique_ptr<app::TaskExecutor> executor = std::move(mode_executor);
    ui.set_cancel_handler([&executor]() { executor->cancel(); });
    ui.set_web_console_handler([mode]() -> std::string {
        std::string url;
        std::string err;
        if (!mode->open_web_console(url, err)) {
            return "网页控制台不可用: " + err;
        }
        const int n = MultiByteToWideChar(CP_UTF8, 0, url.data(),
                                          (int) url.size(), nullptr, 0);
        std::wstring wide((size_t) n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, url.data(), (int) url.size(), wide.data(),
                            n);
        ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr,
                      SW_SHOWNORMAL);
        return "网页蓝图控制台: " + url + "（Ctrl+G 可再次打开）";
    });
    ui.show_system(banner, false);

    ReplServices svc;
    svc.duel_active = [mode]() { return mode->duel_active(); };
    svc.server_log = [&ui](const std::string & arg) { return ui.server_log_tail(arg); };
    svc.status = [&ui, &agent]() {
        return ui.status_text() + "\neffort: " + agent.cfg.reasoning_effort +
               "\npower: " + std::string(server_control::mode_label(agent.power_mode())) +
               " (" + agent.power_mode() + ") · vision " +
               (agent.vision_enabled() ? "on" : "off") +
               "\nsession: " + agent.current_session().id + " · " +
               agent.current_session().title +
               "\ncontext: " + agent.context_summary() +
               "\napproval: " + agent.cfg.approval_mode;
    };
    svc.toggle_thinking = [&ui]() { return ui.toggle_thinking(); };
    svc.restart_server = [&ui, &agent, mode](const std::string & requested,
                                              int vision) {
        std::string err;
        int requested_devs = 0;
        const bool numeric_devs = parse_positive_int(requested, requested_devs);
        if (requested == "duel" || numeric_devs) {
            if (requested_devs <= 0) requested_devs = mode->duel_developers();
            if (is_local_host(agent.cfg.host)) {
                ui.show_system(
                    "正在切换到迭代模式：重启本地服务器并加载模型，"
                    "通常需要 10–40 秒；服务器会以最小化窗口出现在任务栏。",
                    false);
                if (!server_control::switch_mode("duel", vision, agent.cfg.host,
                                                 agent.cfg.port, err)) {
                    return "server switch failed: " + err;
                }
            } else if (!agent.api().health()) {
                return "server not reachable: " + agent.cfg.host + ":" +
                       std::to_string(agent.cfg.port);
            }
            std::string cap_err;
            agent.cfg.power_override.clear();
            if (!agent.refresh_caps(cap_err)) {
                return std::string("caps refresh failed: ") + cap_err;
            }
            if (!mode->enter_duel("", agent.cfg, {}, 5000, err, requested_devs)) {
                return std::to_string(requested_devs) + "开发者迭代启动失败: " + err;
            }
            agent.cfg.power_override = "duel";
            ui.set_power("duel");
            ui.set_context(agent.cfg.n_ctx);
            ui.show_system(
                std::to_string(requested_devs) + "开发者迭代已就绪：slots " +
                    std::to_string(mode->duel_slots()) +
                    " · ctx " + std::to_string(agent.cfg.n_ctx) +
                    " · vision " + (agent.vision_enabled() ? "on" : "off") +
                    "。输入任务开始；/stop 结束当前迭代。",
                false);
            return "power = " + std::to_string(requested_devs) +
                   "开发者迭代 (duel) · repo=" + mode->duel_repo() +
                   " · slots " + std::to_string(mode->duel_slots()) +
                   " · ctx " + std::to_string(agent.cfg.n_ctx) +
                   " · 输入内容将进入竞争迭代流程";
        }

        mode->leave_duel();
        agent.cfg.power_override.clear();
        const std::string current = agent.power_mode();
        const bool current_vision = agent.vision_enabled();
        if (vision < 0 && requested == current) {
            return std::string("already in ") + server_control::mode_label(requested) + " mode";
        }
        if (vision >= 0 && requested == current && (vision != 0) == current_vision) {
            return std::string("already in ") + server_control::mode_label(requested) +
                   " mode with vision " + (current_vision ? "on" : "off");
        }
        ui.show_system("正在切换服务器模式: " +
                           std::string(server_control::mode_label(requested)) +
                           (vision >= 0 ? (vision ? " · vision on" : " · vision off") : "") +
                           "（模型重新加载，请稍候）", false);
        if (!server_control::switch_mode(requested, vision, agent.cfg.host,
                                         agent.cfg.port, err)) {
            return "server switch failed: " + err;
        }
        std::string cap_err;
        if (!agent.refresh_caps(cap_err)) {
            return std::string("server switched but caps refresh failed: ") + cap_err;
        }
        ui.set_power(agent.power_mode());
        ui.set_context(agent.cfg.n_ctx);
        return "power = " + std::string(server_control::mode_label(agent.power_mode())) +
               " (" + agent.power_mode() + ") · ctx " + std::to_string(agent.cfg.n_ctx) +
               " · vision " + (agent.vision_enabled() ? "on" : "off");
    };
    svc.copy_transcript = [&ui]() { return ui.copy_transcript(); };
    svc.clear_transcript = [&ui]() { ui.clear_transcript(); };
    svc.shutdown_server = [&agent]() {
        std::string err;
        if (server_control::stop_server(agent.cfg.host, agent.cfg.port, err)) {
            return std::string("server stopped; exiting");
        }
        return "server shutdown failed: " + err;
    };
    svc.update_self = []() {
        std::string err;
        if (!app::spawn_self_update(err)) {
            std::fprintf(stderr, "[update] %s\n", err.c_str());
            return false;
        }
        return true;
    };

    if (one_shot) {
        ui.echo_user(one_shot_task);
        try {
            const std::string answer = executor->run(one_shot_task);
            if (mode->duel_active() && !answer.empty()) {
                ui.show_system(answer, false);
            }
        } catch (const std::exception & e) {
            ui.show_system(std::string("[error] ") + e.what(), true);
        }
        ui.wait_drained(3000);
        ui.stop();
        agent.set_observer(nullptr);
        return 0;
    }

    while (!ui.exit_requested()) {
        std::string line;
        if (!ui.read_line(line)) {
            break;
        }
        ReplResult r = repl_execute(agent, line, svc);
        if (r.handled) {
            ui.set_effort(agent.cfg.reasoning_effort);
            ui.set_power(agent.power_mode());
            ui.set_approval_mode(agent.cfg.approval_mode);
            ui.set_context(agent.cfg.n_ctx);
            if (!r.output.empty()) {
                ui.show_system(r.output);
            }
            if (r.exit) {
                break;
            }
            continue;
        }
        if (r.exit) {
            break;
        }
        try {
            const std::string answer = executor->run(line);
            if (mode->duel_active() && !answer.empty()) {
                ui.show_system(answer, false);
            }
        } catch (const std::exception & e) {
            ui.show_system(std::string("[error] ") + e.what(), true);
        }
    }
    ui.wait_drained(1200);
    ui.stop();
    agent.set_observer(nullptr);
    return 0;
}

} // namespace

int run_duel(const AgentConfig & base,
             const std::string & repo,
             const std::string & base_ref,
             const std::string & mainline,
             const std::string & worktree_root,
             const std::string & run_dir,
             const std::string & script_dir,
             const std::vector<std::string> & gates,
             int tick_ms,
             int slot_count,
             int max_rounds,
             int target_promotions,
             int developer_count,
             const std::string & task) {
    if (repo.empty()) {
        fprintf(stderr, "[duel] --duel-repo is required\n");
        return 2;
    }
    app::DuelRuntimeConfig config;
    config.repo = repo;
    config.base_ref = base_ref.empty() ? "HEAD" : base_ref;
    config.mainline_ref = mainline.empty() ? "ta/main" : mainline;
    config.worktree_root = worktree_root;
    config.run_dir = run_dir;
    config.script_dir = script_dir.empty() ? "scripts/duel" : script_dir;
    // Gate commands are an optional, explicit operator choice. Quality
    // decisions belong to the NL review/judge/verify nodes, not to a built-in
    // checker.
    config.gate_commands = gates;
    config.tick_ms = tick_ms > 0 ? tick_ms : 5000;
    config.slot_count = slot_count > 0 ? slot_count : 3;
    config.max_rounds = max_rounds > 0 ? max_rounds : 0;
    config.target_promotions = target_promotions > 0 ? target_promotions : 0;
    config.developer_count = developer_count > 0 ? developer_count : 0;
    // Duel slots use the same remote capability probe as the interactive
    // path: derive the context/completion budget from the server's reported
    // n_ctx instead of relying only on compile-time defaults.
    AgentConfig slot_base = base;
    slot_base.approval_mode = "yolo";
    slot_base.fast_reply_enabled = false;
    try {
        ApiClient probe(slot_base.host, slot_base.port, slot_base.protocol);
        const ServerCaps caps = probe.get_caps();
        if (caps.n_ctx > 0) {
            slot_base.caps = caps;
            slot_base.n_ctx = caps.n_ctx;
            if (!slot_base.max_tokens_explicit) {
                int out = caps.n_ctx / 8;
                if (caps.n_predict > 0 && caps.n_predict < out) {
                    out = caps.n_predict;
                }
                if (out > 32768) out = 32768;
                if (out < 8192) {
                    out = caps.n_ctx / 4 < 8192 ? caps.n_ctx / 4 : 8192;
                }
                if (out > 0) slot_base.max_tokens = out;
            }
            if (!slot_base.token_budget_explicit) {
                const int quarter = std::max(1024, caps.n_ctx / 4);
                const int b = caps.n_ctx - slot_base.max_tokens - 1024;
                slot_base.token_budget = b > quarter ? b : quarter;
            }
        }
    } catch (...) {
        // Keep the local defaults when the server cannot be probed.
    }
    config.slot_base = slot_base;
    if (slot_base.n_ctx > 0) {
        fprintf(stderr, "[duel] remote caps: n_ctx=%d max_tokens=%d token_budget=%d\n",
                slot_base.n_ctx, slot_base.max_tokens, slot_base.token_budget);
    }

    app::SayDuelRuntime runtime;
    std::string err;
    if (!runtime.start(config, err)) {
        fprintf(stderr, "[duel] start failed: %s\n", err.c_str());
        return 2;
    }
    runtime.set_event_sink([](const nlohmann::json & event) {
        const std::string type = event.value("type", "");
        if (type == "slot_start") {
            fprintf(stderr, "[duel] %s/%s slot=%s thinking...\n",
                    event.value("agent_id", "?").c_str(),
                    event.value("context", "default").c_str(),
                    event.value("slot_id", "?").c_str());
        } else if (type == "slot_result") {
            const std::string result = event.value("result", "");
            fprintf(stderr, "[duel] %s/%s slot=%s result=%zu bytes\n",
                    event.value("agent_id", "?").c_str(),
                    event.value("context", "default").c_str(),
                    event.value("slot_id", "?").c_str(), result.size());
        } else if (type == "log") {
            fprintf(stderr, "[duel] %s %s\n",
                    event.value("agent_id", "?").c_str(),
                    event.value("text", "").c_str());
        } else if (type == "slot_reclaim_requested" ||
                   type == "slot_reclaimed" ||
                   type == "agent_create_error" ||
                   type == "agent_reload_error" ||
                   type == "agent_error" ||
                   type == "script_error" ||
                   type == "script_reloaded") {
            fprintf(stderr, "[duel] %s %s\n", type.c_str(),
                    event.dump().substr(0, 240).c_str());
        }
    });
    fprintf(stderr, "[duel] repo=%s mainline=%s tick=%dms\n",
            repo.c_str(), config.mainline_ref.c_str(), config.tick_ms);

    if (!task.empty()) {
        std::string out;
        const bool ok = runtime.submit(task, out, err);
        if (!ok) {
            fprintf(stderr, "[duel] task failed: %s\n", err.c_str());
            runtime.stop();
            return 1;
        }
        printf("%s\n", out.c_str());
        std::string status_err;
        printf("%s\n", runtime.status(status_err).c_str());
        runtime.stop();
        return 0;
    }

    std::string line;
    while (true) {
        fputs("\x1b[1mduel>\x1b[0m ", stdout);
        fflush(stdout);
        if (!read_line_utf8(line)) break;
        if (line.empty()) continue;
        if (line == "/exit" || line == "/quit") break;
        if (line == "/stop") {
            runtime.stop();
            break;
        }
        if (line == "/status") {
            std::string e;
            printf("%s\n", runtime.status(e).c_str());
            if (!e.empty()) fprintf(stderr, "[duel] %s\n", e.c_str());
            continue;
        }
        std::string out;
        if (!runtime.submit(line, out, err)) {
            fprintf(stderr, "[duel] %s\n", err.c_str());
            continue;
        }
        printf("%s\n", out.c_str());
    }
    runtime.stop();
    return 0;
}

int main(int argc, char ** argv) {
    enable_vt_console();
    SetUnhandledExceptionFilter(crash_logger);
    std::set_terminate(terminate_logger);

    // UTF-8 command line (see utf8_argv)
    std::vector<std::string> args = utf8_argv();
    argc = (int) args.size();

    AgentConfig cfg;
    apply_package_config(cfg);
    std::string task;
    std::vector<std::string> images;
    std::string cwd_opt;
    std::string env_script_opt;
    std::string say_script_opt;
    bool duel_flag = false;
    std::string duel_repo;
    std::string duel_base = "HEAD";
    std::string duel_mainline = "ta/main";
    std::string duel_worktree_root;
    std::string duel_run_dir;
    std::string duel_script_dir = "scripts/duel";
    std::vector<std::string> duel_gates;
    int duel_tick_ms = 5000;
    int duel_slots = 3;
    int duel_max_rounds = 0;
    int duel_target_promotions = 0;
    int duel_developers = 0;
    bool no_env = false;
    bool harness2 = false;
    std::string flow_opt;
    bool plain_flag = false;
    bool no_color = false;
    bool no_warmup = false;
    bool warmup_enabled = false;
    bool warmup_only = false;
    bool no_fast = false;
    bool max_tokens_set = false;
    bool budget_set = false;

    for (int i = 1; i < argc; ++i) {
        const std::string & a = args[i];
        auto next = [&](const char * name) -> std::string {
            if (i + 1 >= argc) {
                fprintf(stderr, "missing value for %s\n", name);
                exit(2);
            }
            return args[++i];
        };
        if (a == "--version" || a == "-V") {
            printf("%s\n", app::current_version().c_str());
            return 0;
        } else if (a == "-h" || a == "--help") {
            print_help();
            return 0;
        } else if (a == "--url") {
            std::string u = next("--url");
            size_t colon = u.find(':');
            if (colon != std::string::npos) {
                cfg.host = u.substr(0, colon);
                cfg.port = atoi(u.c_str() + colon + 1);
            } else {
                cfg.host = u;
            }
        } else if (a == "--fast-url") {
            std::string u = next("--fast-url");
            size_t colon = u.find(':');
            if (colon != std::string::npos) {
                cfg.fast_host = u.substr(0, colon);
                cfg.fast_port = atoi(u.c_str() + colon + 1);
            } else {
                cfg.fast_host = u;
                cfg.fast_port = cfg.port;
            }
        } else if (a == "--protocol") {
            cfg.protocol = next("--protocol");
            if (cfg.protocol != "openai" && cfg.protocol != "anthropic") {
                fprintf(stderr, "invalid protocol: %s (expected openai or anthropic)\n", cfg.protocol.c_str());
                return 2;
            }
        } else if (a == "--skills") {
            cfg.skills_dir = next("--skills");
        } else if (a == "--sessions-dir") {
            cfg.sessions_dir = next("--sessions-dir");
        } else if (a == "--model") {
            cfg.model = next("--model");
        } else if (a == "--temp") {
            cfg.temperature = atof(next("--temp").c_str());
        } else if (a == "--effort") {
            std::string v = next("--effort");
            for (char & c : v) {
                c = (char) std::tolower((unsigned char) c);
            }
            if (v != "off" && v != "low" && v != "high" && v != "xhigh") {
                fprintf(stderr, "invalid --effort '%s' (expected off, low, high or xhigh)\n", v.c_str());
                return 2;
            }
            cfg.reasoning_effort = v;
        } else if (a == "--max-tokens") {
            cfg.max_tokens = atoi(next("--max-tokens").c_str());
            cfg.max_tokens_explicit = true;
            max_tokens_set = true;
        } else if (a == "--budget") {
            cfg.token_budget = atoi(next("--budget").c_str());
            cfg.token_budget_explicit = true;
            budget_set = true;
        } else if (a == "--keep") {
            cfg.keep_recent = atoi(next("--keep").c_str());
        } else if (a == "--max-iters") {
            cfg.max_iters = atoi(next("--max-iters").c_str());
        } else if (a == "--task-time-limit") {
            cfg.max_task_seconds = atoi(next("--task-time-limit").c_str());
        } else if (a == "--flow") {
            flow_opt = next("--flow");
        } else if (a == "--harness2") {
            harness2 = true;
        } else if (a == "--harness-k") {
            cfg.harness_k = atoi(next("--harness-k").c_str());
            if (cfg.harness_k < 1 || cfg.harness_k > 5) {
                fprintf(stderr, "--harness-k must be between 1 and 5\n");
                return 2;
            }
        } else if (a == "--harness-mode") {
            cfg.h2_mode = next("--harness-mode");
            if (cfg.h2_mode != "parallel" && cfg.h2_mode != "sequential") {
                fprintf(stderr, "invalid --harness-mode (expected parallel or sequential)\n");
                return 2;
            }
        } else if (a == "--harness-domain") {
            cfg.h2_domain = next("--harness-domain");
        } else if (a == "--harness-task-id") {
            cfg.h2_task_id = next("--harness-task-id");
        } else if (a == "--timeout") {
            cfg.cmd_timeout_s = atoi(next("--timeout").c_str());
        } else if (a == "--cwd") {
            cwd_opt = next("--cwd");
        } else if (a == "--env-script") {
            env_script_opt = next("--env-script");
        } else if (a == "--no-env") {
            no_env = true;
        } else if (a == "--say-script") {
            say_script_opt = next("--say-script");
        } else if (a == "--duel") {
            duel_flag = true;
        } else if (a == "--duel-repo") {
            duel_repo = next("--duel-repo");
        } else if (a == "--duel-base") {
            duel_base = next("--duel-base");
        } else if (a == "--duel-mainline") {
            duel_mainline = next("--duel-mainline");
        } else if (a == "--duel-worktree-root") {
            duel_worktree_root = next("--duel-worktree-root");
        } else if (a == "--duel-run-dir") {
            duel_run_dir = next("--duel-run-dir");
        } else if (a == "--duel-script-dir") {
            duel_script_dir = next("--duel-script-dir");
        } else if (a == "--duel-gate") {
            duel_gates.push_back(next("--duel-gate"));
        } else if (a == "--duel-tick-ms") {
            duel_tick_ms = atoi(next("--duel-tick-ms").c_str());
        } else if (a == "--duel-slots") {
            duel_slots = atoi(next("--duel-slots").c_str());
        } else if (a == "--duel-max-rounds") {
            duel_max_rounds = atoi(next("--duel-max-rounds").c_str());
        } else if (a == "--duel-target-promotions") {
            duel_target_promotions = atoi(next("--duel-target-promotions").c_str());
        } else if (a == "--duel-developers" || a == "--power") {
            const std::string raw = next(a.c_str());
            int parsed = 0;
            if (!parse_positive_int(raw, parsed)) {
                fprintf(stderr, "invalid %s '%s' (expected a positive integer)\n",
                        a.c_str(), raw.c_str());
                return 2;
            }
            duel_developers = parsed;
        } else if (a == "--plain" || a == "--no-ui") {
            plain_flag = true;
        } else if (a == "--no-color") {
            no_color = true;
        } else if (a == "--no-warmup") {
            no_warmup = true;
            warmup_enabled = false;
        } else if (a == "--warmup") {
            warmup_enabled = true;
        } else if (a == "--warmup-only") {
            warmup_only = true;
        } else if (a == "--no-fast") {
            no_fast = true;
        } else if (a == "--fast-parallel") {
            cfg.fast_wait_ms = 0;
        } else if (a == "--approval") {
            const std::string mode = next("--approval");
            if (mode != "auto" && mode != "ask" && mode != "yolo") {
                fprintf(stderr, "invalid --approval '%s' (expected auto, ask or yolo)\n",
                        mode.c_str());
                return 2;
            }
            cfg.approval_mode = mode;
        } else if (a == "--verbose" || a == "-v") {
            cfg.verbose = true;
        } else if (a == "--task") {
            task = next("--task");
        } else if (a == "--image") {
            images.push_back(next("--image"));
        } else if (a == "--task-file") {
            const std::string path = next("--task-file");
            FILE * f = fopen(path.c_str(), "rb");
            if (!f) {
                fprintf(stderr, "cannot open task file %s\n", path.c_str());
                return 2;
            }
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            task.resize(sz > 0 ? sz : 0);
            if (sz > 0) {
                size_t got = fread(&task[0], 1, task.size(), f);
                task.resize(got);
            }
            fclose(f);
        } else {
            fprintf(stderr, "unknown option: %s\n", a.c_str());
            print_help();
            return 2;
        }
    }

    if (!flow_opt.empty() && flow_opt != "single") {
        fprintf(stderr, "invalid --flow '%s' (expected single)\n", flow_opt.c_str());
        return 2;
    }
    // --flow single is accepted for compatibility; every execution path now
    // uses the flow kernel, so the flag no longer selects a second mode.

    if (!cwd_opt.empty()) {
        std::wstring w((size_t) MultiByteToWideChar(CP_UTF8, 0, cwd_opt.data(), (int) cwd_opt.size(), nullptr, 0), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, cwd_opt.data(), (int) cwd_opt.size(), &w[0], (int) w.size());
        if (!SetCurrentDirectoryW(w.c_str())) {
            fprintf(stderr, "cannot chdir to %s\n", cwd_opt.c_str());
        }
    }
    wchar_t wdir[4096];
    GetCurrentDirectoryW(4096, wdir);
    tools::cwd = wu8(wdir);

    // TUI mode folds startup diagnostics into the welcome panel instead of
    // printing raw log lines above the interactive screen.
    const bool tui_candidate = !plain_flag && ui::Terminal::is_console() && !harness2;

    // bring MSVC tools (cl/ninja/cmake) into this process env so every
    // run_command child inherits them; one-time cost, no per-command overhead
    bool env_applied = false;
    if (!no_env) {
        std::string vcvars = env_script_opt.empty() ? tools::detect_msvc_env() : env_script_opt;
        if (!vcvars.empty() && tools::apply_env_script(vcvars)) {
            env_applied = true;
            if (!tui_candidate) {
                fprintf(stderr, "[env] applied %s\n", vcvars.c_str());
            }
        }
    }

    if (duel_flag) {
        return run_duel(cfg, duel_repo, duel_base, duel_mainline,
                        duel_worktree_root, duel_run_dir, duel_script_dir,
                        duel_gates, duel_tick_ms, duel_slots,
                        duel_max_rounds, duel_target_promotions,
                        duel_developers, task);
    }

    context::Store context_store;
    const std::string session_dir = cfg.sessions_dir.empty()
        ? (std::filesystem::u8path(tools::cwd) / ".turbo-agent" / "sessions").u8string()
        : cfg.sessions_dir;
    context::Manager * session_context = context_store.get_or_create("default", session_dir);
    Agent agent(cfg, session_context);
    if (env_applied) {
        agent.sys_prompt += "\n构建环境:cl.exe/ninja/cmake 已在 PATH,C++ 项目用 cmake -B build -G Ninja 构建与验证。\n";
    }

    const bool server_healthy = agent.api().health();
    if (!server_healthy) {
        if (!tui_candidate) {
            fprintf(stderr, "[warn] llama-server not healthy at %s:%d, start it first\n",
                    cfg.host.c_str(), cfg.port);
        }
    } else {
        std::vector<std::string> models = agent.api().get_models();
        if (!models.empty()) {
            bool found = false;
            for (auto & m : models) {
                if (m == cfg.model) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (!tui_candidate) {
                    fprintf(stderr, "[warn] model '%s' not on server, using '%s'\n",
                            cfg.model.c_str(), models[0].c_str());
                }
                agent.cfg.model = models[0];
                cfg.model = models[0];
            }
        }

        // adapt to what the server reports: context size, completion cap, tool support
        ServerCaps caps = agent.api().get_caps();
        if (caps.n_ctx > 0) {
            agent.cfg.n_ctx = caps.n_ctx;
            agent.cfg.caps = caps;
            if (!max_tokens_set) {
                int out = caps.n_ctx / 8; // a completion larger than this rarely helps
                if (caps.n_predict > 0 && caps.n_predict < out) {
                    out = caps.n_predict;
                }
                if (out > 32768) {
                    out = 32768;
                }
                if (out < 8192) {
                    out = caps.n_ctx / 4 < 8192 ? caps.n_ctx / 4 : 8192;
                }
                agent.cfg.max_tokens = out;
            }
            if (!budget_set) {
                int b = caps.n_ctx - agent.cfg.max_tokens - 1024;
                agent.cfg.token_budget = b > caps.n_ctx / 4 ? b : caps.n_ctx / 4;
            }
            cfg = agent.cfg;
            if (!tui_candidate) {
                fprintf(stderr, "[caps] n_ctx=%d n_predict=%d slots=%d tools=%d parallel_tools=%d "
                                "-> max_tokens=%d budget=%d\n",
                        caps.n_ctx, caps.n_predict, caps.total_slots, (int) caps.tools,
                        (int) caps.parallel_tool_calls, agent.cfg.max_tokens, agent.cfg.token_budget);
            }
        }
    }

    agent.cfg.fast_reply_enabled = !no_fast;
    bool image_failed = false;
    for (const auto & path : images) {
        std::string image_err;
        if (!agent.attach_image(path, image_err)) {
            fprintf(stderr, "[image] %s\n", image_err.c_str());
            image_failed = true;
        }
    }
    if (image_failed && !task.empty()) {
        return 2;
    }

    if (warmup_only) {
        const bool ok = agent.warmup();
        fprintf(stderr, "[warmup] %s\n", ok ? "prompt cache ready" : "warmup failed");
        return ok ? 0 : 1;
    }
    // Interactive startup: prefill the stable system prompt + available tool
    // schemas in the background. The server may have one slot, so a task submitted
    // waits for this request, but the task's own prompt is then mostly cached.
    if (warmup_enabled && !no_warmup && task.empty() && server_healthy) {
        AgentConfig wcfg = agent.cfg;
        wcfg.quiet = true;
        const std::string wsys = agent.sys_prompt;
        std::thread([wcfg, wsys]() mutable {
            try {
                Agent warm(wcfg);
                warm.sys_prompt = wsys;
                warm.warmup();
            } catch (...) {
            }
        }).detach();
    }

    const std::string server_log = default_server_log_path();
    bool use_tui = tui_candidate;
    const bool color = !no_color && getenv("NO_COLOR") == nullptr;

    std::ostringstream banner;
    banner << "turbo-agent " << app::current_version() << " · " << cfg.model << "\n";
    banner << "server " << cfg.host << ":" << cfg.port;
    if (agent.cfg.n_ctx > 0) {
        banner << " · ctx " << agent.cfg.n_ctx;
    }
    banner << " · " << (server_healthy ? "ready" : "not ready")
           << " · effort " << cfg.reasoning_effort
           << " · approval " << cfg.approval_mode << "\n";
    if (env_applied) {
        banner << "env MSVC build tools applied\n";
    }
    if (agent.cfg.caps.tools) {
        banner << "tool calling enabled · slots " << agent.cfg.caps.total_slots << "\n";
    }
    banner << "cwd " << tools::cwd << "\n";
    banner << "session " << agent.current_session().id << " · "
           << agent.current_session().title << "\n";
    if (warmup_enabled && task.empty() && server_healthy) {
        banner << "prompt cache: warming system+tools in background\n";
    }
    banner << "输入任务；Ctrl+J/Shift+Enter 换行；/ 命令；Ctrl+O 收起思考；"
              "Ctrl+G 网页蓝图；滚轮/PageUp 回滚；Shift+拖动选择；"
              "Ctrl+Y/F2 复制全文；Ctrl+D 退出";

    if (use_tui) {
        ui::AgentUiOptions uo;
        uo.host = cfg.host;
        uo.port = cfg.port;
        uo.model = cfg.model;
        uo.cwd = tools::cwd;
        uo.server_log = server_log;
        uo.history_file = (std::filesystem::path(tools::cwd) /
                           ".turbo-agent" / "history.txt").u8string();
        uo.n_ctx = agent.cfg.n_ctx;
        uo.initial_effort = agent.cfg.reasoning_effort;
        uo.initial_power = agent.power_mode();
        uo.initial_approval = agent.cfg.approval_mode;
        uo.color = color;
        uo.initial_server_health = server_healthy ? 3 : 1;

        const bool one_shot = !task.empty();
        const int rc = run_tui(agent, uo, banner.str(), task, one_shot, say_script_opt,
                               duel_slots, duel_developers);
        if (rc >= 0) {
            return rc;
        }
        use_tui = false; // terminal setup failed; fall through to plain mode
    }

    printf("\x1b[1mturbo-agent %s\x1b[0m  %s:%d  model=%s  cwd=%s\n",
           app::current_version().c_str(), cfg.host.c_str(), cfg.port,
           cfg.model.c_str(), tools::cwd.c_str());

    if (!task.empty()) {
        // One-shot uses the same flow kernel as the interactive shells. The
        // plain observer stays attached as the terminal renderer so streamed
        // output and tool progress are unchanged.
        try {
            app::FlowTaskExecutor flow(
                agent, std::make_shared<PlainObserver>(),
                [](const core::ApprovalRequest & req) { return plain_approval(req); },
                {}, harness2 ? "harness2" : "task");
            app::SayTaskExecutor executor(flow, say_script_opt);
            executor.run(task);
        } catch (const std::exception & e) {
            fprintf(stderr, "[error] %s\n", e.what());
        }
        printf("\n");
        return 0;
    }

    return run_plain_repl(agent, cfg.host, cfg.port, server_log, say_script_opt,
                          duel_slots, duel_developers);
}

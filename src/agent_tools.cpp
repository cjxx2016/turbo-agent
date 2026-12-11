// Tool execution, the approval gate and the approval audit log.

#include "agent.h"
#include "agent_internal.h"
#include "screenshot.h"
#include "tools.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

using namespace agent_detail;

std::string Agent::execute_tool(const std::string & name, const nlohmann::json & args) {
    std::string err;
    std::string r;
    std::string path = get_str(args, "path");
    {
        std::string policy_err;
        const bool write_tool = name == "write_file" || name == "append_file" ||
                                name == "edit_file";
        const bool web_tool = name == "web_fetch" || name == "web_search";
        if (write_tool && !tools::write_allowed(tool_ctx_, policy_err)) {
            return "ERROR: " + policy_err;
        }
        if (name == "run_command" && !tools::run_allowed(tool_ctx_, policy_err)) {
            return "ERROR: " + policy_err;
        }
        if (web_tool && !tools::web_allowed(tool_ctx_, policy_err)) {
            return "ERROR: " + policy_err;
        }
        if (name == "git" && get_str(args, "action") == "commit" &&
            !tools::git_write_allowed(tool_ctx_, policy_err)) {
            return "ERROR: " + policy_err;
        }
    }
    if (name == "read_file") {
        r = tools::read_file(tool_ctx_, path, (int) get_num(args, "offset"),
                             (int) get_num(args, "limit"), err);
    } else if (name == "write_file" || name == "append_file") {
        std::string content = get_str(args, "content");
        const bool ok = name == "write_file"
            ? tools::write_file(tool_ctx_, path, content, err)
            : tools::append_file(tool_ctx_, path, content, err);
        if (ok) {
            r = (name == "write_file" ? "wrote " : "appended ") + std::to_string(content.size()) +
                " bytes to " + path + "; " + write_report(tool_ctx_, path);
        }
    } else if (name == "edit_file") {
        r = tools::edit_file(tool_ctx_, path, get_str(args, "old_text"),
                             get_str(args, "new_text"), get_bool(args, "replace_all"), err);
        if (err.empty()) {
            r += "; " + write_report(tool_ctx_, path);
        }
    } else if (name == "list_dir") {
        r = tools::list_dir(tool_ctx_, path);
    } else if (name == "find_files") {
        int maxr = (int) get_num(args, "max_results", 50);
        r = tools::find_files(tool_ctx_, path, get_str(args, "pattern"), maxr > 0 ? maxr : 50);
    } else if (name == "search_text") {
        int maxr = (int) get_num(args, "max_results", 50);
        r = tools::search_text(tool_ctx_, path, get_str(args, "pattern"), maxr > 0 ? maxr : 50);
    } else if (name == "run_command") {
        int t = (int) get_num(args, "timeout_sec", cfg.cmd_timeout_s);
        r = tools::run_command(tool_ctx_, get_str(args, "command"),
                               (t > 0 ? t : cfg.cmd_timeout_s) * 1000);
    } else if (name == "web_fetch") {
        const int offset = (int) get_num(args, "offset", 0);
        const int max_bytes = (int) get_num(args, "max_bytes", 16384);
        r = tools::web_fetch(get_str(args, "url"), offset > 0 ? (size_t) offset : 0,
                             max_bytes > 0 ? (size_t) max_bytes : 16384);
    } else if (name == "web_search") {
        int maxr = (int) get_num(args, "max_results", 5);
        r = tools::web_search(get_str(args, "query"), maxr > 0 ? maxr : 5);
    } else if (name == "git") {
        std::vector<std::string> paths;
        if (args.contains("paths") && args["paths"].is_array()) {
            for (const auto & p : args["paths"]) {
                if (p.is_string()) {
                    paths.push_back(p.get<std::string>());
                }
            }
        }
        r = tools::git_run(tool_ctx_, get_str(args, "action"), get_str(args, "path"),
                           get_bool(args, "staged"), get_str(args, "message"), paths);
    } else if (name == "list_windows") {
        r = screenshot::list_windows();
    } else if (name == "screenshot") {
        if (!cfg.caps.vision) {
            err = "当前模型没有视觉输入，无法理解截图";
        } else {
            image::Attachment img;
            std::string shot_err;
            if (screenshot::capture(get_str(args, "window"), img, shot_err)) {
                tool_images_.push_back(std::move(img));
                r = "screenshot captured and attached to the next model turn; "
                    "the temporary png has been deleted";
            } else {
                err = shot_err;
            }
        }
    } else if (name == "view_image") {
        if (!cfg.caps.vision) {
            err = "当前模型没有视觉输入，无法理解图片";
        } else {
            const std::string path = get_str(args, "path");
            const std::string url = get_str(args, "url");
            image::Attachment img;
            std::string image_err;
            const bool ok = !url.empty()
                ? image::load_url(url, img, image_err)
                : (!path.empty() ? image::load(path, img, image_err) : false);
            if (ok) {
                tool_images_.push_back(std::move(img));
                r = "image attached to the next model turn: " +
                    (url.empty() ? path : url);
            } else {
                err = image_err.empty() ? "view_image needs path or url" : image_err;
            }
        }
    } else if (name == "load_skill") {
        std::string skill = get_str(args, "name");
        if (!valid_skill_name(skill)) {
            err = "invalid skill name";
        } else {
            r = tools::read_file(tool_ctx_, cfg.skills_dir + "/" + skill + "/SKILL.md",
                                 1, 400, err);
        }
    } else if (name == "todo_write") {
        todos = nlohmann::json::array();
        if (args.contains("todos") && args["todos"].is_array()) {
            for (const auto & t : args["todos"]) {
                todos.push_back({
                    {"content", get_str(t, "content")},
                    {"status", get_str(t, "status", "pending")},
                });
            }
        }
        r = "task plan updated:\n" + todo_render();
    } else if (name == "todo_read") {
        r = todo_render().empty() ? "(no task plan)" : todo_render();
    } else {
        err = "unknown tool: " + name;
    }
    if (!err.empty()) {
        r = "ERROR: " + err;
    }
    if (r.empty()) {
        r = "(empty result)";
    }
    return r;
}



std::string Agent::approval_gate(const std::string & name, const nlohmann::json & args) {
    if (cfg.approval_mode == "yolo") {
        // YOLO never prompts or blocks, but still records non-routine operations
        // so there is an audit trail after the fact.
        policy::Request req = policy::classify(name, args, workspace_);
        if (req.risk != policy::Risk::Safe) {
            log_approval(req, "ALLOW_YOLO", "approval checks disabled by yolo mode");
        }
        return {};
    }
    policy::Request req = policy::classify(name, args, workspace_);
    if (cfg.approval_mode == "ask" && policy::is_mutating_tool(name) &&
        req.risk == policy::Risk::Safe) {
        req.risk = policy::Risk::Confirm;
        req.reason = "ask 模式要求确认所有写操作";
    }
    if (req.risk == policy::Risk::Safe) {
        return {};
    }
    if (req.risk == policy::Risk::Severe) {
        log_approval(req, "DENY_SEVERE", "auto policy");
        if (observer) {
            observer->on_notice(NoticeLevel::Error,
                "[安全策略] 已拒绝严重风险操作: " + req.reason + " | " + req.summary);
        }
        return "ERROR: blocked by auto safety policy: " + req.reason +
               ". This operation was logged and must not be retried; choose a safe alternative.";
    }
    if (round_auto_) {
        log_approval(req, "ALLOW_ROUND_CACHED", "user enabled automatic approval for this task");
        return {};
    }
    if (always_allowed_.find(req.key) != always_allowed_.end()) {
        log_approval(req, "ALLOW_SESSION", "cached always-allow");
        return {};
    }

    policy::Decision decision = policy::Decision::Deny;
    if (approval_handler) {
        try {
            decision = approval_handler(req);
        } catch (const std::exception & e) {
            log_approval(req, "DENY", std::string("approval handler exception: ") + e.what());
            decision = policy::Decision::Deny;
        } catch (...) {
            log_approval(req, "DENY", "approval handler exception");
            decision = policy::Decision::Deny;
        }
    } else {
        log_approval(req, "DENY", "no interactive approval handler");
    }

    if (decision == policy::Decision::AllowRound) {
        round_auto_ = true;
        log_approval(req, "ALLOW_ROUND", "user enabled automatic approval for this task");
        return {};
    }
    if (decision == policy::Decision::Always) {
        always_allowed_.insert(req.key);
        log_approval(req, "ALLOW_ALWAYS", "user chose always for this session");
        return {};
    }
    if (decision == policy::Decision::AllowOnce) {
        log_approval(req, "ALLOW_ONCE", "user approved once");
        return {};
    }
    log_approval(req, "DENY_USER", "user denied");
    if (observer) {
        observer->on_notice(NoticeLevel::Warn,
            "[安全策略] 已拒绝操作: " + req.reason + " | " + req.summary);
    }
    return "ERROR: user denied this operation: " + req.reason +
           ". Do not retry it unchanged; revise the plan or ask the user.";
}

void Agent::log_approval(const policy::Request & req, const std::string & decision,
                         const std::string & detail) {
    try {
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::u8path(workspace_) / ".turbo-agent";
        std::filesystem::create_directories(dir, ec);
        std::ofstream out(dir / "approvals.log", std::ios::app | std::ios::binary);
        if (!out) {
            return;
        }
        std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &now);
        char ts[32]{};
        std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);
        out << ts << " [" << cfg.approval_mode << "] " << policy::risk_label(req.risk)
            << " " << decision
            << " tool=" << req.tool
            << " reason=\"" << brief(req.reason, 240) << "\""
            << " target=\"" << brief(req.target, 320) << "\""
            << " summary=\"" << brief(req.summary, 240) << "\""
            << " detail=\"" << brief(detail, 160) << "\"\n";
    } catch (...) {
        // approval logging must never break the agent loop
    }
}

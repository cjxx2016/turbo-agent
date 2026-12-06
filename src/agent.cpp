#include "agent.h"
#include "harness2.h"
#include "plain_observer.h"
#include "prompts.h"
#include "screenshot.h"
#include "tools.h"

#include <windows.h>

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

namespace {

const char * C_RESET  = "\x1b[0m";
const char * C_CYAN   = "\x1b[36m";
const char * C_DIM    = "\x1b[2m";
const char * C_YELLOW = "\x1b[33m";

const char * SYS_PROMPT_RULES =
    "\n\n工作方式:\n"
    "1. 复杂任务先 todo_write 列步骤,一次只推进一项,完成后更新状态。\n"
    "2. 改代码前先 read_file 看现状;同一文件不要反复整读,用 offset/limit 定位。\n"
    "3. 大文件(超过 8KB)分块写:write_file 写骨架,append_file 追加,最后补闭合标记\n"
    "   (HTML 要写 </html>)。单次工具内容控制在 6KB 左右,超过会被 max_tokens 截断。\n"
    "4. 每次写入都会回报文件总字节数与语法状态:看到 INCOMPLETE 就继续追加;看到\n"
    "   syntax error 必须先修好再往下写。\n"
    "5. 交付前做运行时验证,不只查语法:用 run_command 跑 node --check、headless 打开页面、\n"
    "   检查控制台输出,确认页面能打开、没有 JS 错误、任务里的硬性数字(数量/尺寸/层数)达标。\n"
    "   只有文件存在不算完成。\n"
    "6. 失败时先分清环境问题和代码问题:命令不存在就换命令,代码报错就改代码;不要重复\n"
    "   同样的失败调用,也不要空谈计划。\n"
    "7. 需要外部资料先用 web_search 找候选,再用 web_fetch 读具体页面;找文件用\n"
    "   find_files,搜内容用 search_text;命中技能时先 load_skill(name) 读完整流程。\n"
    "8. 只做任务要求的事:不顺手重构、不添加未要求的功能或文件;能复用工作区已有结构就不要新建。\n"
    "   一次性脚本放 _scratch/,交付前删掉,交付目录里只留任务要求的文件。\n"
    "9. 相互独立的读取/搜索可以一次发出多个工具调用,减少往返。\n"
    "10. 回复简洁,不复述工具输出;完成后用几句话说明做了什么、验证结果、遗留问题。\n"
    "11. 在 git 仓库中先用 git status/diff 了解改动;只有用户明确要求时才 git commit,\n"
    "    commit 必须给出明确的 paths 列表,不要擅自提交。\n"
    "12. 做 UI/应用迭代时可先 run_command 启动程序,用 list_windows 找窗口标题,再用\n"
    "    screenshot 捕获全屏或指定窗口;截图会自动附加给你并在编码后删除,不要保存截图文件。\n"
    "13. 用户给出图片路径、图片 URL,或描述图片/窗口位置时,应主动调用 view_image\n"
    "    (本地路径或 http(s) 链接)、list_windows 或 screenshot 去查看,不要只凭文字猜测;\n"
    "    查看后再决定是否修改代码/界面。\n";

nlohmann::json str_prop(const char * desc) {
    return {{"type", "string"}, {"description", desc}};
}

nlohmann::json int_prop(const char * desc) {
    return {{"type", "integer"}, {"description", desc}};
}

nlohmann::json bool_prop(const char * desc) {
    return {{"type", "boolean"}, {"description", desc}};
}

nlohmann::json fn(const char * name, const char * desc, nlohmann::json params) {
    return {
        {"type", "function"},
        {"function", {{"name", name}, {"description", desc}, {"parameters", std::move(params)}}},
    };
}

nlohmann::json build_tools_schema(const std::set<std::string> & allowed) {
    nlohmann::json todo_item = {
        {"type", "object"},
        {"properties", {
            {"content", str_prop("task description")},
            {"status", str_prop("pending | in_progress | done")},
        }},
        {"required", nlohmann::json::array({"content", "status"})},
    };
    nlohmann::json todo_params = {
        {"type", "object"},
        {"properties", {
            {"todos", {
                {"type", "array"},
                {"description", "list of {content, status}"},
                {"items", todo_item},
            }},
        }},
        {"required", nlohmann::json::array({"todos"})},
    };
    nlohmann::json all = nlohmann::json::array({
        fn("read_file", "read a text file with line numbers",
           {{"type", "object"},
            {"properties",
             {{"path", str_prop("file path, absolute or relative to working dir")},
              {"offset", int_prop("start line, 1-based")},
              {"limit", int_prop("max lines to read")}}},
            {"required", nlohmann::json::array({"path"})}}),
        fn("write_file", "create or overwrite a file",
           {{"type", "object"},
            {"properties",
             {{"path", str_prop("file path")},
              {"content", str_prop("full new file content")}}},
            {"required", nlohmann::json::array({"path", "content"})}}),
        fn("append_file", "append content at the end of a file, creating it when missing; "
                          "use it to build a large file in chunks",
           {{"type", "object"},
            {"properties",
             {{"path", str_prop("file path")},
              {"content", str_prop("text to append verbatim")}}},
            {"required", nlohmann::json::array({"path", "content"})}}),
        fn("edit_file", "exact-match search and replace in a file",
           {{"type", "object"},
            {"properties",
             {{"path", str_prop("file path")},
              {"old_text", str_prop("exact existing text to replace, must be unique")},
              {"new_text", str_prop("replacement text")},
              {"replace_all", bool_prop("replace every occurrence")}}},
            {"required", nlohmann::json::array({"path", "old_text", "new_text"})}}),
        fn("list_dir", "list directory entries",
           {{"type", "object"},
            {"properties", {{"path", str_prop("directory path, default working dir")}}}}),
        fn("find_files", "recursively find files by name pattern (* and ? wildcards)",
           {{"type", "object"},
            {"properties",
             {{"path", str_prop("root directory, default working dir")},
              {"pattern", str_prop("filename pattern, case-insensitive, e.g. *.cpp")},
              {"max_results", int_prop("result limit, default 50")}}},
            {"required", nlohmann::json::array({"pattern"})}}),
        fn("search_text", "recursive text search in file contents",
           {{"type", "object"},
            {"properties",
             {{"path", str_prop("root directory, default working dir")},
              {"pattern", str_prop("case-insensitive text pattern")},
              {"max_results", int_prop("result limit, default 50")}}},
            {"required", nlohmann::json::array({"pattern"})}}),
        fn("run_command", "run a shell command (cmd.exe /c), returns stdout+stderr and exit code",
           {{"type", "object"},
            {"properties",
             {{"command", str_prop("shell command")},
              {"timeout_sec", int_prop("timeout seconds, default 120")}}},
            {"required", nlohmann::json::array({"command"})}}),
        fn("web_fetch", "fetch a web page as plain text",
           {{"type", "object"},
            {"properties", {{"url", str_prop("absolute http/https URL")}}},
            {"required", nlohmann::json::array({"url"})}}),
        fn("web_search", "search the web and return title, URL and snippet",
           {{"type", "object"},
            {"properties",
             {{"query", str_prop("search query")},
              {"max_results", int_prop("result limit, default 5")}}},
            {"required", nlohmann::json::array({"query"})}}),
        fn("git", "inspect or commit git changes; action=status|diff|log|commit",
           {{"type", "object"},
            {"properties",
             {{"action", str_prop("status, diff, log or commit")},
              {"path", str_prop("optional file path for diff")},
              {"staged", bool_prop("diff staged changes")},
              {"message", str_prop("commit message (commit only)")},
              {"paths", {{"type", "array"},
                         {"items", {{"type", "string"}}},
                         {"description", "explicit paths to stage/commit"}}}}},
            {"required", nlohmann::json::array({"action"})}}),
        fn("list_windows", "list visible top-level window titles (for screenshot targeting)",
           {{"type", "object"}, {"properties", nlohmann::json::object()}}),
        fn("screenshot", "capture the screen or a visible window and attach it as an image; "
                          "the temporary png is deleted after encoding",
           {{"type", "object"},
            {"properties",
             {{"window", str_prop("optional window title substring; empty means full screen")}}}}),
        fn("view_image", "load an image from a local path or http(s) URL and attach it "
                         "for visual understanding",
           {{"type", "object"},
            {"properties",
             {{"path", str_prop("local image path (optional)")},
              {"url", str_prop("http(s) image URL (optional)")}}}}),
        fn("load_skill", "load an on-demand workflow from the configured skills directory",
           {{"type", "object"},
            {"properties", {{"name", str_prop("skill directory name")}}},
            {"required", nlohmann::json::array({"name"})}}),
        fn("todo_write", "replace the task plan; status is pending/in_progress/done", todo_params),
        fn("todo_read", "read the current task plan",
           {{"type", "object"}, {"properties", nlohmann::json::object()}}),
    });
    if (allowed.empty()) {
        return all;
    }
    auto wanted = [&](const std::string & name) {
        if (name == "todo_write" || name == "todo_read") return true;
        auto has = [&](const char * cap) { return allowed.count(cap) != 0; };
        if (name == "read_file" || name == "write_file" || name == "append_file" ||
            name == "edit_file" || name == "list_dir" || name == "find_files" ||
            name == "search_text") return has("files");
        if (name == "run_command") return has("shell");
        if (name == "web_fetch" || name == "web_search") return has("web");
        if (name == "git") return has("git");
        if (name == "list_windows" || name == "screenshot") return has("screen");
        if (name == "view_image") return has("image") || has("screen");
        if (name == "load_skill") return true;
        return true;
    };
    nlohmann::json out = nlohmann::json::array();
    for (const auto & tool : all) {
        if (tool.contains("function") && tool["function"].contains("name") &&
            tool["function"]["name"].is_string()) {
            if (wanted(tool["function"]["name"].get<std::string>())) {
                out.push_back(tool);
            }
        } else {
            out.push_back(tool);
        }
    }
    return out;
}

std::string brief(const std::string & s, size_t max_len) {
    std::string r;
    for (char c : s) {
        r += (c == '\n' || c == '\r') ? ' ' : c;
        if (r.size() >= max_len) {
            r += "...";
            break;
        }
    }
    return r;
}

std::string slurp(const std::string & path) {
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in) {
        return "";
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string lower_copy(std::string s) {
    for (char & c : s) {
        c = (char) std::tolower((unsigned char) c);
    }
    return s;
}

bool ends_with(const std::string & s, const std::string & tail) {
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

// inline <script> bodies, joined; skips src=, importmap and data blocks
std::string extract_inline_js(const std::string & html) {
    std::string out;
    size_t pos = 0;
    while ((pos = html.find("<script", pos)) != std::string::npos) {
        size_t gt = html.find('>', pos);
        if (gt == std::string::npos) {
            break;
        }
        size_t end = html.find("</script>", gt);
        if (end == std::string::npos) {
            break;
        }
        const std::string attrs = lower_copy(html.substr(pos, gt - pos));
        const bool skip = attrs.find("src=") != std::string::npos ||
                          attrs.find("importmap") != std::string::npos ||
                          attrs.find("application/") != std::string::npos ||
                          attrs.find("text/template") != std::string::npos;
        if (!skip) {
            out.append(html, gt + 1, end - gt - 1);
            out += "\n;\n";
        }
        pos = end + 9;
    }
    return out;
}

// node --check on the extracted code; empty when it parses or node is missing
std::string syntax_report(const std::string & code) {
    if (code.empty()) {
        return "";
    }
    auto tmp = std::filesystem::temp_directory_path() /
               ("turbo_check_" + std::to_string(GetCurrentProcessId()) + ".mjs");
    {
        std::ofstream f(tmp, std::ios::binary);
        f << code;
    }
    const std::string r = tools::run_command("node --check \"" + tmp.string() + "\"", 20000);
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    if (r.rfind("[exit code 0]", 0) == 0 || r.find("not recognized") != std::string::npos) {
        return "";
    }
    const size_t nl = r.find('\n');
    return "syntax error: " + brief(nl == std::string::npos ? r : r.substr(nl + 1), 400);
}

// short status appended to every write so the model sees file state, not a guess
std::string write_report(const std::string & path) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(std::filesystem::u8path(path), ec);
    std::string r = "total " + std::to_string(ec ? 0 : (long long) sz) + " bytes";
    const std::string lp = lower_copy(path);
    if (ends_with(lp, ".html") || ends_with(lp, ".htm")) {
        const std::string html = slurp(path);
        if (html.find("</html>") == std::string::npos) {
            return r + "; file is INCOMPLETE (no </html> yet), keep appending";
        }
        const std::string err = syntax_report(extract_inline_js(html));
        return err.empty() ? r + "; complete and syntax OK" : r + "; " + err;
    }
    if (ends_with(lp, ".js") || ends_with(lp, ".mjs")) {
        const std::string err = syntax_report(slurp(path));
        return err.empty() ? r + "; syntax OK" : r + "; " + err;
    }
    return r;
}

// nlohmann's value() throws when the key exists but holds a different type
// (e.g. content:null); these helpers never throw
std::string get_str(const nlohmann::json & j, const char * key, const std::string & dflt = "") {
    auto it = j.find(key);
    if (it != j.end() && it->is_string()) {
        return it->get_ref<const std::string &>();
    }
    return dflt;
}

int64_t get_num(const nlohmann::json & j, const char * key, int64_t dflt = 0) {
    auto it = j.find(key);
    if (it != j.end() && it->is_number()) {
        return (int64_t) it->get<double>();
    }
    return dflt;
}

bool get_bool(const nlohmann::json & j, const char * key, bool dflt = false) {
    auto it = j.find(key);
    if (it != j.end() && it->is_boolean()) {
        return it->get<bool>();
    }
    return dflt;
}

bool valid_skill_name(const std::string & name) {
    if (name.empty()) {
        return false;
    }
    for (unsigned char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

std::string available_skills(const std::string & root) {
    std::string files = tools::find_files(root, "SKILL.md", 50);
    std::string out;
    size_t start = 0;
    while (start < files.size()) {
        size_t end = files.find('\n', start);
        if (end == std::string::npos) {
            end = files.size();
        }
        std::string line = files.substr(start, end - start);
        size_t marker = line.rfind("\\SKILL.md");
        if (marker == std::string::npos) {
            marker = line.rfind("/SKILL.md");
        }
        if (marker != std::string::npos) {
            size_t sep = line.find_last_of("\\/", marker - 1);
            if (sep != std::string::npos && marker > sep + 1) {
                std::string name = line.substr(sep + 1, marker - sep - 1);
                if (valid_skill_name(name)) {
                    out += "- " + name + "\n";
                }
            }
        }
        start = end + 1;
    }
    return out;
}

nlohmann::json build_anthropic_tools(const std::set<std::string> & allowed) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto & tool : build_tools_schema(allowed)) {
        const auto & fn = tool["function"];
        out.push_back({
            {"name", fn["name"]},
            {"description", fn["description"]},
            {"input_schema", fn["parameters"]},
        });
    }
    return out;
}

nlohmann::json build_anthropic_messages(const std::vector<nlohmann::json> & history,
                                       std::string & system) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto & msg : history) {
        std::string role = get_str(msg, "role");
        if (role == "system") {
            std::string summary = get_str(msg, "content");
            if (!summary.empty()) {
                system += "\n\n" + summary;
            }
            continue;
        }
        if (role == "tool") {
            nlohmann::json block = {
                {"type", "tool_result"},
                {"tool_use_id", get_str(msg, "tool_call_id")},
                {"content", get_str(msg, "content")},
            };
            if (!out.empty() && out.back().value("role", "") == "user" && out.back()["content"].is_array()) {
                out.back()["content"].push_back(std::move(block));
            } else {
                out.push_back({{"role", "user"}, {"content", nlohmann::json::array({block})}});
            }
            continue;
        }
        if (role == "assistant" && msg.contains("tool_calls") && msg["tool_calls"].is_array()) {
            nlohmann::json blocks = nlohmann::json::array();
            std::string text = get_str(msg, "content");
            if (!text.empty()) {
                blocks.push_back({{"type", "text"}, {"text", text}});
            }
            for (const auto & call : msg["tool_calls"]) {
                const auto & fn = call.contains("function") && call["function"].is_object()
                    ? call["function"] : nlohmann::json::object();
                std::string args = get_str(fn, "arguments", "{}");
                nlohmann::json input = nlohmann::json::parse(args, nullptr, false);
                if (!input.is_object()) {
                    input = nlohmann::json::object();
                }
                blocks.push_back({
                    {"type", "tool_use"},
                    {"id", get_str(call, "id")},
                    {"name", get_str(fn, "name")},
                    {"input", std::move(input)},
                });
            }
            out.push_back({{"role", "assistant"}, {"content", std::move(blocks)}});
            continue;
        }
        if ((role == "user" || role == "assistant") &&
            msg.contains("content") && msg["content"].is_array()) {
            nlohmann::json blocks = nlohmann::json::array();
            for (const auto & item : msg["content"]) {
                const std::string type = get_str(item, "type");
                if (type == "text") {
                    blocks.push_back({{"type", "text"}, {"text", get_str(item, "text")}});
                } else if (type == "image_url" && item.contains("image_url") &&
                           item["image_url"].is_object()) {
                    const std::string url = get_str(item["image_url"], "url");
                    const size_t comma = url.find(',');
                    const size_t semi = url.find(';');
                    if (url.rfind("data:", 0) == 0 && comma != std::string::npos &&
                        semi != std::string::npos && semi < comma) {
                        const std::string mime = url.substr(5, semi - 5);
                        const std::string data = url.substr(comma + 1);
                        blocks.push_back({
                            {"type", "image"},
                            {"source", {{"type", "base64"}, {"media_type", mime},
                                        {"data", data}}},
                        });
                    }
                } else {
                    blocks.push_back(item);
                }
            }
            if (role == "user" && !out.empty() && out.back().value("role", "") == "user" &&
                out.back()["content"].is_array()) {
                for (auto & block : blocks) {
                    out.back()["content"].push_back(std::move(block));
                }
            } else {
                out.push_back({{"role", role}, {"content", std::move(blocks)}});
            }
            continue;
        }
        if (role == "user" || role == "assistant") {
            std::string content = get_str(msg, "content");
            out.push_back({{"role", role}, {"content", content}});
        }
    }
    return out;
}

std::string trim_copy(const std::string & s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
        ++b;
    }
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

bool is_trivial_prompt(const std::string & text) {
    const std::string s = lower_copy(trim_copy(text));
    if (s.empty() || s.size() > 32) {
        return false;
    }
    static const char * exact[] = {
        "你好", "您好", "hi", "hello", "hey", "嗨", "在吗", "谢谢", "thanks",
        "thank you", "你是谁", "你叫什么", "介绍一下你自己", "ok", "好的",
        "早上好", "晚上好", "hello!", "hi!", "你好!", "你好。",
    };
    for (const char * w : exact) {
        if (s == w) {
            return true;
        }
    }
    // Short greetings with punctuation; longer mixed requests still go
    // through the formal task loop.
    if (s.rfind("你好", 0) == 0 && s.size() <= 18) {
        return true;
    }
    return false;
}

int msg_tokens(const nlohmann::json & m) {
    int tokens = 4;
    if (m.contains("content")) {
        if (m["content"].is_string()) {
            tokens += (int) (m["content"].get_ref<const std::string &>().size() / 3);
        } else if (m["content"].is_array()) {
            for (const auto & item : m["content"]) {
                const std::string type = get_str(item, "type");
                if (type == "text") {
                    tokens += (int) (get_str(item, "text").size() / 3);
                } else if (type == "image_url") {
                    tokens += 1024; // rough vision-token budget, not base64 bytes
                } else {
                    tokens += (int) (item.dump().size() / 3);
                }
            }
        } else if (!m["content"].is_null()) {
            tokens += (int) (m["content"].dump().size() / 3);
        }
    }
    if (m.contains("tool_calls")) {
        tokens += (int) (m["tool_calls"].dump().size() / 3);
    }
    return tokens;
}

} // namespace

std::string tool_call_summary(const nlohmann::json & msg) {
    if (!msg.contains("tool_calls") || !msg["tool_calls"].is_array()) {
        return "";
    }
    std::string out;
    for (const auto & tc : msg["tool_calls"]) {
        std::string name = get_str(tc.contains("function") ? tc["function"] : nlohmann::json::object(), "name", "?");
        std::string args = get_str(tc.contains("function") ? tc["function"] : nlohmann::json::object(), "arguments");
        out += name + "(" + brief(args, 80) + ") ";
    }
    return out;
}

namespace {

std::string read_text(const std::filesystem::path & path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

} // namespace

std::string base_system_prompt() {
    return std::string("你是 Turbo-Agent,运行在用户本地 Windows 机器上的编程与任务代理,"
                       "后端为本地 llama-server。\n当前工作目录: ") +
           tools::cwd + SYS_PROMPT_RULES;
}

Agent::Agent(AgentConfig c)
    : cfg(std::move(c)),
      ctx_(cfg.sessions_dir),
      history(ctx_.history()),
      todos(ctx_.todos()) {
    api_ = std::make_unique<ApiClient>(cfg.host, cfg.port, cfg.protocol);
    default_observer_ = std::make_unique<PlainObserver>();
    observer = default_observer_.get();
    sys_prompt = base_system_prompt();
    // the model cannot see the loop counter, so state the budget up front
    sys_prompt += "\n\nBudget: you have at most " + std::to_string(cfg.max_iters) +
        " tool calls for this task. Inspect briefly, produce the deliverable early, "
        "then verify. Do not spend calls on work the task did not ask for.";
    // a materialized harness tree takes precedence over the legacy single-file
    // memory; it carries working agreements, guardrails, memory, tool guidance
    // and skills adopted from prior task evidence
    if (!h2::apply_project_harness(cfg, sys_prompt)) {
        std::string skills = available_skills(cfg.skills_dir);
        if (!skills.empty()) {
            sys_prompt += "\nAvailable on-demand skills (load a matching one before acting):\n" + skills;
        }
        const std::string harness = read_text(std::filesystem::current_path() / ".turbo-agent" / "HARNESS.md");
        if (!harness.empty() && harness.size() <= 16000) {
            sys_prompt += "\n\nProject harness learned from prior task evidence:\n" + harness;
        }
    }
    // Load conventional project instruction files automatically. This is the
    // same idea as CLAUDE.md/AGENTS.md in other harnesses, but the file stays
    // optional and the size is capped so it cannot blow up the first prompt.
    for (const char * name : {"AGENTS.md", "CLAUDE.md",
                              ".turbo-agent/AGENTS.md", ".turbo-agent/CLAUDE.md"}) {
        const std::string text = read_text(std::filesystem::current_path() / name);
        if (text.empty() || text.size() > 16000) {
            continue;
        }
        if (sys_prompt.find(text) != std::string::npos) {
            continue;
        }
        sys_prompt += "\n\nProject instructions (" + std::string(name) + "):\n" + text;
    }
    if (!cfg.quiet) {
        const std::string root = tools::git_root(tools::cwd);
        if (!root.empty()) {
            const std::string branch = tools::git_branch(tools::cwd);
            sys_prompt += "\n\nGit repository: " + root;
            if (!branch.empty()) {
                sys_prompt += " (branch " + branch + ")";
            }
            sys_prompt += ". Use the git tool for status/diff/log; commit only when asked.";
        }
    }
}

Agent::~Agent() {
    persist_session();
}

void Agent::clear() {
    ctx_.reset();
    pending_images_.clear();
    fast_first_used_ = false;
    fast_stop_.store(false);
    prompt_tokens_measured = -1;
    completion_tokens_measured = -1;
    std::lock_guard<std::mutex> lock(fast_text_mu_);
    fast_text_.clear();
}

std::string Agent::todo_render() const {
    if (!todos.is_array() || todos.empty()) {
        return "";
    }
    std::string out;
    for (const auto & t : todos) {
        std::string st = t.value("status", "pending");
        const char * mark = "[ ]";
        if (st == "done") {
            mark = "[x]";
        } else if (st == "in_progress") {
            mark = "[~]";
        }
        out += std::string(mark) + " " + t.value("content", "") + "\n";
    }
    return out;
}

bool Agent::save(const std::string & path, std::string & err) const {
    return ctx_.save_as(path, sys_prompt, err);
}

bool Agent::load(const std::string & path, std::string & err) {
    if (!ctx_.load_file(path, err)) {
        return false;
    }
    pending_images_.clear();
    fast_first_used_ = false;
    fast_stop_.store(false);
    prompt_tokens_measured = -1;
    completion_tokens_measured = -1;
    return true;
}

void Agent::persist_session() {
    // Empty conversations are not worth a file; this also prevents a new
    // client instance from creating clutter before the first task.
    if (!ctx_.empty()) {
        std::string err;
        ctx_.save(sys_prompt, err);
    }
}

void Agent::new_session(const std::string & title, std::string & err) {
    if (!ctx_.begin_session(title, sys_prompt, err)) {
        return;
    }
    pending_images_.clear();
    fast_first_used_ = false;
    fast_stop_.store(false);
    prompt_tokens_measured = -1;
    completion_tokens_measured = -1;
    std::lock_guard<std::mutex> lock(fast_text_mu_);
    fast_text_.clear();
}

bool Agent::resume_session(const std::string & selector, std::string & err) {
    // Resolve the target before saving the current session: saving updates
    // its updated timestamp and could otherwise change a numeric selector.
    std::string target;
    if (!ctx_.resolve(selector, target, err)) {
        return false;
    }
    if (!ctx_.empty()) {
        std::string save_err;
        if (!ctx_.save(sys_prompt, save_err)) {
            err = "cannot save current session: " + save_err;
            return false;
        }
    }
    if (!ctx_.load_file(target, err)) {
        return false;
    }
    pending_images_.clear();
    fast_first_used_ = false;
    fast_stop_.store(false);
    prompt_tokens_measured = -1;
    completion_tokens_measured = -1;
    std::lock_guard<std::mutex> lock(fast_text_mu_);
    fast_text_.clear();
    return true;
}

std::string Agent::session_list_text(std::string & err) const {
    const auto list = ctx_.list(err);
    if (!err.empty()) {
        return "cannot list sessions: " + err;
    }
    if (list.empty()) {
        return "no saved sessions yet (sessions are saved after the first task)";
    }
    std::ostringstream out;
    out << "saved sessions (" << ctx_.session_dir() << "):\n";
    const size_t limit = std::min<size_t>(list.size(), 20);
    for (size_t i = 0; i < limit; ++i) {
        const auto & x = list[i];
        std::string when = x.updated;
        if (when.size() > 19) {
            when.resize(19);
        }
        if (when.size() > 10 && when[10] == 'T') {
            when[10] = ' ';
        }
        out << "[" << (i + 1) << "] " << (when.empty() ? "--" : when)
            << " · " << x.messages << " msgs · ~" << x.tokens << " tok · "
            << x.title;
        if (x.id == ctx_.current().id) {
            out << "  [当前]";
        }
        out << "\n";
    }
    if (list.size() > limit) {
        out << "... " << (list.size() - limit) << " more\n";
    }
    out << "使用 /resume <序号|ID|标题片段> 继续；/new [标题] 新建";
    return out.str();
}

int Agent::estimate_tokens() const {
    std::string extra = sys_prompt;
    const std::string td = todo_render();
    if (!td.empty()) {
        extra += "\nCurrent task plan:\n" + td;
    }
    int t = ctx_.estimate_tokens(extra);
    // the server-reported size is exact; history only grows between calls,
    // so the byte estimate still covers messages added since the last request
    if (prompt_tokens_measured > t) {
        t = prompt_tokens_measured;
    }
    return t;
}

int Agent::active_context_tokens() const {
    std::string extra = sys_prompt;
    const std::string td = todo_render();
    if (!td.empty()) {
        extra += "\nCurrent task plan:\n" + td;
    }
    return ctx_.view(extra, cfg.token_budget).tokens;
}

std::string Agent::context_summary() const {
    std::string extra = sys_prompt;
    const std::string td = todo_render();
    if (!td.empty()) {
        extra += "\nCurrent task plan:\n" + td;
    }
    const context::ContextView v = ctx_.view(extra, cfg.token_budget);
    std::ostringstream out;
    out << "raw ~" << estimate_tokens() << " tok / " << history.size() << " msgs"
        << " · view ~" << v.tokens << " tok / " << v.messages.size() << " msgs"
        << " · compressions " << ctx_.compressions().size();
    if (v.compressed) {
        out << " [compressed]";
    } else {
        out << " [raw]";
    }
    return out.str();
}

std::string Agent::compression_list_text() const {
    std::ostringstream out;
    out << "raw: " << history.size() << " messages · ~" << estimate_tokens()
        << " tokens · derived contexts: " << ctx_.compressions().size() << "\n";
    const auto & list = ctx_.compressions();
    for (size_t i = 0; i < list.size(); ++i) {
        const auto & c = list[i];
        std::string when = c.created;
        if (when.size() > 19) when.resize(19);
        if (when.size() > 10 && when[10] == 'T') when[10] = ' ';
        out << "[" << (i + 1) << "] " << c.id
            << " · method=" << (c.method.empty() ? context::compression_kind_name(c.kind) : c.method)
            << " · max=" << c.max_tokens
            << " tok · source_end=" << c.source_end
            << " · " << c.tokens << " tok / " << c.history.size() << " msgs";
        if (!when.empty()) out << " · " << when;
        out << "\n";
    }
    if (list.empty()) {
        out << "（暂无压缩上下文；/compact 可创建；原始历史始终保留）";
    }
    return out.str();
}

nlohmann::json Agent::chat(bool with_tools, std::string & err, bool quiet, bool raw_only) {
    nlohmann::json msgs = nlohmann::json::array();
    std::string sys = sys_prompt;
    std::string td = todo_render();
    if (!td.empty()) {
        sys += "\nCurrent task plan:\n" + td;
    }
    std::set<std::string> allowed_tools;
    {
        std::lock_guard<std::mutex> lock(tools_mu_);
        allowed_tools = active_tools_;
    }
    // Select the model-visible context: raw history when it fits, otherwise
    // the newest saved compression plus messages appended after it. The raw
    // history is always retained for /resume and future re-compression.
    context::ContextView view;
    if (raw_only) {
        view.messages = history;
        view.tokens = estimate_tokens();
        view.fitted = true;
    } else {
        view = ctx_.view(sys, cfg.token_budget);
    }
    nlohmann::json payload;
    if (cfg.protocol == "anthropic") {
        payload = {
            {"model", cfg.model},
            {"stream", true},
            {"system", sys},
            {"messages", build_anthropic_messages(view.messages, sys)},
            {"temperature", cfg.temperature},
            {"max_tokens", cfg.max_tokens},
        };
        payload["system"] = sys;
        if (with_tools) {
            payload["tools"] = build_anthropic_tools(allowed_tools);
        }
    } else {
        payload = {
            {"model", cfg.model},
            {"stream", true},
            {"stream_options", {{"include_usage", true}}},
            {"temperature", cfg.temperature},
            {"max_tokens", cfg.max_tokens},
            {"cache_prompt", true},
        };
        msgs.push_back(nlohmann::json{{"role", "system"}, {"content", sys}});
        for (const auto & m : view.messages) {
            msgs.push_back(m);
        }
        payload["messages"] = msgs;
        if (with_tools) {
            payload["tools"] = build_tools_schema(allowed_tools);
        }
    }
    // never ask for more tokens than the slot context can hold, otherwise the
    // server truncates mid tool call and the JSON arguments become invalid
    if (cfg.n_ctx > 0) {
        int prompt_est = (int) (sys.size() / 3) + 16;
        for (const auto & m : view.messages) {
            prompt_est += msg_tokens(m);
        }
        int avail = cfg.n_ctx - prompt_est - 256;
        if (avail < 256) {
            avail = 256;
        }
        if (cfg.max_tokens > avail) {
            payload["max_tokens"] = avail;
        }
    }
    // per-request thinking effort (llama-server maps this to the template kwarg;
    // "off"/"none" disables reasoning for this request)
    if (!cfg.reasoning_effort.empty()) {
        if (cfg.protocol == "anthropic") {
            payload["output_config"] = {{"effort", cfg.reasoning_effort}};
        } else {
            payload["reasoning_effort"] = cfg.reasoning_effort;
        }
    }
    // replace invalid UTF-8 instead of throwing (tool output may be legacy-encoded)
    std::string body = payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);

    if (cancel_flag_.load() || fast_stop_.load()) {
        err = cancel_flag_.load() ? "cancelled" : "fast-final";
        return nlohmann::json();
    }

    std::string content;
    std::string reasoning;
    bool first_token_emitted = false;
    const bool show = !quiet && !cfg.quiet;
    prompt_tokens_measured = -1;
    completion_tokens_measured = -1;
    std::vector<nlohmann::json> tcs;
    std::map<int, int> anthropic_tool_indexes;
    std::string finish_reason;
    std::string sse_buf;
    std::string err_body;

    long status = api_->messages(body,
        [&](const char * d, size_t n) {
            if (cancel_flag_.load() || fast_stop_.load()) {
                err = cancel_flag_.load() ? "cancelled" : "fast-final";
                return false;
            }
            sse_buf.append(d, n);
            size_t pos;
            while ((pos = sse_buf.find('\n')) != std::string::npos) {
                std::string line = sse_buf.substr(0, pos);
                sse_buf.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.rfind("data:", 0) != 0) {
                    continue;
                }
                size_t b = 5;
                while (b < line.size() && line[b] == ' ') {
                    ++b;
                }
                std::string data = line.substr(b);
                if (show && cfg.verbose) {
                    observer->on_notice(NoticeLevel::Debug, "[sse] " + brief(data, 200));
                }
                if (data == "[DONE]") {
                    continue;
                }
                nlohmann::json obj = nlohmann::json::parse(data, nullptr, false);
                if (obj.is_discarded()) {
                    continue;
                }
                // the usage chunk arrives with an empty choices array
                if (obj.contains("usage") && obj["usage"].is_object()) {
                    int64_t pt = get_num(obj["usage"], "prompt_tokens", -1);
                    if (pt >= 0) {
                        prompt_tokens_measured = (int) pt;
                    }
                    int64_t ct = get_num(obj["usage"], "completion_tokens", -1);
                    if (ct >= 0) {
                        completion_tokens_measured = (int) ct;
                    }
                }
                if (cfg.protocol == "anthropic") {
                    std::string type = get_str(obj, "type");
                    if (type == "message_start" && obj.contains("message") && obj["message"].is_object()) {
                        int64_t pt = get_num(obj["message"].value("usage", nlohmann::json::object()), "input_tokens", -1);
                        if (pt >= 0) {
                            prompt_tokens_measured = (int) pt;
                        }
                    } else if (type == "content_block_start" && obj.contains("content_block") && obj["content_block"].is_object()) {
                        const auto & block = obj["content_block"];
                        int block_index = (int) get_num(obj, "index", -1);
                        if (get_str(block, "type") == "tool_use" && block_index >= 0 && block_index <= 64) {
                            int tool_index = (int) tcs.size();
                            tcs.push_back({{"id", get_str(block, "id")}, {"function", {{"name", get_str(block, "name")}, {"arguments", ""}}}});
                            anthropic_tool_indexes[block_index] = tool_index;
                        }
                    } else if (type == "content_block_delta" && obj.contains("delta") && obj["delta"].is_object()) {
                        const auto & delta = obj["delta"];
                        std::string delta_type = get_str(delta, "type");
                        std::string text;
                        if (delta_type == "text_delta") {
                            text = get_str(delta, "text");
                            content += text;
                        } else if (delta_type == "thinking_delta") {
                            text = get_str(delta, "thinking");
                            reasoning += text;
                        } else if (delta_type == "input_json_delta") {
                            int block_index = (int) get_num(obj, "index", -1);
                            auto it = anthropic_tool_indexes.find(block_index);
                            if (it != anthropic_tool_indexes.end()) {
                                tcs[it->second]["function"]["arguments"] =
                                    get_str(tcs[it->second]["function"], "arguments") + get_str(delta, "partial_json");
                            }
                        }
                        if (show && !text.empty()) {
                            if (!first_token_emitted) {
                                first_token_emitted = true;
                                observer->on_first_token();
                            }
                            if (delta_type == "thinking_delta") {
                                observer->on_reasoning_delta(text);
                            } else if (delta_type == "text_delta") {
                                observer->on_content_delta(text);
                            }
                        }
                    } else if (type == "message_delta" && obj.contains("delta") && obj["delta"].is_object()) {
                        std::string stop = get_str(obj["delta"], "stop_reason");
                        if (stop == "max_tokens") {
                            finish_reason = "length";
                        } else if (stop == "tool_use") {
                            finish_reason = "tool_calls";
                        } else {
                            finish_reason = "stop";
                        }
                        if (obj.contains("usage") && obj["usage"].is_object()) {
                            int64_t ot = get_num(obj["usage"], "output_tokens", -1);
                            if (ot >= 0) {
                                completion_tokens_measured = (int) ot;
                            }
                        }
                    }
                    continue;
                }
                if (!obj.contains("choices") || !obj["choices"].is_array() || obj["choices"].empty()) {
                    continue;
                }
                const nlohmann::json & ch = obj["choices"][0];
                if (ch.contains("finish_reason") && ch["finish_reason"].is_string()) {
                    finish_reason = ch["finish_reason"].get<std::string>();
                }
                if (!ch.contains("delta") || !ch["delta"].is_object()) {
                    continue;
                }
                const nlohmann::json & delta = ch["delta"];
                if (delta.contains("content") && delta["content"].is_string()) {
                    const std::string & s = delta["content"].get_ref<const std::string &>();
                    if (!s.empty()) {
                        content += s;
                        if (show) {
                            if (!first_token_emitted) {
                                first_token_emitted = true;
                                observer->on_first_token();
                            }
                            observer->on_content_delta(s);
                        }
                    }
                }
                // thinking models emit thoughts separately; show dimmed, keep out of content
                if (delta.contains("reasoning_content") && delta["reasoning_content"].is_string()) {
                    const std::string & s = delta["reasoning_content"].get_ref<const std::string &>();
                    if (!s.empty()) {
                        reasoning += s;
                        if (show) {
                            if (!first_token_emitted) {
                                first_token_emitted = true;
                                observer->on_first_token();
                            }
                            observer->on_reasoning_delta(s);
                        }
                    }
                }
                if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                    for (const auto & tc : delta["tool_calls"]) {
                        int idx = 0;
                        if (tc.contains("index") && tc["index"].is_number_integer()) {
                            idx = tc["index"].get<int>();
                        }
                        if (idx < 0 || idx > 64) {
                            continue;
                        }
                        if ((int) tcs.size() <= idx) {
                            tcs.resize(idx + 1);
                        }
                        if (tcs[idx].is_null()) {
                            tcs[idx] = {{"id", ""}, {"function", {{"name", ""}, {"arguments", ""}}}};
                        }
                        if (tc.contains("id") && tc["id"].is_string()) {
                            tcs[idx]["id"] = tc["id"];
                        }
                        if (tc.contains("function") && tc["function"].is_object()) {
                            if (tc["function"].contains("name") && tc["function"]["name"].is_string()) {
                                tcs[idx]["function"]["name"] =
                                    tcs[idx]["function"]["name"].get<std::string>() + tc["function"]["name"].get<std::string>();
                            }
                            if (tc["function"].contains("arguments") && tc["function"]["arguments"].is_string()) {
                                tcs[idx]["function"]["arguments"] =
                                    tcs[idx]["function"]["arguments"].get<std::string>() + tc["function"]["arguments"].get<std::string>();
                            }
                        }
                    }
                }
            }
            return true;
        }, err, err_body);

    if (cancel_flag_.load() || fast_stop_.load()) {
        err = cancel_flag_.load() ? "cancelled" : "fast-final";
        if (show) {
            observer->on_chat_end(err, prompt_tokens_measured, completion_tokens_measured);
        }
        return nlohmann::json();
    }
    if (status == 0) {
        err = err.empty() ? "network error" : err;
        if (show) {
            observer->on_chat_end("error", prompt_tokens_measured, completion_tokens_measured);
        }
        return nlohmann::json();
    }
    if (status != 200) {
        err = "HTTP " + std::to_string(status) + ": " + brief(err_body, 400);
        if (show) {
            observer->on_chat_end("error", prompt_tokens_measured, completion_tokens_measured);
        }
        return nlohmann::json();
    }

    nlohmann::json msg = {{"role", "assistant"}};
    if (!tcs.empty()) {
        nlohmann::json arr = nlohmann::json::array();
        for (auto & tc : tcs) {
            if (tc.is_null()) {
                continue;
            }
            std::string id = get_str(tc, "id");
            if (id.empty()) {
                id = "call_" + std::to_string(&tc - tcs.data());
            }
            arr.push_back({
                {"id", id},
                {"type", "function"},
                {"function", tc["function"]},
            });
        }
        msg["tool_calls"] = arr;
    }
    // content must be null (not "") when tool calls are present, some
    // chat templates reject an empty string there
    if (!content.empty()) {
        msg["content"] = content;
    } else if (tcs.empty()) {
        if (!reasoning.empty()) {
            msg["content"] = reasoning; // only thoughts were emitted, surface them
        } else {
            msg["content"] = nullptr;
        }
    } else {
        msg["content"] = nullptr;
    }
    last_finish_reason = finish_reason;
    if (show) {
        if (finish_reason == "length") {
            observer->on_notice(NoticeLevel::Warn, "[warning] hit max_tokens, output truncated");
        }
        observer->on_chat_end(finish_reason, prompt_tokens_measured, completion_tokens_measured);
    }
    return msg;
}

std::string Agent::execute_tool(const std::string & name, const nlohmann::json & args) {
    std::string err;
    std::string r;
    std::string path = get_str(args, "path");
    if (name == "read_file") {
        r = tools::read_file(path, (int) get_num(args, "offset"), (int) get_num(args, "limit"), err);
    } else if (name == "write_file" || name == "append_file") {
        std::string content = get_str(args, "content");
        const bool ok = name == "write_file" ? tools::write_file(path, content, err)
                                             : tools::append_file(path, content, err);
        if (ok) {
            r = (name == "write_file" ? "wrote " : "appended ") + std::to_string(content.size()) +
                " bytes to " + path + "; " + write_report(path);
        }
    } else if (name == "edit_file") {
        r = tools::edit_file(path, get_str(args, "old_text"), get_str(args, "new_text"),
                             get_bool(args, "replace_all"), err);
        if (err.empty()) {
            r += "; " + write_report(path);
        }
    } else if (name == "list_dir") {
        r = tools::list_dir(path);
    } else if (name == "find_files") {
        int maxr = (int) get_num(args, "max_results", 50);
        r = tools::find_files(path, get_str(args, "pattern"), maxr > 0 ? maxr : 50);
    } else if (name == "search_text") {
        int maxr = (int) get_num(args, "max_results", 50);
        r = tools::search_text(path, get_str(args, "pattern"), maxr > 0 ? maxr : 50);
    } else if (name == "run_command") {
        int t = (int) get_num(args, "timeout_sec", cfg.cmd_timeout_s);
        r = tools::run_command(get_str(args, "command"), (t > 0 ? t : cfg.cmd_timeout_s) * 1000);
    } else if (name == "web_fetch") {
        r = tools::web_fetch(get_str(args, "url"));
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
        r = tools::git_run(get_str(args, "action"), get_str(args, "path"),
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
            r = tools::read_file(cfg.skills_dir + "/" + skill + "/SKILL.md", 1, 400, err);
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

void Agent::compact() {
    std::string extra = sys_prompt;
    const std::string td = todo_render();
    if (!td.empty()) {
        extra += "\nCurrent task plan:\n" + td;
    }
    // A non-forced compaction is unnecessary when raw or an existing derived
    // view already fits the budget.
    if (cfg.token_budget > 0) {
        const context::ContextView current = ctx_.view(extra, cfg.token_budget);
        if (current.fitted) {
            return;
        }
    }
    const context::CompactionPlan plan =
        ctx_.plan_compaction(cfg.token_budget, cfg.keep_recent, extra);
    if (!plan.valid) {
        return;
    }
    const bool show = !cfg.quiet;
    if (show) {
        observer->on_notice(NoticeLevel::Info,
            "[context] raw ~" + std::to_string(plan.before_tokens) +
            " tokens > budget " + std::to_string(cfg.token_budget) +
            ", creating a compressed context (raw retained)...");
    }

    // One-shot summary completion with a temporary message list. The raw
    // history is restored immediately and never replaced by the summary.
    const std::vector<nlohmann::json> old = history;
    const std::string compact_tpl = prompts::load(
        "compact.md",
        "请把下面的代理会话历史压缩成一份简明摘要(<=400字):保留任务目标、已做改动、文件路径、命令结果要点、未完成事项。\n\n{{TRANSCRIPT}}");
    history.clear();
    history.push_back({
        {"role", "user"},
        {"content", prompts::fill(compact_tpl, "TRANSCRIPT", plan.transcript)},
    });

    std::string err;
    nlohmann::json sum = chat(false, err, true, true);
    const std::string summary = sum.is_discarded() ? "" : get_str(sum, "content");
    history = old;
    if (summary.empty() && show) {
        observer->on_notice(NoticeLevel::Warn,
            "[context] summarize failed (" + err + "), keeping only the recent tail in the derived view");
    }
    const int compression_limit = cfg.token_budget > 0
                                      ? cfg.token_budget
                                      : std::max(1024, cfg.max_tokens);
    ctx_.apply_compaction(plan, summary, compression_limit);
    // The old prompt measurement belongs to the pre-compression request.
    prompt_tokens_measured = -1;
    completion_tokens_measured = -1;
    if (show) {
        const int view_budget = cfg.token_budget > 0
                                    ? compression_limit
                                    : std::max(1, plan.before_tokens - 1);
        const context::ContextView v = ctx_.view(extra, view_budget);
        observer->on_notice(NoticeLevel::Info,
            "[context] derived context added: raw " +
            std::to_string(history.size()) + " messages (~" +
            std::to_string(estimate_tokens()) + " tok) -> view " +
            std::to_string(v.messages.size()) + " messages (~" +
            std::to_string(v.tokens) + " tok, raw kept)");
    }
    persist_session();
}

void Agent::cancel() {
    cancel_flag_.store(true);
}

std::string Agent::power_mode() const {
    if (cfg.n_ctx > 0 && cfg.n_ctx <= 65536) {
        return "fast";
    }
    if (cfg.caps.total_slots >= 2) {
        return "redblue";
    }
    return "daily";
}

bool Agent::vision_enabled() const {
    return cfg.caps.vision;
}

bool Agent::refresh_caps(std::string & err) {
    err.clear();
    const ServerCaps caps = api_->get_caps();
    if (caps.n_ctx <= 0) {
        err = "server did not report n_ctx";
        return false;
    }
    cfg.caps = caps;
    cfg.n_ctx = caps.n_ctx;
    const int quarter = std::max(1024, caps.n_ctx / 4);
    if (cfg.max_tokens <= 0 || cfg.max_tokens > quarter) {
        cfg.max_tokens = quarter;
    }
    const int budget = caps.n_ctx - cfg.max_tokens - 1024;
    cfg.token_budget = budget > quarter ? budget : quarter;
    return true;
}

bool Agent::undo_last(std::string & message) {
    int restored = 0;
    int removed = 0;
    std::string err;
    if (!tools::restore_last_checkpoint(tools::cwd, restored, removed, err)) {
        message = "undo: " + err;
        return false;
    }
    message = "undo: restored " + std::to_string(restored) + " file(s), removed " +
              std::to_string(removed) + " newly created file(s)";
    return true;
}

bool Agent::warmup() {
    try {
        ApiClient local(cfg.host, cfg.port, cfg.protocol);
        nlohmann::json payload;
        std::string sys = sys_prompt;
        if (cfg.protocol == "anthropic") {
            payload = {
                {"model", cfg.model},
                {"stream", true},
                {"system", sys},
                {"messages", nlohmann::json::array({
                    {{"role", "user"}, {"content", "warmup"}},
                })},
                {"temperature", 0.0},
                {"max_tokens", 1},
                {"output_config", {{"effort", "off"}}},
            };
            if (cfg.tools_enabled) {
                payload["tools"] = build_anthropic_tools({});
            }
        } else {
            payload = {
                {"model", cfg.model},
                {"stream", true},
                {"stream_options", {{"include_usage", true}}},
                {"temperature", 0.0},
                {"max_tokens", 1},
                {"cache_prompt", true},
                {"reasoning_effort", "off"},
                {"messages", nlohmann::json::array({
                    {{"role", "system"}, {"content", sys}},
                    {{"role", "user"}, {"content", "warmup"}},
                })},
            };
            if (cfg.tools_enabled) {
                payload["tools"] = build_tools_schema({});
            }
        }
        const std::string body = payload.dump(-1, ' ', false,
                                               nlohmann::json::error_handler_t::replace);
        std::string err;
        std::string err_body;
        const long status = local.messages(body,
            [](const char *, size_t) { return true; }, err, err_body);
        return status == 200;
    } catch (...) {
        return false;
    }
}

Agent::FastResult Agent::fast_reply_structured(const std::string & text) {
    FastResult result;
    try {
        const std::string fallback =
            "快速分流器：本机可读文件、执行命令、截图、上网。\n"
            "只输出一行紧凑JSON，不要代码块、解释或工具调用；JSON后立即停止: {\"mode\":\"answer|ack|wait|step\",\"final\":true|false,"
            "\"text\":\"≤40字\"}\n"
            "answer=确定且无需工具; ack=需查询/操作,说明会去做,不要下结论,不要说无法; "
            "wait=复杂请等; step=第一步。\n";
        const std::string sys = prompts::load("fast.md", fallback);
        const std::string host = cfg.fast_host.empty() ? cfg.host : cfg.fast_host;
        const int port = cfg.fast_port > 0 ? cfg.fast_port : cfg.port;
        ApiClient local(host, port, cfg.protocol);
        nlohmann::json payload;
        if (cfg.protocol == "anthropic") {
            payload = {
                {"model", cfg.model},
                {"stream", true},
                {"system", sys},
                {"messages", nlohmann::json::array({
                    {{"role", "user"}, {"content", text}},
                })},
                {"temperature", 0.2},
                {"max_tokens", 128},
                {"output_config", {{"effort", "off"}}},
            };
        } else {
            payload = {
                {"model", cfg.model},
                {"stream", true},
                {"temperature", 0.2},
                {"max_tokens", 160},
                {"cache_prompt", true},
                {"reasoning_effort", "off"},
                // JSON mode keeps the one-line decision parseable and stops
                // the model from appending a tool/code block after the JSON.
                {"response_format", {{"type", "json_object"}}},
                {"stop", nlohmann::json::array({"\n\n", "```"})},
                {"messages", nlohmann::json::array({
                    {{"role", "system"}, {"content", sys}},
                    {{"role", "user"}, {"content", text}},
                })},
            };
        }
        const std::string body = payload.dump(-1, ' ', false,
                                               nlohmann::json::error_handler_t::replace);
        std::string content;
        std::string sse;
        std::string err;
        std::string err_body;
        const long status = local.messages(body, [&](const char * d, size_t n) {
            sse.append(d, n);
            size_t pos;
            while ((pos = sse.find('\n')) != std::string::npos) {
                std::string line = sse.substr(0, pos);
                sse.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.rfind("data:", 0) != 0) {
                    continue;
                }
                size_t b = 5;
                while (b < line.size() && line[b] == ' ') {
                    ++b;
                }
                const std::string data = line.substr(b);
                if (data == "[DONE]") {
                    continue;
                }
                nlohmann::json obj = nlohmann::json::parse(data, nullptr, false);
                if (obj.is_discarded()) {
                    continue;
                }
                if (cfg.protocol == "anthropic") {
                    if (get_str(obj, "type") == "content_block_delta" &&
                        obj.contains("delta") && obj["delta"].is_object() &&
                        get_str(obj["delta"], "type") == "text_delta") {
                        content += get_str(obj["delta"], "text");
                    }
                } else if (obj.contains("choices") && obj["choices"].is_array() &&
                           !obj["choices"].empty() &&
                           obj["choices"][0].contains("delta")) {
                    const auto & delta = obj["choices"][0]["delta"];
                    if (delta.is_object() && delta.contains("content") &&
                        delta["content"].is_string()) {
                        content += delta["content"].get<std::string>();
                    }
                }
            }
            return true;
        }, err, err_body);
        if (status != 200) {
            return result;
        }
        content = trim_copy(content);
        size_t lb = content.find('{');
        size_t rb = content.rfind('}');
        if (lb != std::string::npos && rb != std::string::npos && rb > lb) {
            nlohmann::json j = nlohmann::json::parse(content.substr(lb, rb - lb + 1),
                                                     nullptr, false);
            if (!j.is_discarded() && j.is_object()) {
                result.mode = lower_copy(get_str(j, "mode", "ack"));
                result.text = trim_copy(get_str(j, "text"));
                result.final = get_bool(j, "final", false);
                if (j.contains("capabilities") && j["capabilities"].is_array()) {
                    for (const auto & cap : j["capabilities"]) {
                        if (!cap.is_string()) continue;
                        const std::string id = lower_copy(cap.get<std::string>());
                        if (id == "shell" || id == "files" || id == "web" ||
                            id == "screen" || id == "git" || id == "image" ||
                            id == "todo") {
                            result.capabilities.insert(id);
                        }
                    }
                }
            }
        }
        if (result.text.empty()) {
            // A malformed fast decision must not create a misleading reply;
            // the formal task will still produce the real answer.
            return result;
        }
        for (char & c : result.text) {
            if (c == '\n' || c == '\r' || c == '\t') {
                c = ' ';
            }
        }
        if (result.mode != "answer" && result.mode != "ack" &&
            result.mode != "wait" && result.mode != "step") {
            result.mode = "ack";
        }
        // Guard against a fast model hallucinating a definitive answer for
        // questions that require local inspection/tools.
        const std::string low_text = lower_copy(text);
        const bool needs_tools =
            low_text.find("盘") != std::string::npos ||
            low_text.find("文件") != std::string::npos ||
            low_text.find("目录") != std::string::npos ||
            low_text.find("屏幕") != std::string::npos ||
            low_text.find("截图") != std::string::npos ||
            low_text.find("窗口") != std::string::npos ||
            low_text.find("图片") != std::string::npos ||
            low_text.find("网络") != std::string::npos ||
            low_text.find("链接") != std::string::npos ||
            low_text.find("代码") != std::string::npos ||
            low_text.find("项目") != std::string::npos ||
            low_text.find("运行") != std::string::npos ||
            low_text.find("执行") != std::string::npos ||
            low_text.find("安装") != std::string::npos ||
            low_text.find("修复") != std::string::npos ||
            low_text.find("修改") != std::string::npos ||
            low_text.find("创建") != std::string::npos ||
            low_text.find("删除") != std::string::npos ||
            low_text.find("内存") != std::string::npos ||
            low_text.find("进程") != std::string::npos ||
            low_text.find("系统") != std::string::npos;
        if (needs_tools) {
            result.final = false;
            if (result.mode == "answer") {
                result.mode = "ack";
            }
            bool definitive = false;
            for (char c : result.text) {
                if (c >= '0' && c <= '9') {
                    definitive = true;
                    break;
                }
            }
            if (result.text.find("无法") != std::string::npos ||
                result.text.find("不能") != std::string::npos ||
                result.text.find("抱歉") != std::string::npos ||
                result.text.find("GB") != std::string::npos ||
                result.text.find("MB") != std::string::npos ||
                result.text.find('%') != std::string::npos ||
                definitive) {
                result.text = "我先检查一下相关系统信息，请稍等。";
            }
        }
        if (result.mode != "answer") {
            result.final = false;
        }
        return result;
    } catch (...) {
        return result;
    }
}

bool Agent::attach_image(const std::string & path, std::string & err) {
    if (!cfg.caps.vision) {
        err = "当前服务器/模型未声明视觉输入（/props modalities.vision=false）。"
              "当前 IQ3_XXS 是纯文本模型；换用带 mmproj 的视觉模型后可附加图片。";
        return false;
    }
    if (pending_images_.size() >= 8) {
        err = "最多附加 8 张图片";
        return false;
    }
    image::Attachment img;
    if (!image::load(path, img, err)) {
        return false;
    }
    pending_images_.push_back(std::move(img));
    return true;
}

std::string Agent::budget_wrapup(std::string last_text) {
    if (cancel_flag_.load() || fast_stop_.load()) {
        return last_text;
    }
    if (!cfg.quiet) {
        observer->on_notice(NoticeLevel::Warn,
            "[budget] tool-call budget reached; requesting a final summary");
    }
    history.push_back({{"role", "user"},
        {"content", prompts::load(
            "wrapup.md",
            "You have reached the tool-call budget for this task. Do not call any "
            "more tools. Using the information already gathered, give a concise final "
            "answer: what was done, how it was verified, and what remains.")}});
    std::string err;
    nlohmann::json msg = chat(false, err, true);
    if (msg.is_discarded()) {
        if (!cfg.quiet) {
            observer->on_notice(NoticeLevel::Warn,
                "[budget] final summary failed: " + err);
        }
        return last_text;
    }
    const std::string text = get_str(msg, "content");
    if (!text.empty()) {
        history.push_back(msg);
        return text;
    }
    return last_text;
}

std::string Agent::approval_gate(const std::string & name, const nlohmann::json & args) {
    if (cfg.approval_mode == "yolo") {
        return {};
    }
    policy::Request req = policy::classify(name, args, tools::cwd);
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
            std::filesystem::u8path(tools::cwd) / ".turbo-agent";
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

std::string Agent::run_task(const std::string & user_text) {
    const bool show = !cfg.quiet;
    struct TaskEndGuard {
        AgentObserver * o;
        bool enabled;
        ~TaskEndGuard() {
            if (enabled) {
                o->on_task_end();
            }
        }
    } task_end{observer, show};
    struct CancelGuard {
        ~CancelGuard() {
            tools::set_cancel_flag(nullptr);
            tools::end_checkpoint();
        }
    } cancel_guard;
    struct SessionPersistGuard {
        Agent * a;
        ~SessionPersistGuard() { a->persist_session(); }
    } session_guard{this};

    cancel_flag_.store(false);
    fast_stop_.store(false);
    {
        std::lock_guard<std::mutex> lock(tools_mu_);
        active_tools_.clear();
        fast_caps_.clear();
    }
    tools::set_cancel_flag(&cancel_flag_);
    tool_images_.clear();
    if (!cfg.quiet) {
        std::string cp_err;
        if (!tools::begin_checkpoint(tools::cwd, cp_err) && show && !cp_err.empty()) {
            observer->on_notice(NoticeLevel::Warn,
                "[checkpoint] " + cp_err + "（本任务 /undo 不可用）");
        }
    }
    // Inline image references: @image:path or @image:"path with spaces".
    std::string task_text = user_text;
    size_t marker = 0;
    while ((marker = task_text.find("@image:", marker)) != std::string::npos) {
        size_t begin = marker + 7;
        size_t end = begin;
        std::string image_path;
        if (begin < task_text.size() && (task_text[begin] == '"' || task_text[begin] == '\'')) {
            const char quote = task_text[begin];
            end = task_text.find(quote, begin + 1);
            if (end == std::string::npos) {
                break;
            }
            image_path = task_text.substr(begin + 1, end - begin - 1);
            ++end; // include closing quote
        } else {
            end = task_text.find_first_of(" \t\r\n", begin);
            if (end == std::string::npos) {
                end = task_text.size();
            }
            image_path = task_text.substr(begin, end - begin);
        }
        if (!image_path.empty()) {
            if (!cfg.caps.vision) {
                if (show) {
                    observer->on_notice(NoticeLevel::Warn,
                        "[image] 当前模型不支持视觉输入，忽略 " + image_path);
                }
            } else {
                image::Attachment img;
                std::string image_err;
                if (image::load(image_path, img, image_err)) {
                    pending_images_.push_back(std::move(img));
                } else if (show) {
                    observer->on_notice(NoticeLevel::Warn, "[image] " + image_err);
                }
            }
        }
        task_text.erase(marker, end - marker);
    }
    if (task_text.empty() && !pending_images_.empty()) {
        task_text = "请查看附加的图片。";
    }

    nlohmann::json user_msg = {{"role", "user"}};
    if (!pending_images_.empty() && cfg.caps.vision) {
        nlohmann::json content = nlohmann::json::array();
        content.push_back({{"type", "text"}, {"text", task_text}});
        for (const auto & img : pending_images_) {
            content.push_back({
                {"type", "image_url"},
                {"image_url", {{"url", img.data_url()}}},
            });
        }
        user_msg["content"] = std::move(content);
        pending_images_.clear();
    } else {
        if (!pending_images_.empty()) {
            pending_images_.clear();
            if (show) {
                observer->on_notice(NoticeLevel::Warn,
                    "[image] 当前模型不支持视觉输入，图片已忽略");
            }
        }
        user_msg["content"] = task_text;
    }
    history.push_back(user_msg);
    ctx_.note_user_message(task_text);
    if (show) {
        observer->on_task_start(task_text);
    }

    std::future<FastResult> fast_future;
    if (show && cfg.fast_first_reply && !fast_first_used_) {
        fast_first_used_ = true;
        fast_stop_.store(false);
        {
            std::lock_guard<std::mutex> lock(fast_text_mu_);
            fast_text_.clear();
        }
        // The fast lane gets the CPU first. Starting both requests at once on
        // one CPU makes the formal prefill starve the 200-token fast request;
        // measured 20+ s. Wait briefly for the fast decision, then start the
        // formal task. If the fast reply says the question is complete, the
        // formal request is never sent.
        fast_future = std::async(std::launch::async, [this, task_text]() {
            FastResult fr;
            try {
                fr = fast_reply_structured(task_text);
            } catch (...) {
                return fr;
            }
            if (!fr.text.empty()) {
                std::string display = fr.text;
                if (fr.mode == "ack") {
                    display += "（完整任务继续执行中）";
                } else if (fr.mode == "wait") {
                    display += "（任务较复杂，请耐心等待完整结果）";
                } else if (fr.mode == "step") {
                    display = "第一步：" + display + "（随后继续执行完整任务）";
                }
                if (observer) {
                    observer->on_fast_reply(display);
                }
                {
                    std::lock_guard<std::mutex> lock(tools_mu_);
                    fast_caps_ = fr.capabilities;
                }
                if (fr.final) {
                    std::lock_guard<std::mutex> lock(fast_text_mu_);
                    fast_text_ = fr.text;
                    fast_stop_.store(true);
                }
            }
            return fr;
        });
    }

    std::string last_text;
    int resumes = 0;
    int gates = 0;
    bool completed = false;
    std::string write_gate; // last write left the file incomplete or broken

    if (fast_future.valid()) {
        fast_future.wait_for(std::chrono::milliseconds(cfg.fast_wait_ms));
    }
    {
        std::lock_guard<std::mutex> lock(tools_mu_);
        active_tools_.clear();
        if (fast_future.valid() &&
            fast_future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
            active_tools_ = fast_caps_;
        }
    }
    if (fast_stop_.load()) {
        std::string ft;
        {
            std::lock_guard<std::mutex> lock(fast_text_mu_);
            ft = fast_text_;
        }
        if (!ft.empty()) {
            if (fast_future.valid()) {
                try { (void) fast_future.get(); } catch (...) {}
            }
            history.push_back({{"role", "assistant"}, {"content", ft}});
            return ft;
        }
    }
    for (int it = 0; it < cfg.max_iters; ++it) {
        if (cancel_flag_.load() || fast_stop_.load()) {
            break;
        }
        compact();
        std::string err;
        nlohmann::json msg;
        if (show) {
            observer->on_chat_start(it, estimate_tokens());
        }
        try {
            msg = chat(cfg.tools_enabled, err, cfg.quiet);
        } catch (const std::exception & e) {
            if (show) {
                observer->on_notice(NoticeLevel::Error,
                    "\n[error] unexpected exception in chat: " + std::string(e.what()));
            }
            return last_text;
        }
        if (cancel_flag_.load()) {
            if (show) {
                observer->on_notice(NoticeLevel::Warn, "[cancel] 任务已取消");
            }
            break;
        }
        if (msg.is_discarded()) {
            if (show) {
                observer->on_notice(NoticeLevel::Error,
                    "\n[error] request failed: " + err);
            }
            return last_text;
        }
        history.push_back(msg);
        const std::string text = get_str(msg, "content");
        if (!text.empty()) {
            // keep the last substantive answer even when the loop later
            // exhausts on tool calls alone
            last_text = text;
        }

        if (!msg.contains("tool_calls") || !msg["tool_calls"].is_array() || msg["tool_calls"].empty()) {
            if (last_finish_reason == "length" && resumes < cfg.max_resumes) {
                ++resumes;
                history.push_back({{"role", "user"},
                    {"content", "Your previous message was cut off by the max_tokens limit. "
                                "Continue from the exact point where it stopped and do not "
                                "repeat what you already sent."}});
                continue;
            }
            if (!write_gate.empty() && gates < 2) {
                ++gates;
                history.push_back({{"role", "user"},
                    {"content", "You are not done. " + write_gate +
                                " Fix the file before answering."}});
                continue;
            }
            completed = true;
            break; // final answer
        }
        if (show) {
            observer->on_tool_round_start();
        }
        for (const auto & tc : msg["tool_calls"]) {
            if (cancel_flag_.load() || fast_stop_.load()) {
                break;
            }
            std::string id = get_str(tc, "id", "call");
            nlohmann::json fn_obj = tc.contains("function") && tc["function"].is_object()
                ? tc["function"] : nlohmann::json::object();
            std::string name = get_str(fn_obj, "name");
            std::string argstr = get_str(fn_obj, "arguments");
            if (show) {
                observer->on_tool_call(name, brief(argstr, 160));
            }

            nlohmann::json args = nlohmann::json::parse(argstr, nullptr, false);
            std::string result;
            const bool diff_tool = show && args.is_object() &&
                (name == "write_file" || name == "append_file" || name == "edit_file");
            std::string diff_path;
            std::string diff_before;
            bool diff_before_ok = false;
            if (diff_tool) {
                diff_path = get_str(args, "path");
                if (!diff_path.empty()) {
                    diff_before_ok = tools::read_text_for_diff(
                        diff_path, 2 * 1024 * 1024, diff_before);
                }
            }
            const auto tool_started = std::chrono::steady_clock::now();
            if (args.is_discarded() || !args.is_object()) {
                // feed the parse error back so the model can retry with valid JSON
                result = "ERROR: invalid arguments JSON: " + brief(argstr, 500);
                if (last_finish_reason == "length") {
                    result += "\nThe call was cut off by the max_tokens limit, so the JSON cannot be "
                              "completed. Do NOT repeat the same large call: split it into smaller "
                              "write_file and append_file calls.";
                }
            } else {
                const std::string blocked = approval_gate(name, args);
                if (!blocked.empty()) {
                    result = blocked;
                } else {
                    result = execute_tool(name, args);
                    if (name == "write_file" || name == "append_file" || name == "edit_file") {
                        const bool bad = result.find("INCOMPLETE") != std::string::npos ||
                                         result.find("syntax error") != std::string::npos;
                        write_gate = bad ? result : std::string();
                    }
                }
            }
            const int64_t tool_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - tool_started).count();
            const bool tool_ok = result.rfind("ERROR:", 0) != 0;
            if (diff_tool && tool_ok && !diff_path.empty()) {
                std::string diff_after;
                if (tools::read_text_for_diff(diff_path, 2 * 1024 * 1024, diff_after) ||
                    diff_after.empty()) {
                    if (diff_before != diff_after || !diff_before_ok) {
                        diff::FileDiff fd = diff::make(diff_path, diff_before,
                                                       diff_after, 120);
                        if (!fd.lines.empty()) {
                            observer->on_file_diff(fd);
                        }
                    }
                }
            }
            if (show) {
                observer->on_tool_result(name, result.size(), tool_ms, tool_ok);
                if (name == "todo_write") {
                    observer->on_todos(todo_render());
                }
            }

            history.push_back({
                {"role", "tool"},
                {"tool_call_id", id},
                {"content", result},
            });
        }
        if (!cancel_flag_.load() && !tool_images_.empty()) {
            // Tool result messages cannot carry images in the OpenAI schema.
            // Append one user image message after all tool results in this
            // round; Anthropic conversion merges it with the tool_result block.
            nlohmann::json content = nlohmann::json::array();
            content.push_back({{"type", "text"},
                               {"text", "Screenshot(s) captured for this turn. "
                                        "Temporary png files were deleted after encoding."}});
            for (const auto & img : tool_images_) {
                content.push_back({
                    {"type", "image_url"},
                    {"image_url", {{"url", img.data_url()}}},
                });
            }
            history.push_back({{"role", "user"}, {"content", std::move(content)}});
            tool_images_.clear();
        }
    }
    if (fast_future.valid()) {
        try {
            (void) fast_future.get();
        } catch (...) {
        }
    }
    if (fast_stop_.load() && !completed) {
        std::string ft;
        {
            std::lock_guard<std::mutex> lock(fast_text_mu_);
            ft = fast_text_;
        }
        if (!ft.empty()) {
            history.push_back({{"role", "assistant"}, {"content", ft}});
            return ft;
        }
    }
    if (!completed && !cancel_flag_.load()) {
        last_text = budget_wrapup(last_text);
    }
    if (cancel_flag_.load() && show) {
        observer->on_notice(NoticeLevel::Warn, "[cancel] 任务已取消");
    }
    return last_text;
}

std::string Agent::run_harness2_task(const std::string & user_text) {
    h2::H2Options opt;
    opt.k = cfg.harness_k;
    opt.mode = cfg.h2_mode;
    opt.domain = cfg.h2_domain;
    opt.task_id = cfg.h2_task_id;
    ctx_.note_user_message(user_text);
    try {
        const std::string result = h2::run(*this, user_text, opt);
        persist_session();
        return result;
    } catch (...) {
        persist_session();
        throw;
    }
}

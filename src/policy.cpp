#include "policy.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <vector>

namespace policy {
namespace {

std::wstring u8w(const std::string & s) {
    if (s.empty()) {
        return {};
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w((size_t) n, L'\0');
    if (n > 0) {
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), &w[0], n);
    }
    return w;
}

std::string wu8(const std::wstring & w) {
    if (w.empty()) {
        return {};
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t) n, '\0');
    if (n > 0) {
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), &s[0], n, nullptr, nullptr);
    }
    return s;
}

std::string lower_copy(std::string s) {
    for (char & c : s) {
        c = (char) std::tolower((unsigned char) c);
    }
    return s;
}

std::string trim_copy(const std::string & s) {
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

bool starts_with_ci(const std::string & s, const std::string & prefix) {
    if (s.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower((unsigned char) s[i]) != std::tolower((unsigned char) prefix[i])) {
            return false;
        }
    }
    return true;
}

std::string env_value(const char * name) {
    wchar_t buf[32768];
    const DWORD n = GetEnvironmentVariableW(u8w(name).c_str(), buf, 32768);
    if (n == 0 || n >= 32768) {
        return {};
    }
    return wu8(std::wstring(buf, n));
}

std::string expand_env(const std::string & text) {
    if (text.find('%') == std::string::npos) {
        return text;
    }
    const std::wstring w = u8w(text);
    wchar_t buf[32768];
    const DWORD n = ExpandEnvironmentStringsW(w.c_str(), buf, 32768);
    if (n == 0 || n >= 32768) {
        return text;
    }
    return wu8(std::wstring(buf, n - 1));
}

bool is_absolute_path(const std::string & p) {
    if (p.size() >= 3 && std::isalpha((unsigned char) p[0]) && p[1] == ':' &&
        (p[2] == '\\' || p[2] == '/')) {
        return true;
    }
    return p.size() >= 2 && p[0] == '\\' && p[1] == '\\';
}

std::string canonicalize(const std::string & raw, const std::string & cwd) {
    std::string p = trim_copy(raw);
    if (p.size() >= 2 && ((p.front() == '"' && p.back() == '"') ||
                          (p.front() == '\'' && p.back() == '\''))) {
        p = p.substr(1, p.size() - 2);
    }
    if (p.empty()) {
        return {};
    }
    if (p[0] == '~' && (p.size() == 1 || p[1] == '\\' || p[1] == '/')) {
        p = env_value("USERPROFILE") + p.substr(1);
    }
    p = expand_env(p);
    if (p.find("%CD%") != std::string::npos) {
        // ExpandEnvironmentStrings uses the process cwd; make the policy's
        // workspace explicit for tests and harness2 rollouts.
        size_t pos = 0;
        while ((pos = p.find("%CD%", pos)) != std::string::npos) {
            p.replace(pos, 4, cwd);
            pos += cwd.size();
        }
    }
    if (!is_absolute_path(p)) {
        if (cwd.empty()) {
            return {};
        }
        p = cwd + "\\" + p;
    }
    const std::wstring w = u8w(p);
    wchar_t buf[32768];
    const DWORD n = GetFullPathNameW(w.c_str(), 32768, buf, nullptr);
    if (n == 0 || n >= 32768) {
        return p;
    }
    std::string out = wu8(std::wstring(buf, n));
    while (out.size() > 3 && (out.back() == '\\' || out.back() == '/')) {
        out.pop_back();
    }
    return out;
}

std::string parent_dir(const std::string & path) {
    const size_t p = path.find_last_of("\\/");
    if (p == std::string::npos) {
        return path;
    }
    if (p == 2 && path.size() >= 3 && path[1] == ':') {
        return path.substr(0, 3);
    }
    return path.substr(0, p);
}

bool contains_word(const std::string & hay, const std::string & word) {
    if (word.empty()) {
        return false;
    }
    size_t pos = 0;
    while ((pos = hay.find(word, pos)) != std::string::npos) {
        const bool left_ok = pos == 0 || !std::isalnum((unsigned char) hay[pos - 1]);
        const size_t end = pos + word.size();
        const bool right_ok = end >= hay.size() || !std::isalnum((unsigned char) hay[end]);
        if (left_ok && right_ok) {
            return true;
        }
        pos = end;
    }
    return false;
}

bool contains_any_word(const std::string & hay, const std::vector<const char *> & words) {
    for (const char * w : words) {
        if (contains_word(hay, w)) {
            return true;
        }
    }
    return false;
}

bool contains_ci(const std::string & hay, const char * needle) {
    const std::string n = lower_copy(needle);
    return lower_copy(hay).find(n) != std::string::npos;
}

std::vector<std::string> command_tokens(const std::string & cmd);

bool has_command_token(const std::string & command, const std::string & word) {
    for (const std::string & token : command_tokens(command)) {
        if (lower_copy(token) == word) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> command_tokens(const std::string & cmd) {
    std::vector<std::string> out;
    std::string cur;
    char quote = 0;
    auto flush = [&]() {
        if (!cur.empty()) {
            out.push_back(cur);
            cur.clear();
        }
    };
    for (char c : cmd) {
        if (quote) {
            if (c == quote) {
                quote = 0;
            } else {
                cur += c;
            }
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (std::isspace((unsigned char) c) || c == '&' || c == '|' ||
                   c == ';' || c == '<' || c == '>' || c == '(' || c == ')') {
            flush();
        } else {
            cur += c;
        }
    }
    flush();
    return out;
}

bool looks_like_path_token(const std::string & token) {
    if (token.empty() || token.find("://") != std::string::npos) {
        return false;
    }
    if (token == "nul" || token == "con" || token == "prn") {
        return false;
    }
    if (is_absolute_path(token)) {
        return true;
    }
    if (token.find('%') != std::string::npos || token[0] == '~') {
        return true;
    }
    if (token.find("..") != std::string::npos) {
        return true;
    }
    return token.find('\\') != std::string::npos || token.find('/') != std::string::npos;
}

std::string strip_option_prefix(std::string t) {
    // --output=C:\x, -o=C:\x, /out:C:\x
    const size_t eq = t.find('=');
    if (eq != std::string::npos && eq + 1 < t.size() && t[0] == '-') {
        t = t.substr(eq + 1);
    }
    return t;
}

bool has_system_prefix(const std::string & low) {
    static const char * roots[] = {
        "c:\\windows", "c:\\program files", "c:\\programdata", "c:\\boot",
        "c:\\efi", "c:\\$recycle.bin", "c:\\system volume information",
        "c:/windows", "c:/program files", "c:/programdata", "c:/boot",
        "c:/efi", "c:/$recycle.bin", "c:/system volume information",
        "%systemroot%", "%programfiles%", "%programdata%", "%systemdrive%",
    };
    for (const char * r : roots) {
        if (low.find(r) != std::string::npos) {
            return true;
        }
    }
    // A bare drive root is system-level: C:/ or D:/
    for (size_t i = 0; i + 2 < low.size(); ++i) {
        if (std::isalpha((unsigned char) low[i]) && low[i + 1] == ':' &&
            (low[i + 2] == '\\' || low[i + 2] == '/') &&
            (i + 3 >= low.size() || low[i + 3] == '"' || low[i + 3] == '\'' ||
             std::isspace((unsigned char) low[i + 3]) || low[i + 3] == '&' ||
             low[i + 3] == '|' || low[i + 3] == ';')) {
            return true;
        }
    }
    return false;
}

std::string brief(const std::string & s, size_t max_len = 180) {
    std::string out;
    for (char c : s) {
        if (c == '\r' || c == '\n' || c == '\t') {
            out += ' ';
        } else {
            out += c;
        }
        if (out.size() >= max_len) {
            out += "...";
            break;
        }
    }
    return out;
}

Request file_request(const std::string & tool, const std::string & raw_path,
                     const std::string & cwd, bool write) {
    Request r;
    r.tool = tool;
    const std::string path = canonicalize(raw_path, cwd);
    r.target = path.empty() ? raw_path : path;
    r.summary = tool + " " + brief(raw_path.empty() ? cwd : raw_path, 160);
    r.key = tool + "|" + lower_copy(parent_dir(path.empty() ? cwd : path));

    if (path.empty()) {
        r.risk = Risk::Confirm;
        r.reason = "无法解析目标路径";
        return r;
    }
    if (path_within(path, cwd)) {
        r.risk = Risk::Safe;
        return r;
    }
    if (is_system_path(path)) {
        r.risk = write ? Risk::Severe : Risk::Confirm;
        r.reason = write ? "尝试修改系统目录" : "访问系统目录";
        return r;
    }
    if (is_user_path(path)) {
        r.risk = Risk::Confirm;
        r.reason = "访问用户目录（工作目录之外）";
        return r;
    }
    if (write) {
        r.risk = Risk::Confirm;
        r.reason = "修改工作目录之外的文件";
        return r;
    }
    r.risk = Risk::Safe;
    return r;
}

Request command_request(const std::string & command, const std::string & cwd) {
    Request r;
    r.tool = "run_command";
    r.target = command;
    r.summary = "run_command: " + brief(command);
    r.key = "run_command|" + lower_copy(trim_copy(command));

    const std::string low = lower_copy(command);
    if (low.empty()) {
        r.risk = Risk::Safe;
        return r;
    }

    bool has_system = has_system_prefix(low);
    bool has_user = false;
    bool has_outside = false;
    bool has_drive_root = false;

    auto add_path = [&](const std::string & raw) {
        const std::string p = canonicalize(raw, cwd);
        if (p.empty()) {
            return;
        }
        if (!path_within(p, cwd)) {
            has_outside = true;
            if (is_system_path(p)) {
                has_system = true;
            }
            if (is_user_path(p)) {
                has_user = true;
            }
        }
        if (p.size() == 3 && std::isalpha((unsigned char) p[0]) && p[1] == ':') {
            has_drive_root = true;
        }
    };

    for (std::string tok : command_tokens(command)) {
        tok = strip_option_prefix(trim_copy(tok));
        if (looks_like_path_token(tok)) {
            add_path(tok);
        }
    }
    // Quoted snippets and code (e.g. python -c "... 'C:/Windows/x' ...")
    // keep their path inside one token; scan for bare drive paths as well.
    for (size_t i = 0; i + 2 < command.size(); ++i) {
        if (std::isalpha((unsigned char) command[i]) && command[i + 1] == ':' &&
            (command[i + 2] == '\\' || command[i + 2] == '/')) {
            size_t j = i;
            while (j < command.size() && !std::isspace((unsigned char) command[j]) &&
                   command[j] != '"' && command[j] != '\'' && command[j] != '&' &&
                   command[j] != '|' && command[j] != ';' && command[j] != '<' &&
                   command[j] != '>' && command[j] != ')') {
                ++j;
            }
            add_path(command.substr(i, j - i));
            i = j;
        }
    }

    const bool redirect = low.find('>') != std::string::npos;
    const bool code_delete = low.find("os.remove") != std::string::npos ||
                             low.find("os.unlink") != std::string::npos ||
                             low.find("os.rmdir") != std::string::npos ||
                             low.find("shutil.rmtree") != std::string::npos ||
                             low.find("rmtree(") != std::string::npos ||
                             low.find("unlink(") != std::string::npos ||
                             low.find("remove-item") != std::string::npos;
    const bool deletion = contains_any_word(low, {
        "del", "erase", "rmdir", "rd", "remove-item", "unlink", "rmtree", "rm"
    }) || code_delete;
    const bool recursive = low.find("/s") != std::string::npos ||
                           low.find("-recurse") != std::string::npos ||
                           low.find("-rf") != std::string::npos ||
                           low.find("--recursive") != std::string::npos;
    const bool git_clean = low.find("git clean") != std::string::npos;
    const bool git_reset = low.find("git reset") != std::string::npos;
    const bool reg_tool = contains_word(low, "reg") &&
                          (low.find("delete") != std::string::npos ||
                           low.find("add") != std::string::npos ||
                           low.find("import") != std::string::npos);
    const bool registry = reg_tool &&
                          (low.find("hklm") != std::string::npos ||
                           low.find("hkcr") != std::string::npos ||
                           low.find("hku") != std::string::npos);
    const bool taskkill = contains_word(low, "taskkill");
    const bool service = contains_word(low, "sc") || contains_word(low, "schtasks") ||
                         low.find("net stop") != std::string::npos ||
                         low.find("net start") != std::string::npos;
    const bool obfuscated = low.find("-enc") != std::string::npos ||
                            low.find("-encodedcommand") != std::string::npos;
    const bool write_like = redirect || deletion || git_clean || git_reset ||
        contains_any_word(low, {
            "move", "ren", "rename", "copy", "xcopy", "robocopy", "mkdir", "md",
            "set-content", "out-file", "add-content", "new-item", "tee",
            "attrib", "icacls", "takeown", "pip", "npm", "yarn", "pnpm", "cargo",
            "go", "dotnet", "msbuild", "cmake", "ninja", "cl", "gcc", "g++",
            "clang", "rustc", "tsc", "node", "python", "py", "curl", "wget",
            "invoke-webrequest", "start-bitstransfer"
        });

    // Severe: operations that can destroy the machine or its security state.
    if (has_command_token(command, "format") || has_command_token(command, "format.com") ||
        has_command_token(command, "diskpart") || has_command_token(command, "bcdedit") ||
        has_command_token(command, "bootrec") ||
        (low.find("vssadmin") != std::string::npos && low.find("delete") != std::string::npos) ||
        (low.find("wbadmin") != std::string::npos && low.find("delete") != std::string::npos) ||
        (low.find("wevtutil") != std::string::npos && low.find("cl") != std::string::npos) ||
        (low.find("cipher") != std::string::npos && low.find("/w") != std::string::npos) ||
        has_command_token(command, "shutdown") || low.find("restart-computer") != std::string::npos ||
        low.find("stop-computer") != std::string::npos ||
        low.find("set-mppreference") != std::string::npos ||
        low.find("disable-windowsdefender") != std::string::npos ||
        registry ||
        (taskkill && (low.find("explorer.exe") != std::string::npos ||
                      low.find("winlogon") != std::string::npos ||
                      low.find("csrss") != std::string::npos ||
                      low.find("lsass") != std::string::npos ||
                      low.find("services.exe") != std::string::npos ||
                      low.find("svchost") != std::string::npos)) ||
        (deletion && has_system) ||
        (deletion && recursive && has_drive_root) ||
        (deletion && recursive && has_user)) {
        r.risk = Risk::Severe;
        r.reason = "严重风险：系统级或破坏性操作";
        return r;
    }

    // Registry/security tools outside the severe branch still need a human.
    if (contains_word(low, "takeown") || contains_word(low, "icacls")) {
        r.risk = has_system ? Risk::Severe : Risk::Confirm;
        r.reason = has_system ? "修改系统目录权限" : "修改文件权限";
        return r;
    }
    if (registry) {
        r.risk = Risk::Severe;
        r.reason = "修改注册表系统配置";
        return r;
    }
    if (reg_tool) {
        r.risk = Risk::Confirm;
        r.reason = "修改用户注册表";
        return r;
    }
    if (contains_word(low, "setx") || low.find("set-executionpolicy") != std::string::npos ||
        low.find("npm install -g") != std::string::npos ||
        low.find("npm i -g") != std::string::npos ||
        low.find("pip install --user") != std::string::npos ||
        low.find("pip install -u") != std::string::npos ||
        low.find("git config --global") != std::string::npos ||
        (contains_word(low, "wmic") && low.find("delete") != std::string::npos)) {
        r.risk = Risk::Confirm;
        r.reason = "修改用户级/全局配置";
        return r;
    }

    if (deletion) {
        r.risk = (recursive && has_outside) ? Risk::Severe : Risk::Confirm;
        r.reason = recursive ? "递归删除文件" : "删除文件";
        return r;
    }
    if (git_clean || git_reset) {
        r.risk = has_outside ? Risk::Severe : Risk::Confirm;
        r.reason = "可能丢弃工作区改动";
        return r;
    }
    if (taskkill || service) {
        r.risk = Risk::Confirm;
        r.reason = "结束进程或修改服务";
        return r;
    }
    if (obfuscated) {
        r.risk = Risk::Confirm;
        r.reason = "无法静态检查的编码命令";
        return r;
    }
    if (low.find("cd ") != std::string::npos && has_outside) {
        r.risk = Risk::Confirm;
        r.reason = "切换工作目录到工作区之外";
        return r;
    }
    if (has_system) {
        r.risk = (redirect || contains_any_word(low, {"move", "ren", "mkdir", "md",
                                                      "set-content", "out-file",
                                                      "new-item", "add-content",
                                                      "copy", "xcopy", "robocopy"}))
                     ? Risk::Severe
                     : Risk::Confirm;
        r.reason = r.risk == Risk::Severe ? "写入系统目录" : "访问系统目录";
        return r;
    }
    if (has_user) {
        // Reading user profile data still needs a confirmation; writing to it
        // is at least as sensitive.
        r.risk = Risk::Confirm;
        r.reason = "访问用户目录";
        return r;
    }
    if (has_outside && write_like) {
        r.risk = Risk::Confirm;
        r.reason = "命令可能修改工作目录之外的文件";
        return r;
    }
    if (redirect && has_outside) {
        r.risk = Risk::Confirm;
        r.reason = "重定向输出到工作目录之外";
        return r;
    }
    r.risk = Risk::Safe;
    return r;
}

} // namespace

Request classify(const std::string & tool, const nlohmann::json & args,
                 const std::string & cwd) {
    Request r;
    r.tool = tool;
    auto str = [&](const char * key) -> std::string {
        auto it = args.find(key);
        return it != args.end() && it->is_string() ? it->get<std::string>() : std::string();
    };

    if (tool == "git") {
        const std::string action = lower_copy(str("action"));
        r.summary = "git " + action;
        r.target = action;
        r.key = "git|" + action;
        if (action == "status" || action == "diff" || action == "log") {
            r.risk = Risk::Safe;
        } else if (action == "commit") {
            r.risk = Risk::Confirm;
            r.reason = "创建 git 提交";
        } else {
            r.risk = Risk::Confirm;
            r.reason = "未知 git 操作";
        }
        return r;
    }
    if (tool == "run_command") {
        return command_request(str("command"), cwd);
    }
    if (tool == "write_file" || tool == "append_file" || tool == "edit_file") {
        return file_request(tool, str("path"), cwd, true);
    }
    if (tool == "read_file") {
        return file_request(tool, str("path"), cwd, false);
    }
    if (tool == "list_dir") {
        return file_request(tool, str("path").empty() ? cwd : str("path"), cwd, false);
    }
    if (tool == "find_files" || tool == "search_text") {
        return file_request(tool, str("path").empty() ? cwd : str("path"), cwd, false);
    }
    if (tool == "load_skill" || tool == "todo_read" || tool == "todo_write" ||
        tool == "web_fetch" || tool == "web_search" ||
        tool == "screenshot" || tool == "list_windows" || tool == "view_image") {
        r.risk = Risk::Safe;
        r.summary = tool;
        return r;
    }
    r.risk = Risk::Confirm;
    r.reason = "未知工具";
    r.summary = tool;
    r.key = tool + "|unknown";
    return r;
}

bool is_mutating_tool(const std::string & tool) {
    return tool == "write_file" || tool == "append_file" || tool == "edit_file" ||
           tool == "run_command";
}

const char * risk_label(Risk risk) {
    switch (risk) {
    case Risk::Safe: return "safe";
    case Risk::Confirm: return "confirm";
    case Risk::Severe: return "severe";
    }
    return "unknown";
}

bool path_within(const std::string & path, const std::string & root) {
    if (path.empty() || root.empty()) {
        return false;
    }
    const std::string p = lower_copy(path);
    std::string r = lower_copy(root);
    while (r.size() > 3 && (r.back() == '\\' || r.back() == '/')) {
        r.pop_back();
    }
    if (p == r) {
        return true;
    }
    if (r.size() == 3 && std::isalpha((unsigned char) r[0]) && r[1] == ':' && r[2] == '\\') {
        return starts_with_ci(p, r);
    }
    return starts_with_ci(p, r + "\\") || starts_with_ci(p, r + "/");
}

bool is_system_path(const std::string & path) {
    const std::string p = lower_copy(path);
    static const char * roots[] = {
        "c:\\windows", "c:\\program files", "c:\\program files (x86)",
        "c:\\programdata", "c:\\boot", "c:\\efi", "c:\\$recycle.bin",
        "c:\\system volume information",
    };
    for (const char * r : roots) {
        if (p == r || starts_with_ci(p, std::string(r) + "\\")) {
            return true;
        }
    }
    if (p.size() == 3 && std::isalpha((unsigned char) p[0]) && p[1] == ':' && p[2] == '\\') {
        return true;
    }
    const std::string sr = lower_copy(env_value("SystemRoot"));
    if (!sr.empty() && (p == sr || starts_with_ci(p, sr + "\\"))) {
        return true;
    }
    const std::string pf = lower_copy(env_value("ProgramFiles"));
    if (!pf.empty() && (p == pf || starts_with_ci(p, pf + "\\"))) {
        return true;
    }
    const std::string pd = lower_copy(env_value("ProgramData"));
    if (!pd.empty() && (p == pd || starts_with_ci(p, pd + "\\"))) {
        return true;
    }
    return false;
}

bool is_user_path(const std::string & path) {
    const std::string p = lower_copy(path);
    const std::string up = lower_copy(env_value("USERPROFILE"));
    if (!up.empty() && (p == up || starts_with_ci(p, up + "\\"))) {
        return true;
    }
    if (p == "c:\\users" || starts_with_ci(p, "c:\\users\\")) {
        return true;
    }
    const std::string app = lower_copy(env_value("APPDATA"));
    if (!app.empty() && (p == app || starts_with_ci(p, app + "\\"))) {
        return true;
    }
    const std::string local = lower_copy(env_value("LOCALAPPDATA"));
    if (!local.empty() && (p == local || starts_with_ci(p, local + "\\"))) {
        return true;
    }
    return false;
}

bool is_destructive_command(const std::string & command) {
    const std::string low = lower_copy(command);
    return contains_any_word(low, {"del", "erase", "rmdir", "rd", "remove-item",
                                   "rm", "format", "diskpart", "bcdedit",
                                   "shutdown", "taskkill"});
}

} // namespace policy

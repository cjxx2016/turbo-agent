#include "server_control.h"
#include "http.h"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

namespace server_control {
namespace {

std::wstring u8w(const std::string & s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w((size_t) n, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), &w[0], n);
    return w;
}

std::wstring native_sep(std::wstring path) {
    for (auto & ch : path) {
        if (ch == L'/') ch = L'\\';
    }
    return path;
}

std::filesystem::path package_root() {
    wchar_t buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    if (n == 0 || n >= 4096) return {};
    return std::filesystem::path(std::wstring(buf, n)).parent_path().parent_path();
}

} // namespace

bool valid_mode(const std::string & mode) {
    return mode == "fast" || mode == "daily" || mode == "redblue" ||
           mode == "duel";
}

const char * mode_label(const std::string & mode) {
    if (mode == "fast") return "低占用";
    if (mode == "daily") return "日常";
    if (mode == "redblue") return "双路";
    if (mode == "duel") return "3槽迭代";
    return "unknown";
}

bool switch_mode(const std::string & mode, int vision_override,
                 const std::string & host, int port, std::string & err) {
    err.clear();
    if (!valid_mode(mode)) {
        err = "invalid server mode: " + mode;
        return false;
    }
    const std::filesystem::path root = package_root();
    const std::filesystem::path batch = root / "server" / "switch-mode.bat";
    if (root.empty() || !std::filesystem::exists(batch)) {
        err = "switch-mode.bat not found";
        return false;
    }

    const std::filesystem::path switch_log = root / "server" / "switch.log";
    std::wstring cmd = L"\"C:\\Windows\\System32\\cmd.exe\" /d /c title "
                       L"Qwen4 llama-server - " + u8w(mode) +
                       L" & call \"" + native_sep(batch.wstring()) + L"\" " +
                       u8w(mode);
    if (vision_override >= 0) {
        cmd += L" " + std::to_wstring(vision_override);
    }
    // Let cmd itself open the log/NUL handles. This keeps the server from
    // inheriting the client's stdout pipe (which would keep a caller's pipe
    // open for as long as the server runs).
    cmd += L" >> \"" + native_sep(switch_log.wstring()) + L"\" 2>&1 <nul";
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWMINNOACTIVE;
    PROCESS_INFORMATION pi{};
    std::wstring cwd = native_sep((root / "server").wstring());
    if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NEW_CONSOLE, nullptr, cwd.c_str(), &si, &pi)) {
        err = "cannot launch server switch (err " +
              std::to_string(GetLastError()) + ")";
        return false;
    }
    // switch-mode.bat runs llama-server in the same hidden console, so it
    // normally stays alive. Only wait briefly to catch an immediate failure;
    // otherwise close the handles (the server keeps running) and poll health.
    const DWORD early = WaitForSingleObject(pi.hProcess, 5000);
    if (early == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        if (code != 0) {
            err = "server switch script failed (exit " + std::to_string(code) + ")";
            std::ifstream in(switch_log, std::ios::binary);
            if (in) {
                const std::string text((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
                if (!text.empty()) {
                    const size_t start = text.size() > 1200 ? text.size() - 1200 : 0;
                    err += "\n" + text.substr(start);
                }
            }
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            return false;
        }
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    ApiClient probe(host, port, "openai");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(240);
    while (std::chrono::steady_clock::now() < deadline) {
        if (probe.health()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    err = "server did not become healthy after mode switch";
    return false;
}


bool stop_server(const std::string & host, int port, std::string & err) {
    err.clear();
    const std::filesystem::path root = package_root();
    const std::filesystem::path batch = root / "server" / "stop-server.bat";
    if (root.empty() || !std::filesystem::exists(batch)) {
        err = "stop-server.bat not found";
        return false;
    }

    ApiClient probe(host, port, "openai");
    const bool was_up = probe.health();

    wchar_t sysdir[MAX_PATH]{};
    GetSystemDirectoryW(sysdir, MAX_PATH);
    const std::wstring cmd_exe = std::wstring(sysdir) + L"\\cmd.exe";
    std::wstring cmd = L"cmd.exe /d /c call \"" +
                       batch.wstring() + L"\" " + std::to_wstring(port);
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cwd = native_sep((root / "server").wstring());
    if (!CreateProcessW(cmd_exe.c_str(), mutable_cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi)) {
        err = "cannot launch stop-server.bat (err " + std::to_string(GetLastError()) + ")";
        return false;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (!was_up) {
        return true; // already stopped
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!probe.health()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    err = "server still responding after shutdown";
    return false;
}

bool run_script(const std::string & script, const std::string & args,
                int wait_ms, std::string & err) {
    err.clear();
    std::error_code ec;
    const auto path = std::filesystem::u8path(script);
    if (script.empty() ||
        !std::filesystem::exists(path, ec)) {
        err = "control script not found: " + script;
        return false;
    }
    const std::filesystem::path script_dir = path.parent_path();
    const std::filesystem::path log_path = script + ".control.log";
    const std::string cmd_text =
        "call \"" + path.u8string() + "\"" +
        (args.empty() ? std::string() : " " + args);
    wchar_t sysdir[MAX_PATH]{};
    GetSystemDirectoryW(sysdir, MAX_PATH);
    const std::wstring cmd_exe = std::wstring(sysdir) + L"\\cmd.exe";
    std::wstring cmd = L"\"" + cmd_exe + L"\" /d /c " + u8w(cmd_text) +
                       L" >> \"" + native_sep(u8w(log_path.u8string())) +
                       L"\" 2>&1 <nul";
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWMINNOACTIVE;
    PROCESS_INFORMATION pi{};
    std::wstring cwd = native_sep(script_dir.wstring());
    if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NEW_CONSOLE, nullptr,
                        cwd.empty() ? nullptr : cwd.c_str(), &si, &pi)) {
        err = "cannot launch control script (err " +
              std::to_string(GetLastError()) + "): " + script;
        return false;
    }
    const DWORD waited =
        WaitForSingleObject(pi.hProcess, (DWORD) (wait_ms > 0 ? wait_ms : 30000));
    if (waited == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        if (code != 0) {
            err = "control script failed (exit " + std::to_string(code) + ")";
            std::ifstream in(log_path, std::ios::binary);
            if (in) {
                const std::string text((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
                if (!text.empty()) {
                    const size_t start =
                        text.size() > 1200 ? text.size() - 1200 : 0;
                    err += "\n" + text.substr(start);
                }
            }
            return false;
        }
        return true;
    }
    // Still running: assume a long-lived server was launched; let the caller
    // poll health. Do not kill it.
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
}

} // namespace server_control

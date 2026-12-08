#include "update_launcher.h"

#include "../version.h"

#include <windows.h>

#include <filesystem>
#include <string>
#include <vector>

namespace app {

namespace {

std::wstring widen(const std::string & s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out((size_t) n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), &out[0], n);
    return out;
}

std::wstring quote(const std::wstring & s) {
    return L"\"" + s + L"\"";
}

} // namespace

bool spawn_self_update(std::string & err) {
    err.clear();
    wchar_t exe_buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe_buf, 4096);
    if (n == 0 || n >= 4096) {
        err = "cannot resolve the running executable path";
        return false;
    }
    const std::filesystem::path exe = std::filesystem::path(exe_buf);
    const std::filesystem::path dir = exe.parent_path();
    const std::filesystem::path script = dir / "update.ps1";
    if (!std::filesystem::exists(script)) {
        err = "update.ps1 not found next to turbo-agent.exe";
        return false;
    }

    std::wstring cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File " +
        quote(script.wstring()) +
        L" -TargetDir " + quote(dir.wstring()) +
        L" -CurrentVersion " + quote(widen(TURBO_AGENT_VERSION)) +
        L" -WaitPid " + std::to_wstring(GetCurrentProcessId()) +
        L" -Pause";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');
    // A separate console keeps the updater alive after the TUI process exits
    // and makes its version/progress output visible without alternate-screen
    // interference.
    if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NEW_CONSOLE, nullptr, dir.wstring().c_str(), &si, &pi)) {
        err = "cannot start update.ps1 (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

} // namespace app

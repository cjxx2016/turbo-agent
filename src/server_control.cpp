#include "server_control.h"
#include "http.h"

#include <windows.h>

#include <chrono>
#include <filesystem>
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

std::filesystem::path package_root() {
    wchar_t buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    if (n == 0 || n >= 4096) return {};
    return std::filesystem::path(std::wstring(buf, n)).parent_path().parent_path();
}

} // namespace

bool valid_mode(const std::string & mode) {
    return mode == "fast" || mode == "daily" || mode == "redblue";
}

const char * mode_label(const std::string & mode) {
    if (mode == "fast") return "急速";
    if (mode == "daily") return "日常";
    if (mode == "redblue") return "红黑对抗";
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

    std::wstring cmd = L"\"C:\\Windows\\System32\\cmd.exe\" /d /c call \"" +
                       batch.wstring() + L"\" " + u8w(mode);
    if (vision_override >= 0) {
        cmd += L" " + std::to_wstring(vision_override);
    }
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cwd = (root / "server").wstring();
    if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi)) {
        err = "cannot launch server switch (err " + std::to_string(GetLastError()) + ")";
        return false;
    }
    WaitForSingleObject(pi.hProcess, 60000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    // The switch script starts a new console asynchronously; wait for health.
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

} // namespace server_control

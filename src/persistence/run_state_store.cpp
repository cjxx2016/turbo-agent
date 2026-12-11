#include "run_state_store.h"

#include <windows.h>

#include <cstdlib>
#include <fstream>
#include <sstream>

namespace persistence {

namespace fs = std::filesystem;

RunStateStore::RunStateStore(fs::path root) : root_(std::move(root)) {
    std::error_code ec;
    fs::create_directories(root_, ec);
}

RunStateStore::~RunStateStore() {
    release_lock();
}

bool RunStateStore::save(const nlohmann::json & state, std::string & err) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::error_code ec;
    fs::create_directories(root_, ec);
    const fs::path target = root_ / "state.json";
    const fs::path tmp = root_ / ("state.json.tmp." +
        std::to_string(GetCurrentProcessId()) + "." +
        std::to_string(GetTickCount64()));
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            err = "cannot write run state: " + tmp.u8string();
            return false;
        }
        out << state.dump(2);
        out.flush();
        if (!out) {
            err = "run state write failed";
            return false;
        }
    }
    if (!MoveFileExW(tmp.wstring().c_str(), target.wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.wstring().c_str());
        err = "cannot replace run state: " + target.u8string();
        return false;
    }
    err.clear();
    return true;
}

bool RunStateStore::load(nlohmann::json & state, std::string & err) const {
    std::lock_guard<std::mutex> lock(mu_);
    const fs::path path = root_ / "state.json";
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        err = "run state does not exist: " + path.u8string();
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    state = nlohmann::json::parse(ss.str(), nullptr, false);
    if (state.is_discarded()) {
        err = "run state is not valid JSON";
        return false;
    }
    err.clear();
    return true;
}

bool RunStateStore::append_event(const nlohmann::json & event, std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    std::error_code ec;
    fs::create_directories(root_, ec);
    const fs::path path = root_ / "events.ndjson";
    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!out) {
        err = "cannot open event journal: " + path.u8string();
        return false;
    }
    out << event.dump() << "\n";
    out.flush();
    if (!out) {
        err = "event journal write failed";
        return false;
    }
    err.clear();
    return true;
}

bool RunStateStore::acquire_lock(const std::string & owner, std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    if (lock_handle_ != nullptr) {
        err.clear();
        return true;
    }
    const fs::path path = root_ / "run.lock";
    for (int attempt = 0; attempt < 2; ++attempt) {
        HANDLE h = CreateFileW(path.wstring().c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            const std::string data = "pid=" + std::to_string(GetCurrentProcessId()) +
                "\nowner=" + (owner.empty() ? std::string("turbo-agent") : owner) + "\n";
            DWORD wrote = 0;
            WriteFile(h, data.data(), (DWORD) data.size(), &wrote, nullptr);
            lock_handle_ = h;
            err.clear();
            return true;
        }
        if (GetLastError() != ERROR_FILE_EXISTS) {
            err = "cannot create run lock: " + path.u8string();
            return false;
        }

        // A lock file left behind by a dead process is stale. Only reclaim it
        // when the pid is unambiguously absent; permission errors keep it.
        DWORD pid = 0;
        {
            std::ifstream in(path, std::ios::binary);
            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind("pid=", 0) == 0) {
                    pid = (DWORD) std::strtoul(line.c_str() + 4, nullptr, 10);
                    break;
                }
            }
        }
        bool stale = false;
        if (pid != 0) {
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!process) {
                stale = GetLastError() == ERROR_INVALID_PARAMETER;
            } else {
                CloseHandle(process);
            }
        }
        if (!stale) {
            err = "run is locked by another process: " + path.u8string();
            return false;
        }
        DeleteFileW(path.wstring().c_str());
    }
    err = "cannot acquire run lock: " + path.u8string();
    return false;
}

void RunStateStore::release_lock() {
    std::lock_guard<std::mutex> lock(mu_);
    if (lock_handle_ == nullptr) {
        return;
    }
    CloseHandle((HANDLE) lock_handle_);
    lock_handle_ = nullptr;
    DeleteFileW((root_ / "run.lock").wstring().c_str());
}

bool RunStateStore::locked() const {
    std::lock_guard<std::mutex> lock(mu_);
    return lock_handle_ != nullptr;
}

fs::path RunStateStore::artifact_dir(const std::string & kind) const {
    std::lock_guard<std::mutex> lock(mu_);
    fs::path dir = root_ / "artifacts";
    if (!kind.empty()) {
        dir /= fs::u8path(kind);
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

} // namespace persistence

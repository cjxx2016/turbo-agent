#pragma once

// Generic durable storage for a long-running orchestration. It stores opaque
// JSON state, an append-only event journal, artifacts and a run lock; it does
// not know the protocol's state fields.

#include "../json.hpp"

#include <filesystem>
#include <mutex>
#include <string>

namespace persistence {

class RunStateStore {
public:
    explicit RunStateStore(std::filesystem::path root);
    ~RunStateStore();

    bool save(const nlohmann::json & state, std::string & err) const;
    bool load(nlohmann::json & state, std::string & err) const;
    bool append_event(const nlohmann::json & event, std::string & err);
    bool acquire_lock(const std::string & owner, std::string & err);
    void release_lock();
    bool locked() const;

    std::filesystem::path artifact_dir(const std::string & kind = {}) const;
    const std::filesystem::path & root() const { return root_; }

private:
    std::filesystem::path root_;
    void * lock_handle_ = nullptr; // HANDLE without leaking windows.h here
    mutable std::mutex mu_;
};

} // namespace persistence

#pragma once

// Append-only NDJSON event log for audit and replay.

#include "../core/contract.h"

#include <cstddef>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace presentation {

class EventLog {
public:
    explicit EventLog(std::string path);
    ~EventLog();

    bool append(const core::Event & event, std::string & err);
    std::vector<core::Event> load(std::string & err) const;
    size_t count() const;
    const std::string & path() const { return path_; }

private:
    std::string path_;
    mutable std::mutex mu_;
    std::ofstream out_;
    size_t count_ = 0;
};

} // namespace presentation

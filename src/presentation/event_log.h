#pragma once

// Append-only NDJSON event log for audit and replay.
//
// The log is intentionally stage-level only: streaming deltas (message /
// reasoning) are transient UI data and are skipped, keeping the file small
// and fast to replay.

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

    // Appends the event unless it is a transient delta. Returns false with
    // err set on I/O failure; skipped events are not an error.
    bool append(const core::Event & event, std::string & err);
    std::vector<core::Event> load(std::string & err) const;
    size_t count() const;
    const std::string & path() const { return path_; }

    // True for events that only carry incremental stream text.
    static bool is_transient_delta(const core::Event & event);

private:
    std::string path_;
    mutable std::mutex mu_;
    std::ofstream out_;
    size_t count_ = 0;
};

} // namespace presentation

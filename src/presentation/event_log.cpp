#include "event_log.h"

#include "event_json.h"

#include <fstream>
#include <sstream>

namespace presentation {

EventLog::EventLog(std::string path)
    : path_(std::move(path)) {
    out_.open(path_, std::ios::app | std::ios::binary);
}

EventLog::~EventLog() = default;

bool EventLog::is_transient_delta(const core::Event & event) {
    return event.kind == core::EventKind::MessageDelta ||
           event.kind == core::EventKind::ReasoningDelta;
}

bool EventLog::append(const core::Event & event, std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    if (is_transient_delta(event)) {
        // Stage-level logging: streaming deltas are transient UI data.
        return true;
    }
    if (!out_) {
        err = "event log is not writable: " + path_;
        return false;
    }
    out_ << event_to_json(event).dump() << "\n";
    out_.flush();
    if (!out_) {
        err = "event log write failed";
        return false;
    }
    ++count_;
    return true;
}

std::vector<core::Event> EventLog::load(std::string & err) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<core::Event> out;
    std::ifstream in(path_, std::ios::binary);
    if (!in) {
        err = "cannot read event log: " + path_;
        return out;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        nlohmann::json j = nlohmann::json::parse(line, nullptr, false);
        if (!j.is_discarded()) {
            out.push_back(event_from_json(j));
        }
    }
    err.clear();
    return out;
}

size_t EventLog::count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return count_;
}

} // namespace presentation

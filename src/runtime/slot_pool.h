#pragma once

// Execution slot pool: leases capacity independently of logical agents.
//
// A slot is a core::AgentEndpoint plus metadata (capacity, workspace mode,
// git capability). Slots may be local, process or HTTP endpoints. The pool
// does not know about workspaces or contexts; the TaskRunner and LocalSlot do.

#include "../core/contract.h"

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace runtime {

enum class Affinity {
    None,
    Soft,
    Hard,
};

struct SlotRequest {
    std::string agent_id;
    bool needs_tools = true;
    bool needs_vision = false;
    bool needs_caller_workspace = false;
    bool needs_git = false;
    int context_limit = 0;
    std::string preferred_slot;
    Affinity affinity = Affinity::Soft;
};

struct SlotLease {
    std::string id;
    int index = -1;
    std::shared_ptr<core::AgentEndpoint> endpoint;
};

class SlotPool {
public:
    void add(std::shared_ptr<core::AgentEndpoint> endpoint, core::SlotInfo info);
    bool acquire(const SlotRequest & request, const std::function<bool()> & cancelled,
                 SlotLease & lease, std::string & err);
    void release(const SlotLease & lease);
    void cancel(const core::TaskId & task_id);
    std::vector<core::SlotInfo> list() const;
    size_t size() const;

private:
    struct Entry {
        core::SlotInfo info;
        std::shared_ptr<core::AgentEndpoint> endpoint;
        int in_use = 0;
    };

    bool eligible(const Entry & entry, const SlotRequest & request) const;
    int score(const Entry & entry, const SlotRequest & request) const;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::vector<Entry> entries_;
};

} // namespace runtime

#include "slot_pool.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace runtime {

void SlotPool::add(std::shared_ptr<core::AgentEndpoint> endpoint, core::SlotInfo info) {
    if (!endpoint) {
        return;
    }
    const core::AgentInfo base = endpoint->info();
    if (info.id.empty()) {
        info.id = base.id;
    }
    if (info.role.empty()) {
        info.role = base.role;
    }
    if (info.kind.empty()) {
        info.kind = base.kind;
    }
    if (info.caps.context_limit == 0) {
        info.caps.context_limit = base.caps.context_limit;
    }
    if (info.caps.max_parallel == 1 && base.caps.max_parallel > 1) {
        info.caps.max_parallel = base.caps.max_parallel;
    }
    if (info.capacity <= 0) {
        info.capacity = 1;
    }
    if (base.caps.max_parallel > 0 && info.capacity > base.caps.max_parallel) {
        info.capacity = base.caps.max_parallel;
    }
    if (info.caps.max_output == 0) {
        info.caps.max_output = base.caps.max_output;
    }

    std::lock_guard<std::mutex> lock(mu_);
    entries_.push_back({std::move(info), std::move(endpoint), 0});
    cv_.notify_all();
}

bool SlotPool::eligible(const Entry & entry, const SlotRequest & request) const {
    if (request.needs_tools && !entry.info.caps.tools) return false;
    if (request.needs_vision && !entry.info.caps.vision) return false;
    if (request.needs_caller_workspace && !entry.info.caller_workspace) return false;
    if (request.needs_git && !entry.info.git_capable) return false;
    if (request.context_limit > 0 && entry.info.caps.context_limit > 0 &&
        entry.info.caps.context_limit < request.context_limit) {
        return false;
    }
    if (request.affinity == Affinity::Hard && !request.preferred_slot.empty() &&
        entry.info.id != request.preferred_slot) {
        return false;
    }
    return true;
}

int SlotPool::score(const Entry & entry, const SlotRequest & request) const {
    int score = 0;
    if (!request.preferred_slot.empty() && entry.info.id == request.preferred_slot) {
        score += 100;
    }
    score += (entry.info.capacity - entry.in_use) * 10;
    if (request.context_limit > 0 && entry.info.caps.context_limit > 0) {
        score += std::max(0, 20 - (entry.info.caps.context_limit - request.context_limit) / 4096);
    }
    return score;
}

bool SlotPool::acquire(const SlotRequest & request,
                       const std::function<bool()> & cancelled,
                       SlotLease & lease, std::string & err) {
    std::unique_lock<std::mutex> lock(mu_);
    bool any_eligible = false;
    for (const auto & entry : entries_) {
        if (eligible(entry, request)) {
            any_eligible = true;
            break;
        }
    }
    if (!any_eligible) {
        err = "no compatible execution slot";
        return false;
    }

    while (true) {
        if (cancelled && cancelled()) {
            err = "cancelled while waiting for a slot";
            return false;
        }
        int best = -1;
        int best_score = -1;
        for (size_t i = 0; i < entries_.size(); ++i) {
            const Entry & entry = entries_[i];
            if (!eligible(entry, request)) continue;
            if (entry.in_use >= std::max(1, entry.info.capacity)) continue;
            const int s = score(entry, request);
            if (s > best_score) {
                best_score = s;
                best = (int) i;
            }
        }
        if (best >= 0) {
            Entry & entry = entries_[(size_t) best];
            ++entry.in_use;
            lease.id = entry.info.id;
            lease.index = best;
            lease.endpoint = entry.endpoint;
            err.clear();
            return true;
        }
        cv_.wait_for(lock, std::chrono::milliseconds(50));
    }
}

void SlotPool::release(const SlotLease & lease) {
    std::lock_guard<std::mutex> lock(mu_);
    if (lease.index < 0 || (size_t) lease.index >= entries_.size()) {
        return;
    }
    Entry & entry = entries_[(size_t) lease.index];
    if (entry.info.id != lease.id || entry.in_use <= 0) {
        return;
    }
    --entry.in_use;
    cv_.notify_all();
}

void SlotPool::cancel(const core::TaskId & task_id) {
    std::vector<std::shared_ptr<core::AgentEndpoint>> endpoints;
    {
        std::lock_guard<std::mutex> lock(mu_);
        endpoints.reserve(entries_.size());
        for (const auto & entry : entries_) {
            endpoints.push_back(entry.endpoint);
        }
    }
    for (const auto & endpoint : endpoints) {
        if (endpoint) {
            endpoint->cancel(task_id);
        }
    }
}

std::vector<core::SlotInfo> SlotPool::list() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<core::SlotInfo> out;
    out.reserve(entries_.size());
    for (const auto & entry : entries_) {
        core::SlotInfo info = entry.info;
        info.in_use = entry.in_use;
        out.push_back(std::move(info));
    }
    return out;
}

size_t SlotPool::size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return entries_.size();
}

} // namespace runtime

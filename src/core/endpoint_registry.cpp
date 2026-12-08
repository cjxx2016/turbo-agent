#include "endpoint_registry.h"

#include <utility>

namespace core {

void EndpointRegistry::add(std::shared_ptr<AgentEndpoint> endpoint) {
    if (!endpoint) {
        return;
    }
    const AgentId id = endpoint->info().id;
    if (id.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mu_);
    endpoints_[id] = std::move(endpoint);
}

void EndpointRegistry::remove(const AgentId & id) {
    std::lock_guard<std::mutex> lock(mu_);
    endpoints_.erase(id);
}

std::shared_ptr<AgentEndpoint> EndpointRegistry::get(const AgentId & id) const {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = endpoints_.find(id);
    return it == endpoints_.end() ? nullptr : it->second;
}

std::vector<AgentInfo> EndpointRegistry::list() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<AgentInfo> out;
    out.reserve(endpoints_.size());
    for (const auto & kv : endpoints_) {
        out.push_back(kv.second->info());
    }
    return out;
}

size_t EndpointRegistry::size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return endpoints_.size();
}

} // namespace core

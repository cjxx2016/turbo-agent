#pragma once

// Named endpoint catalog. The orchestrator depends on this interface; the
// concrete local/process/http adapters are registered by the composition root.

#include "contract.h"

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace core {

class EndpointRegistry {
public:
    void add(std::shared_ptr<AgentEndpoint> endpoint);
    void remove(const AgentId & id);
    std::shared_ptr<AgentEndpoint> get(const AgentId & id) const;
    std::vector<AgentInfo> list() const;
    size_t size() const;

private:
    mutable std::mutex mu_;
    std::unordered_map<AgentId, std::shared_ptr<AgentEndpoint>> endpoints_;
};

} // namespace core

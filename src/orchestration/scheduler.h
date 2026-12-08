#pragma once

#include "../core/endpoint_registry.h"

#include <string>

namespace orchestration {

struct ScheduleNeed {
    bool tools = false;
    bool vision = false;
    int context_limit = 0;
    std::string preferred;
};

class Scheduler {
public:
    virtual ~Scheduler() = default;
    // Returns an endpoint id, or empty when no endpoint matches.
    virtual std::string choose(const ScheduleNeed & need,
                               const core::EndpointRegistry & endpoints) = 0;
};

class CapabilityScheduler : public Scheduler {
public:
    std::string choose(const ScheduleNeed & need,
                       const core::EndpointRegistry & endpoints) override {
        if (!need.preferred.empty() && endpoints.get(need.preferred)) {
            return need.preferred;
        }
        for (const auto & info : endpoints.list()) {
            if (need.tools && !info.caps.tools) {
                continue;
            }
            if (need.vision && !info.caps.vision) {
                continue;
            }
            if (need.context_limit > 0 && info.caps.context_limit > 0 &&
                info.caps.context_limit < need.context_limit) {
                continue;
            }
            return info.id;
        }
        return {};
    }
};

} // namespace orchestration

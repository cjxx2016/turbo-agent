#pragma once

// Thread-safe fan-out for semantic agent events.
//
// Subscribers are presentation projections, audit logs or tests. Publisher
// failures in a subscriber are swallowed so a broken view can never abort an
// agent loop.

#include "contract.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace core {

class EventBus {
public:
    using Handler = std::function<void(const Event &)>;
    using Subscription = uint64_t;

    Subscription subscribe(Handler handler);
    void unsubscribe(Subscription id);
    void publish(const Event & event);
    size_t subscriber_count() const;

private:
    mutable std::mutex mu_;
    std::unordered_map<Subscription, Handler> handlers_;
    Subscription next_ = 1;
};

} // namespace core

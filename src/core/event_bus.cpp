#include "event_bus.h"

#include <utility>

namespace core {

EventBus::Subscription EventBus::subscribe(Handler handler) {
    std::lock_guard<std::mutex> lock(mu_);
    const Subscription id = next_++;
    handlers_.emplace(id, std::move(handler));
    return id;
}

void EventBus::unsubscribe(Subscription id) {
    std::lock_guard<std::mutex> lock(mu_);
    handlers_.erase(id);
}

void EventBus::publish(const Event & event) {
    std::vector<Handler> handlers;
    {
        std::lock_guard<std::mutex> lock(mu_);
        handlers.reserve(handlers_.size());
        for (const auto & kv : handlers_) {
            handlers.push_back(kv.second);
        }
    }
    for (const auto & handler : handlers) {
        try {
            handler(event);
        } catch (...) {
            // a projection must not be able to break the producer
        }
    }
}

size_t EventBus::subscriber_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return handlers_.size();
}

} // namespace core

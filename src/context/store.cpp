#include "store.h"

namespace context {

Manager * Store::get_or_create(const std::string & id, const std::string & session_dir) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = managers_.find(id);
    if (it != managers_.end()) {
        return it->second.get();
    }
    auto manager = std::make_unique<Manager>(session_dir);
    Manager * raw = manager.get();
    managers_.emplace(id, std::move(manager));
    return raw;
}

Manager * Store::find(const std::string & id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = managers_.find(id);
    return it == managers_.end() ? nullptr : it->second.get();
}

void Store::erase(const std::string & id) {
    std::lock_guard<std::mutex> lock(mu_);
    managers_.erase(id);
}

std::vector<std::string> Store::ids() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> out;
    out.reserve(managers_.size());
    for (const auto & kv : managers_) {
        out.push_back(kv.first);
    }
    return out;
}

size_t Store::size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return managers_.size();
}

} // namespace context

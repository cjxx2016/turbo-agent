#pragma once

// Session/context store: contexts are addressed by id and can be bound to any
// endpoint/task. The store owns their lifetime; an Agent only holds a pointer.

#include "../context.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace context {

class Store {
public:
    // Create a context on first use. `session_dir` is used only on creation.
    Manager * get_or_create(const std::string & id, const std::string & session_dir);
    Manager * find(const std::string & id);
    void erase(const std::string & id);
    std::vector<std::string> ids() const;
    size_t size() const;

private:
    mutable std::mutex mu_;
    std::map<std::string, std::unique_ptr<Manager>> managers_;
};

} // namespace context

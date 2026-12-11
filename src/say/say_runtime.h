#pragma once

// Say runtime facade. NLSay itself is compiled in a C++20 static library and
// deliberately kept behind this pimpl so the existing C++17 shell and runtime
// do not need to include the interpreter headers.

#include "../json.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace say {

struct SlotInfo {
    std::string id;
    std::string kind; // native | local | remote | process | ...
};

// Runs one prompt through a real AI slot. Empty err means success.
using SlotRunner = std::function<std::string(const std::string & prompt,
                                             std::string & err)>;

class Runtime {
public:
    Runtime();
    ~Runtime();
    Runtime(const Runtime &) = delete;
    Runtime & operator=(const Runtime &) = delete;

    void add_slot(std::string id, std::string kind, SlotRunner runner);
    std::vector<SlotInfo> slots() const;

    // Load one independent agent script. `source` may be empty when `path`
    // points at an existing file. The agent gets its own BasicEnvironment
    // context tree and its own NLSay Script instance.
    bool add_agent(std::string id, std::string source, std::string path,
                   std::string & err, std::string preferred_slot = {});
    bool reload_agent(const std::string & id, const std::string & source,
                      std::string & err);
    bool reload_agent_file(const std::string & id, std::string & err);
    bool has_agent(const std::string & id) const;
    std::vector<std::string> agents() const;

    // Execute the agent's start(prompt) function synchronously. Throws
    // std::runtime_error on script/slot failure.
    std::string run_agent(const std::string & id, const std::string & prompt);

    void set_event_sink(std::function<void(const nlohmann::json &)> sink);
    void cancel();
    void reset_cancel();
    bool cancelled() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace say

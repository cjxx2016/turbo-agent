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
    nlohmann::json caps = nlohmann::json::object();
};

struct SlotStatus {
    std::string id;
    std::string kind;
    std::string owner;
    std::string context;
    bool busy = false;
    int priority = 0;
    nlohmann::json caps = nlohmann::json::object();
};

// Runs one prompt through a real AI slot. Empty err means success. The agent
// id lets a local slot select the agent's workspace; the context is the
// agent's active NLSay context, so a local slot can keep one model session per
// agent context. Remote slots may ignore both.
using SlotRunner = std::function<std::string(const std::string & agent_id,
                                             const std::string & context,
                                             const std::string & prompt,
                                             std::string & err)>;
using SimpleSlotRunner = std::function<std::string(const std::string & prompt,
                                                   std::string & err)>;

// Fixed host interfaces exposed to scripts as host_call(name, ...). Arguments
// and the return value cross the boundary as JSON.
using HostJson = std::function<nlohmann::json(const nlohmann::json & args)>;

class Runtime {
public:
    Runtime();
    ~Runtime();
    Runtime(const Runtime &) = delete;
    Runtime & operator=(const Runtime &) = delete;

    void add_slot(std::string id, std::string kind, SlotRunner runner);
    void add_slot(std::string id, std::string kind, SimpleSlotRunner runner);
    void add_slot(std::string id, std::string kind, nlohmann::json caps,
                  SlotRunner runner);
    // Dynamic slot lifecycle. `remove_slot` drains the current owner by
    // default; pass caller_agent to detect self-removal (which would deadlock).
    bool remove_slot(const std::string & id, bool drain, std::string & err,
                     const std::string & caller_agent = {});
    std::vector<SlotInfo> slots() const;
    std::vector<SlotStatus> slot_status() const;

    // Load one independent agent script. `source` may be empty when `path`
    // points at an existing file. The agent gets its own BasicEnvironment
    // context tree and its own NLSay Script instance.
    bool add_agent(std::string id, std::string source, std::string path,
                   std::string & err, std::string preferred_slot = {});
    bool reload_agent(const std::string & id, const std::string & source,
                      std::string & err);
    bool reload_agent_file(const std::string & id, std::string & err);
    bool remove_agent(const std::string & id, bool drain, std::string & err);
    bool has_agent(const std::string & id) const;
    std::vector<std::string> agents() const;

    // Execute the agent's start(prompt) function synchronously. Throws
    // std::runtime_error on script/slot failure.
    std::string run_agent(const std::string & id, const std::string & prompt);

    void set_event_sink(std::function<void(const nlohmann::json &)> sink);
    void bind_host(std::string name, HostJson fn);
    void cancel();
    void reset_cancel();
    bool cancelled() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace say

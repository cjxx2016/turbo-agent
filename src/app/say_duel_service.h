#pragma once

// Scripted duel service. The runtime owns the slots and agents; this service
// only supplies fixed, policy-free interfaces: project bootstrap, workspace
// allocation/sync/reset, candidate diff/promote/status, script templates, and
// small string utilities. Every orchestration decision lives in the NL scripts.

#include "../say/say_runtime.h"

#include <atomic>
#include <memory>
#include <string>
#include <thread>

namespace app {

class DuelProject;

class SayDuelService {
public:
    SayDuelService(say::Runtime & runtime,
                   std::string script_dir = "scripts/duel",
                   std::string run_dir = ".turbo-agent/say-duel",
                   int tick_ms = 5000,
                   DuelProject * project = nullptr);
    ~SayDuelService();

    bool load(std::string & err);
    bool submit(const std::string & input, std::string & out, std::string & err);
    void tick_once();
    void start();
    void stop();

    bool loaded() const;
    const std::string & run_dir() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

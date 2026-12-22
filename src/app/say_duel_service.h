#pragma once

// Scripted duel service. The runtime owns the slots and agents; this service
// only supplies fixed, policy-free interfaces: project bootstrap, workspace
// allocation/sync/reset, candidate diff/promote/status, script templates, and
// small string utilities. Every orchestration decision lives in the NL scripts.

#include "../runtime/slot_manager.h"
#include "../say/say_runtime.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace app {

class DuelProject;
class BlueprintStore;

class SayDuelService {
public:
    SayDuelService(say::Runtime & runtime,
                   std::string script_dir = "scripts/duel",
                   std::string run_dir = ".turbo-agent/say-duel",
                   int tick_ms = 5000,
                   DuelProject * project = nullptr,
                   BlueprintStore * blueprint = nullptr);
    ~SayDuelService();

    bool load(std::string & err);
    bool submit(const std::string & input, std::string & out, std::string & err);
    void tick_once();
    void start();
    void stop();

    bool loaded() const;
    const std::string & run_dir() const;

    // Generic slot factory. The service only forwards a JSON SlotSpec; the
    // composition root decides whether to build a local, network or process
    // runner. Policy remains in the NL script.
    using SlotFactory =
        std::function<bool(const nlohmann::json &, std::string &)>;
    void set_slot_factory(SlotFactory factory);
    // Optional endpoint registry exposed to scripts as manager_query /
    // manager_state / manager_acquire / manager_release (capability-tier
    // slot requests). The manager must outlive the service.
    void set_slot_manager(std::shared_ptr<runtime::SlotManager> manager);
    // Operator adjustment message for a specific agent, consumed by the
    // developer script at the start of its next iteration.
    void push_node_message(const std::string & agent_id, const std::string & text);
    // 0 means run until cancelled; positive values stop after that many
    // consecutive batches without a mainline update.
    void set_idle_limit(int limit);
    // 0 = infinite (default); positive values stop after that many batches.
    void set_max_rounds(int limit);
    // 0 = infinite; positive values stop after that many successful CAS.
    void set_target_promotions(int limit);
    // Model-visible context budget (tokens) exposed to NL scripts via
    // context_budget(); 0 means unknown/legacy defaults.
    void set_context_budget(int tokens);
    nlohmann::json requirements_state() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

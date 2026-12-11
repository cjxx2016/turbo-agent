#pragma once

// Shell-level execution mode switch. Normal input goes to the existing
// TaskExecutor; when /power selects the 3-slot iteration mode, input is routed
// to the scripted assistant/dev duel instead.

#include "task_executor.h"
#include "say_duel_runtime.h"

#include <memory>
#include <string>
#include <vector>

namespace app {

class ModeTaskExecutor : public TaskExecutor {
public:
    ModeTaskExecutor(TaskExecutor & normal, AgentConfig slot_base);
    ~ModeTaskExecutor() override;

    std::string run(const std::string & prompt) override;
    void cancel() override;

    // Preflight without touching the server: target must be a local git repo
    // with at least one commit.
    static bool validate_repo(const std::string & repo, std::string & err);
    bool enter_duel(const std::string & repo, const AgentConfig & slot_base,
                    const std::vector<std::string> & gates, int tick_ms,
                    std::string & err);
    bool leave_duel();
    bool duel_active() const;
    std::string duel_repo() const;

    void set_event_sink(std::function<void(const nlohmann::json &)> sink);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

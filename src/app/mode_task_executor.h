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

    // The target may be empty, non-git, or a git repo without commits: the
    // assistant script bootstraps it on the first input.
    bool enter_duel(const std::string & repo, const AgentConfig & slot_base,
                    const std::vector<std::string> & gates, int tick_ms,
                    std::string & err, int developer_count = 0);
    bool leave_duel();
    void set_duel_idle_limit(int limit);
    void set_duel_slots(int slots);
    void set_duel_developers(int developers);
    int duel_slots() const;
    int duel_developers() const;
    bool duel_active() const;
    std::string duel_repo() const;
    bool open_web_console(std::string & url, std::string & err);
    void stop_web_console();

    void set_event_sink(std::function<void(const nlohmann::json &)> sink);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

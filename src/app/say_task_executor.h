#pragma once

// Say-backed shell executor. It wraps the existing TaskExecutor as the
// "native" slot operation and drives a NLSay script as the default agent flow.
// The default script calls that operation once, so the visible behavior is the
// same as the pre-Say shell; editing the script changes the flow, not the
// native agent loop.

#include "task_executor.h"

#include <functional>
#include <memory>
#include <string>

namespace app {

class SayTaskExecutor : public TaskExecutor {
public:
    // `script_path` empty means TURBO_SAY_SCRIPT, then
    // <exe_dir>/scripts/default_agent.nl, then <cwd>/scripts/default_agent.nl;
    // if none exists, a built-in default script is used.
    explicit SayTaskExecutor(TaskExecutor & base, std::string script_path = {});
    ~SayTaskExecutor() override;

    std::string run(const std::string & prompt) override;
    void cancel() override;

    bool reload(std::string & err);
    // Replace the default agent's NL source (console assistant flow edits).
    bool set_script_source(const std::string & source, std::string & err);
    // Forward NLSay runtime events (step/log/...) to the blueprint observer.
    void set_event_sink(std::function<void(const nlohmann::json &)> sink);
    bool active() const;
    const std::string & script_path() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

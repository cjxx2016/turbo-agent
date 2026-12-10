// harness2 workflow entry for one user task.

#include "agent.h"
#include "agent_internal.h"
#include "harness2.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

using namespace agent_detail;

std::string Agent::run_harness2_task(const std::string & user_text) {
    fast_stop_.store(false);
    round_auto_ = false;
    {
        std::lock_guard<std::mutex> lock(fast_text_mu_);
        fast_text_.clear();
    }
    std::unique_ptr<FastPreview> fast_preview = start_fast_preview(user_text, false);
    if (fast_preview) {
        fast_preview->wait(cfg.fast_wait_ms);
    }
    if (const std::string final_text = fast_final_text(); !final_text.empty()) {
        history.push_back({{"role", "user"}, {"content", user_text}});
        history.push_back({{"role", "assistant"}, {"content", final_text}});
        persist_session();
        return final_text;
    }
    // Internal rollouts are quiet already; this also prevents a fallback through
    // agent.run_task() from launching a duplicate preview for the same input.
    const bool fast_was_enabled = cfg.fast_reply_enabled;
    cfg.fast_reply_enabled = false;
    struct FastSettingGuard {
        AgentConfig & cfg;
        bool enabled;
        ~FastSettingGuard() { cfg.fast_reply_enabled = enabled; }
    } fast_setting{cfg, fast_was_enabled};

    h2::H2Options opt;
    opt.k = cfg.harness_k;
    opt.mode = cfg.h2_mode;
    opt.domain = cfg.h2_domain;
    opt.task_id = cfg.h2_task_id;
    ctx_->note_user_message(user_text);
    try {
        const std::string result = h2::run(*this, user_text, opt);
        persist_session();
        return result;
    } catch (...) {
        persist_session();
        throw;
    }
}

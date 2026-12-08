#pragma once

// Historical line-oriented output. This is the default observer and keeps the
// behaviour of the original turbo-agent console: streamed text on stdout,
// tool calls and diagnostics on stderr, dimmed reasoning.

#include "observer.h"

#include <cstdio>
#include <string>

class PlainObserver : public AgentObserver {
public:
    void on_fast_reply_delta(const std::string & text) override;
    void on_fast_reply(const std::string & text) override;
    void on_reasoning_delta(const std::string & text) override;
    void on_content_delta(const std::string & text) override;
    void on_chat_end(const std::string & finish_reason,
                     int prompt_tokens, int completion_tokens) override;

    void on_tool_round_start() override;
    void on_tool_call(const std::string & name, const std::string & args_brief) override;
    void on_tool_result(const std::string & name, size_t bytes,
                        int64_t elapsed_ms, bool ok) override;
    void on_file_diff(const diff::FileDiff & diff) override;

    void on_notice(NoticeLevel level, const std::string & text) override;

private:
    bool in_reasoning_ = false;
    bool fast_active_ = false;
    std::string fast_text_;
};

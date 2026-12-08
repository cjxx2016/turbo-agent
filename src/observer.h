#pragma once

// Display-only observer interface.
//
// The agent core emits progress events through this interface. It owns no
// rendering policy: the plain observer reproduces the historical console
// output, while the TUI observer drives the interactive screen. Agent logic,
// tool execution and protocol handling never depend on a particular observer.
//
// Task/chat/tool callbacks run on the agent thread; on_fast_reply may run on the
// preview thread. Implementations must either render synchronously with suitable
// standard-I/O locking or enqueue events for their own renderer. Callbacks must
// not throw.

#include "diff.h"

#include <cstddef>
#include <cstdint>
#include <string>

enum class NoticeLevel {
    Debug,
    Info,
    Warn,
    Error,
};

class AgentObserver {
public:
    virtual ~AgentObserver() = default;

    // task lifecycle -----------------------------------------------------
    virtual void on_task_start(const std::string & /*user_text*/) {}
    virtual void on_task_end() {}
    // Ephemeral preview for the current input; never persisted as agent history.
    // delta is streamed while the structured decision is still being parsed;
    // the final callback carries the complete display text.
    virtual void on_fast_reply_delta(const std::string & /*text*/) {}
    virtual void on_fast_reply(const std::string & /*text*/) {}

    // one streaming chat completion --------------------------------------
    virtual void on_chat_start(int /*iteration*/, int /*prompt_tokens_est*/) {}
    virtual void on_first_token() {}
    virtual void on_reasoning_delta(const std::string & /*utf8*/) {}
    virtual void on_content_delta(const std::string & /*utf8*/) {}
    virtual void on_chat_end(const std::string & /*finish_reason*/,
                             int /*prompt_tokens*/, int /*completion_tokens*/) {}

    // tools ---------------------------------------------------------------
    virtual void on_tool_round_start() {}
    virtual void on_tool_call(const std::string & /*name*/, const std::string & /*args_brief*/) {}
    virtual void on_tool_result(const std::string & /*name*/, size_t /*bytes*/,
                                int64_t /*elapsed_ms*/, bool /*ok*/) {}
    virtual void on_file_diff(const diff::FileDiff & /*diff*/) {}
    virtual void on_todos(const std::string & /*rendered*/) {}

    // diagnostics ---------------------------------------------------------
    // `text` is already formatted for display (no trailing newline required).
    virtual void on_notice(NoticeLevel /*level*/, const std::string & /*text*/) {}
};

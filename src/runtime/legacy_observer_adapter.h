#pragma once

// Compatibility bridge: the existing Agent emits AgentObserver callbacks.
// This adapter turns them into semantic core::Event values and, when present,
// forwards the same callbacks to a legacy renderer (PlainObserver / AgentUi).
//
// The bridge is the compatibility seam for the existing Agent loop. New
// endpoints can emit core::Event directly; this adapter keeps the old observer
// interface usable for renderers that still consume it.

#include "../core/contract.h"
#include "../observer.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace runtime {

class LegacyObserverAdapter : public AgentObserver {
public:
    LegacyObserverAdapter(core::Task task, core::EventSink sink,
                          AgentObserver * legacy = nullptr);

    // Terminal event emitted by the endpoint after Agent::run_task returns.
    void emit_task_finished(const core::Result & result);

    void on_task_start(const std::string & user_text) override;
    void on_task_end() override;
    void on_fast_reply_delta(const std::string & text) override;
    void on_fast_reply(const std::string & text) override;
    void on_chat_start(int iteration, int prompt_tokens_est) override;
    void on_first_token() override;
    void on_reasoning_delta(const std::string & text) override;
    void on_content_delta(const std::string & text) override;
    void on_chat_end(const std::string & finish_reason,
                     int prompt_tokens, int completion_tokens) override;
    void on_tool_round_start() override;
    void on_tool_call(const std::string & name, const std::string & args_brief) override;
    void on_tool_result(const std::string & name, size_t bytes,
                        int64_t elapsed_ms, bool ok) override;
    void on_file_diff(const diff::FileDiff & d) override;
    void on_todos(const std::string & rendered) override;
    void on_notice(NoticeLevel level, const std::string & text) override;

private:
    void emit(core::EventKind kind, nlohmann::json payload,
              std::vector<std::string> tags = {});
    void forward_legacy(const std::function<void()> & fn);

    core::Task task_;
    core::EventSink sink_;
    AgentObserver * legacy_ = nullptr;
    std::mutex mu_;
    int64_t seq_ = 0;
};

} // namespace runtime

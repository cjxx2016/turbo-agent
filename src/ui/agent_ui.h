#pragma once

// Interactive TUI controller. It implements AgentObserver (events are queued
// to a render thread), owns the input thread and the server-health monitor,
// and exposes a blocking read_line() for the REPL. The agent core knows
// nothing about this class beyond the observer interface.

#include "../core/approval.h"
#include "../json.hpp"
#include "../observer.h"
#include "../presentation/view_model.h"
#include "keys.h"
#include "line_editor.h"
#include "screen.h"
#include "terminal.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ui {

struct AgentUiOptions {
    std::string host = "127.0.0.1";
    int port = 9001;
    std::string model;
    std::string cwd;
    std::string server_log;
    std::string history_file;
    int n_ctx = 0;
    std::string initial_effort = "high";
    std::string initial_power = "daily";
    std::string initial_approval = "auto";
    bool color = true;
    int initial_server_health = 0;
};

class AgentUi : public AgentObserver {
public:
    explicit AgentUi(AgentUiOptions options);
    ~AgentUi() override;

    // enter the console, start the render/input/health threads
    bool start(std::string & err);
    void stop();

    // blocks until a line is submitted (or the user exits)
    bool read_line(std::string & line);
    // Thread-safe programmatic input (web main conversation): echoes the text
    // and queues it exactly like pressing Enter in the console.
    bool enqueue_input(const std::string & text);
    bool exit_requested() const { return exit_.load(); }
    void request_exit();

    // echo a task shown in one-shot mode (REPL submissions echo themselves)
    // Echo a submitted task into the transcript (one-shot mode).
    void echo_user(const std::string & text);
    // Print a client-side message; error selects the error colour.
    void show_system(const std::string & text, bool error = false);

    // helpers for slash commands
    // Update the displayed reasoning-effort level.
    void set_effort(const std::string & level);
    // Update the displayed server mode after /power.
    void set_power(const std::string & mode);
    // Update the selected approval mode after /approval.
    void set_approval_mode(const std::string & mode);
    // Update the context size shown in the status line.
    void set_context(int n_ctx);
    // Clear the visible transcript when switching conversations.
    void clear_transcript();
    // Ask the render thread for visible text and put it on the clipboard.
    std::string copy_transcript();
    // Thread-safe snapshot of the visible console transcript (no clipboard
    // side effect). Used by the always-available web console.
    std::string transcript_text();
    // Metadata displayed by the web console (model/context/power/...).
    void set_console_meta(const nlohmann::json & meta);
    nlohmann::json console_meta() const;
    // Return the last N lines of the server log (arg optional).
    std::string server_log_tail(const std::string & arg) const;
    // Multi-line server/session summary for /status.
    std::string status_text() const;
    // Expand/collapse the current reasoning block; returns a short notice.
    std::string toggle_thinking();

    // wait until queued display events have been processed
    void wait_drained(int timeout_ms = 600);

    // Blocking approval prompt used by the agent thread. Input is handled by
    // the input thread (y/a/n), rendering by the render thread. The shell only
    // knows the core approval contract, never the policy implementation.
    core::ApprovalDecision request_approval(const core::ApprovalRequest & req);

    // Called by Ctrl+C while a task is running; the agent aborts its current
    // streamed request / child process at the next check.
    void set_cancel_handler(std::function<void()> handler);

    // Ctrl+G: open the always-available blueprint web console. Returns the
    // message shown in the transcript.
    void set_web_console_handler(std::function<std::string()> handler);

    // ViewModel path: the shell renders only this read model. It does not know
    // which endpoint produced it or how that endpoint was implemented.
    void consume_view_model(const presentation::ViewModel & model);

    // AgentObserver -------------------------------------------------------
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
    void on_tool_call(const std::string & name, const std::string & args_brief) override;
    void on_tool_result(const std::string & name, size_t bytes,
                        int64_t elapsed_ms, bool ok) override;
    void on_file_diff(const diff::FileDiff & diff) override;
    void on_notice(NoticeLevel level, const std::string & text) override;
    void on_todos(const std::string & rendered) override;

private:
    struct Event {
        enum class Type {
            TaskStart, TaskEnd, FastReply, ChatStart, FirstToken, Reasoning, Content, ChatEnd,
            ToolCall, ToolResult, FileDiff, Notice, Todos, System, EchoUser, Key,
            ToggleThinking, EffortChanged, PowerChanged, ApprovalModeChanged,
            ContextChanged, ClearTranscript,
            ViewModel, FastReplyDelta,
            Approval, ApprovalDone, Copy, Exit, Flush
        };
        Type type = Type::Flush;
        std::string a;
        std::string b;
        int n = 0;
        int m = 0;
        int64_t t = 0;
        bool flag = false;
        NoticeLevel level = NoticeLevel::Info;
        KeyEvent key;
        std::shared_ptr<const diff::FileDiff> diff;
        std::shared_ptr<const presentation::ViewModel> view_model;
    };

    void post(Event ev);
    void input_loop();
    void render_loop();
    void health_loop();

    void handle_event(const Event & ev);
    void render_view_model(const presentation::ViewModel & model);
    void handle_key(const KeyEvent & key);
    void handle_mouse(const KeyEvent & key);
    void resolve_approval(core::ApprovalDecision decision);
    void submit();
    void toggle_thinking_impl();
    void refresh_menu();
    void sync_input();
    void tick();
    bool server_log_active(int seconds) const;
    void update_snapshot();
    void echo_user_impl(const std::string & text);
    void load_history();
    void save_history() const;
    void after_edit();
    void on_text_changed();

    void set_phase(StatusModel::Phase phase);
    StatusModel build_status() const;

    AgentUiOptions opt_;
    Terminal term_;
    Screen screen_;
    LineEditor editor_;

    std::thread input_thread_;
    std::thread render_thread_;
    std::thread health_thread_;

    std::atomic<bool> running_{false};
    std::atomic<bool> started_{false};
    std::atomic<bool> exit_{false};
    std::atomic<int> health_{0};
    std::atomic<bool> server_busy_{false};
    HANDLE stop_event_ = nullptr;

    std::mutex q_mu_;
    std::condition_variable q_cv_;
    std::deque<Event> queue_;
    std::atomic<int> pending_events_{0};

    std::mutex drain_mu_;
    std::condition_variable drain_cv_;

    std::mutex sub_mu_;
    std::condition_variable sub_cv_;
    std::deque<std::string> submitted_;
    std::atomic<int> queued_{0};

    std::mutex health_mu_;
    std::condition_variable health_cv_;

    std::mutex approval_mu_;
    std::condition_variable approval_cv_;
    bool approval_pending_ = false;
    core::ApprovalDecision approval_decision_ = core::ApprovalDecision::Deny;
    core::ApprovalRequest approval_req_;
    std::function<void()> cancel_handler_;
    std::function<std::string()> web_console_handler_;

    std::mutex copy_mu_;
    std::condition_variable copy_cv_;
    bool copy_ready_ = false;
    std::string copy_text_;
    std::mutex copy_req_mu_;

    mutable std::mutex meta_mu_;
    nlohmann::json console_meta_ = nlohmann::json::object();

    // Render-thread transcript mirror for the web console; avoids posting a
    // Copy event (and blocking an HTTP worker) on every /api/state poll.
    mutable std::mutex transcript_mu_;
    std::string transcript_cache_;
    std::atomic<unsigned long long> transcript_generation_{1};
    unsigned long long transcript_rendered_generation_ = 0;
    void refresh_transcript_cache();

    mutable std::mutex snap_mu_;
    std::string snapshot_;

    // render-thread state ------------------------------------------------
    StatusModel::Phase phase_ = StatusModel::Phase::Idle;
    std::string tool_name_;
    int iteration_ = 0;
    int tool_count_ = 0;
    int last_prompt_ = 0;
    int last_completion_ = 0;
    double last_tps_ = 0.0;
    int total_completion_ = 0;
    double total_gen_seconds_ = 0.0;

    std::chrono::steady_clock::time_point phase_started_;
    std::chrono::steady_clock::time_point task_started_;
    std::chrono::steady_clock::time_point first_token_at_;
    std::chrono::steady_clock::time_point thinking_started_;
    std::chrono::steady_clock::time_point last_ctrl_c_;

    bool busy_ = false;
    bool first_token_seen_ = false;
    bool hint_waiting_shown_ = false;
    bool down_notified_ = false;
    bool loading_notified_ = false;
    bool task_had_error_ = false;
    bool task_cancelled_ = false;
    bool menu_suppressed_ = false;
    bool ctrl_c_pending_ = false;
    bool scrollbar_drag_ = false;

    struct LaneRenderState {
        size_t msg_index = 0;
        size_t msg_size = 0;
        std::string msg_kind;
        size_t tool_index = 0;
        std::vector<bool> tool_done;
        size_t artifact_index = 0;
        std::string state;
        bool started = false;
        bool ended = false;
    };
    std::map<std::string, LaneRenderState> vm_lanes_;
    size_t vm_live_preview_size_ = 0;

    MenuModel menu_;
    std::string effort_ = "high";
    std::string power_ = "daily";
    std::string approval_ = "auto";
    int last_health_ = 0;
    int last_queued_ = 0;
};

} // namespace ui

#pragma once

// agent core: OpenAI-compatible tool-calling loop against llama-server,
// with token-budget aware context management

#include "context.h"
#include "core/contract.h"
#include "http.h"
#include "image.h"
#include "json.hpp"
#include "observer.h"
#include "policy.h"
#include "tools.h"

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

struct AgentConfig {
    std::string host = "127.0.0.1";
    int port = 9001;
    std::string protocol = "openai";
    // Remote third-party API (kimi/deepseek/opencode/...). Empty/false = local
    // llama-server over plain http, the historical behaviour.
    std::string scheme = "http";   // http | https
    std::string base_path;         // API root, e.g. "/v1"; empty = "/v1", "/" = none
    std::string api_key;           // secret; never logged or persisted
    bool remote_api = false;       // omit llama-only request fields, skip /props probes
    std::string endpoint_id;       // slot-manager endpoint this config was derived from
    std::string skills_dir = ".turbo-agent/skills";
    std::string model = "qwen3-coder";
    double temperature = 0.2;
    std::string reasoning_effort = "high"; // off|low|high|xhigh, sent per request
    int max_tokens = 8192;
    bool max_tokens_explicit = false; // CLI/user override; otherwise derive from remote n_ctx
    int max_iters = 0;        // optional explicit tool-call cap; 0 = no count limit (time budget still applies)
    int max_task_seconds = 3600; // high time-cost safety limit; wrap up with feedback when reached (0 = unlimited)
    int max_resumes = 4;      // auto-continue rounds after a max_tokens truncation
    int token_budget = 16000; // compress history above this estimate
    bool token_budget_explicit = false; // CLI/user override; otherwise derive from remote n_ctx
    int keep_recent = 6;      // messages kept intact during compression
    int n_ctx = 0;            // per-slot context from /props, 0 = unknown
    int server_slot = -1;     // optional llama-server slot id to pin requests (KV cache reuse)
    ServerCaps caps;          // model/template capabilities from /props
    int cmd_timeout_s = 120;
    int harness_k = 1;
    std::string h2_mode = "parallel";  // "parallel" | "sequential"
    std::string h2_domain = "default";  // experience-library group
    std::string h2_task_id;             // evidence dir name, default timestamp
    bool verbose = false;
    bool tools_enabled = true; // selector sessions run without tools
    bool quiet = false;
    std::string approval_mode = "auto"; // auto | ask | yolo
    bool fast_reply_enabled = true; // context-aware, display-only preview on every user task
    int fast_wait_ms = 12000;       // let the preview use CPU before formal prefill
    std::string fast_host; // optional dedicated fast/coordination server
    int fast_port = 0;
    std::string sessions_dir; // empty = <workspace>/.turbo-agent/sessions
    std::string workspace;    // empty = process cwd at construction
    std::string power_override; // client execution mode (e.g. duel); empty = infer from server

    // Framework-level execution policy. Defaults preserve the historical
    // unrestricted behavior; a slot may override these fields per task.
    core::ToolPolicy tool_policy;
    nlohmann::json output_schema;       // null = no structured-output requirement
    bool response_format_enabled = false; // opt-in; some servers reject json_schema
    std::string system_prompt_append;   // role/protocol instructions for this task
    std::string wrapup_hint;            // protocol requirements appended to budget wrap-up
};

struct Agent {
    AgentConfig cfg;
    // Per-task tool state. It must not be shared with another Agent: cwd,
    // cancellation and checkpoints belong to this task/workspace.
    std::string workspace_;
    tools::CheckpointState checkpoint_;
    tools::Context tool_ctx_;
    // Modular context/session store. history/todos are stable aliases into
    // ctx_ so existing agent code and the harness can keep using them.
    std::unique_ptr<context::Manager> owned_ctx_;
    context::Manager * ctx_ = nullptr;
    std::vector<nlohmann::json> & history;
    std::string sys_prompt;
    nlohmann::json & todos;
    std::string last_finish_reason;      // "length" means output was truncated
    int prompt_tokens_measured = -1;     // server-reported prompt size of the last request
    int completion_tokens_measured = -1; // server-reported completion size of the last request

    // display-only observer; defaults to the historical plain output
    AgentObserver * observer = nullptr;
    void set_observer(AgentObserver * o) { observer = o ? o : default_observer_.get(); }

    // Safety approval (auto mode). The handler is supplied by the front end
    // (TUI or plain REPL) and runs on the agent thread.
    std::function<policy::Decision(const policy::Request &)> approval_handler;
    // Request cancellation of the current stream/child process.
    void cancel();
    bool cancelled() const { return cancel_flag_.load(); }
    // Restore files changed by the previous task; returns a human summary.
    bool undo_last(std::string & message);

    // Attach an image to the next task. Requires server-reported vision.
    bool attach_image(const std::string & path, std::string & err);
    size_t pending_image_count() const { return pending_images_.size(); }
    void clear_pending_images() { pending_images_.clear(); }

    // Current server lane inferred from n_ctx and slot count.
    std::string power_mode() const;
    bool vision_enabled() const;
    bool refresh_caps(std::string & err);

    // Prefill system prompt + tool schema into llama-server's prompt cache.
    // Runs in the background at interactive startup so the first user task
    // only pays for its own tokens.
    bool warmup();
    // Rebuild sys_prompt with a new operator/system prompt append (used by
    // the blueprint assistant node editor; apply between tasks).
    void set_system_prompt_append(const std::string & append);
    void build_system_prompt();

    // Fast, tool-free structured preview for every visible user task. A direct
    // answer marked final may skip a redundant formal request and is persisted
    // as the assistant answer; transient previews never enter formal history.
    struct FastResult {
        std::string text;
        std::string mode; // answer | ack | wait | step
        bool final = false;
        std::string error;
    };

    // Create an agent bound to cfg; loads prompts/skills/git context.
    // external_context=null owns a new context; otherwise the caller owns it
    // and can bind the same context to another endpoint/task later.
    explicit Agent(AgentConfig c, context::Manager * external_context = nullptr);

    // Run one user task to completion and return the final assistant text.
    std::string run_task(const std::string & user_text);
    // Run the recursive harness-refinement workflow for one task.
    std::string run_harness2_task(const std::string & user_text);

    // Reset to a fresh empty session (history, todos, pending images).
    void clear();
    // Persist/restore an explicit JSON session (compatibility path).
    bool save(const std::string & path, std::string & err) const;
    bool load(const std::string & path, std::string & err);

    // Session lifecycle: /new archives the current conversation and starts
    // a fresh one; /resume reloads a saved conversation.
    void new_session(const std::string & title, std::string & err);
    bool resume_session(const std::string & selector, std::string & err);
    std::string session_list_text(std::string & err) const;
    void persist_session();
    const context::SessionInfo & current_session() const { return ctx_->current(); }
    context::Manager & context() { return *ctx_; }
    const context::Manager & context() const { return *ctx_; }

    // Byte-based estimate of the full raw history.
    int estimate_tokens() const;
    // Token estimate of the view that will actually be sent now.
    int active_context_tokens() const;
    // Human summary: raw, selected view, and number of derived contexts.
    std::string context_summary() const;
    // List derived context metadata (method, max length, source range).
    std::string compression_list_text() const;
    // Summarize older history when it exceeds the context budget.
    void compact();

    ~Agent();

    // Low-level API client (health/caps/models).
    ApiClient & api() { return *api_; }
    // Render the current todo list as "[x] task" lines.
    std::string todo_render() const;

private:
    std::unique_ptr<ApiClient> api_;
    std::unique_ptr<AgentObserver> default_observer_;

    // one streaming chat completion; returns assistant message,
    // or discarded json on failure with err set; quiet hides streamed content
    nlohmann::json chat(bool with_tools, std::string & err, bool quiet = false,
                        bool raw_only = false);
    std::string execute_tool(const std::string & name, const nlohmann::json & args);

    // empty when allowed; otherwise the tool result text explaining the block
    std::string approval_gate(const std::string & name, const nlohmann::json & args);
    void log_approval(const policy::Request & req, const std::string & decision,
                      const std::string & detail);
    std::string budget_wrapup(std::string last_text);

    std::set<std::string> always_allowed_;
    // user chose [r]: auto-approve all confirmations for the current task
    bool round_auto_ = false;
    std::atomic<bool> cancel_flag_{false};
    std::vector<image::Attachment> pending_images_;
    std::vector<image::Attachment> tool_images_; // screenshots for the current round
    std::atomic<bool> fast_stop_{false};
    std::mutex fast_text_mu_;
    std::string fast_text_;
    std::atomic<ApiClient *> active_fast_api_{nullptr};

    struct FastPreview;
    std::unique_ptr<FastPreview> start_fast_preview(const std::string & text,
                                                     bool current_in_history);
    FastResult fast_reply_structured(const std::string & text, const std::string & context,
                                     const std::shared_ptr<std::atomic<bool>> & stop);
    std::string fast_context_snapshot(bool current_in_history) const;
    std::string fast_final_text();
    int tool_token_estimate() const;
    int model_context_budget() const;
};

std::string tool_call_summary(const nlohmann::json & msg);

// the base system prompt (template + workspace), without harness/skills
std::string base_system_prompt(const std::string & workspace);

// Connection options for an AgentConfig (local llama-server or remote API).
inline ApiOptions api_options_for(const AgentConfig & c) {
    ApiOptions o;
    o.scheme = c.scheme.empty() ? "http" : c.scheme;
    o.host = c.host;
    o.port = c.port;
    o.protocol = c.protocol;
    o.base_path = c.base_path;
    o.api_key = c.api_key;
    o.remote = c.remote_api;
    return o;
}

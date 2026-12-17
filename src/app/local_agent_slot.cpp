#include "local_agent_slot.h"

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace app {
namespace {

class SilentObserver : public AgentObserver {};

// Per-context turn budgets are resource management, not content policy: one
// long-lived synthesis/review context can otherwise spend an unbounded number
// of tool turns on the same files. Every agent can still choose any tool; the
// cap only makes the stage return to the script, which can inspect the result
// and ask for a focused continuation.
int context_iter_cap(const std::string & context) {
    auto prefix = [&](const char * value) {
        return context.rfind(value, 0) == 0;
    };
    if (prefix("work")) return 24;
    if (prefix("review")) return 10;
    if (prefix("eval-own") || prefix("eval-target")) return 10;
    if (prefix("eval-total")) return 3;
    if (prefix("mainline-merge-")) return 16;
    if (prefix("synthesize")) return 36;
    if (prefix("verify-")) return 24;
    if (prefix("compliance")) {
        // Compliance usually needs one targeted read of the candidate plus
        // its final verdict. The retry path is a text-only final decision.
        if (context.find("retry") != std::string::npos) return 2;
        return 8;
    }
    if (prefix("plan") || prefix("usergoal") || prefix("agentbar") ||
        prefix("requirements")) {
        return 3;
    }
    return 0;
}

} // namespace

LocalAgentSlot::LocalAgentSlot(AgentConfig base, WorkspaceResolver workspace_for)
    : base_(std::move(base)), workspace_for_(std::move(workspace_for)) {}

std::string LocalAgentSlot::run(const std::string & agent_id,
                                const std::string & context,
                                const std::string & prompt, std::string & err) {
    const std::string workspace =
        workspace_for_ ? workspace_for_(agent_id, context) : std::string();
    if (workspace.empty()) {
        err = "no workspace for agent: " + agent_id;
        return {};
    }
    const std::string session_id =
        context.empty() || context == "default"
            ? agent_id
            : agent_id + "@" + context;
    const std::string session_title =
        context.empty() || context == "default"
            ? agent_id
            : agent_id + " [" + context + "]";
    auto session = sessions_.get_or_create(session_id, session_title, base_,
                                           base_.sessions_dir, err);
    if (!session || !session->context) {
        if (err.empty()) err = "cannot create agent session: " + agent_id;
        return {};
    }

    std::lock_guard<std::mutex> session_lock(session->run_mu);
    AgentConfig cfg = base_;
    cfg.workspace = workspace;
    cfg.approval_mode = "yolo";
    cfg.fast_reply_enabled = false;
    cfg.quiet = true;
    cfg.tools_enabled = true;
    if (context.rfind("compliance", 0) == 0 &&
        context.find("retry") != std::string::npos) {
        cfg.tools_enabled = false;
    }
    if (context.rfind("eval-total", 0) == 0) {
        cfg.tools_enabled = false;
        cfg.wrapup_hint =
            "This is a total evaluation task. Reply with VERDICT=FULL_WIN, "
            "VERDICT=FULL_LOSS or VERDICT=MIXED, then SELF_ADVICE_BEGIN ... "
            "SELF_ADVICE_END.";
    } else if (context.rfind("eval-own", 0) == 0 ||
               context.rfind("eval-target", 0) == 0) {
        cfg.wrapup_hint =
            "This is an independent evaluation report task. End with the "
            "structured strengths/weaknesses/suggestions and evidence.";
    } else if (context.rfind("mainline-merge-", 0) == 0) {
        cfg.wrapup_hint =
            "This is a procedural mainline merge task. End with exactly "
            "MERGE=SUCCESS or MERGE=FAILED.";
    } else if (context.rfind("verify-decision", 0) == 0) {
        cfg.tools_enabled = false;
        cfg.wrapup_hint =
            "Reply with one short sentence and end with exactly VERDICT=KEEP or VERDICT=ROLLBACK.";
    } else if (context.rfind("verify-", 0) == 0) {
        cfg.wrapup_hint =
            "This is a VERIFY task. The PAIR_A_DIFF and PAIR_B_DIFF supplied in the prompt are the pair-candidate inspection input; use them and the evidence already gathered. End with exactly VERDICT=KEEP or VERDICT=ROLLBACK. "
            "If verification is genuinely incomplete, answer VERDICT=ROLLBACK; never KEEP without a pair comparison.";
    } else if (context.rfind("compliance", 0) == 0) {
        cfg.wrapup_hint =
            "This is a COMPLIANCE task. End with exactly VERDICT=PASS or VERDICT=REJECT. "
            "Only a concrete HARD requirement violation or missing deliverable is REJECT; "
            "absent runtime evidence alone is not a failure.";
    } else if (context.rfind("synthesize", 0) == 0) {
        cfg.wrapup_hint =
            "End with exactly SYNTHESIS=READY or SYNTHESIS=MAINLINE.";
    }
    const int cap = context_iter_cap(context);
    if (cap > 0) cfg.max_iters = std::min(cfg.max_iters, cap);

    try {
        Agent agent(cfg, session->context);
        SilentObserver observer;
        agent.set_observer(&observer);
        std::string answer = agent.run_task(prompt);
        err.clear();
        return answer;
    } catch (const std::exception & e) {
        err = e.what();
        return {};
    } catch (...) {
        err = "local agent slot failed";
        return {};
    }
}

} // namespace app

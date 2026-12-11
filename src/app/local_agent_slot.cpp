#include "local_agent_slot.h"

#include <mutex>
#include <stdexcept>
#include <utility>

namespace app {
namespace {

class SilentObserver : public AgentObserver {};

} // namespace

LocalAgentSlot::LocalAgentSlot(AgentConfig base, WorkspaceResolver workspace_for)
    : base_(std::move(base)), workspace_for_(std::move(workspace_for)) {}

std::string LocalAgentSlot::run(const std::string & agent_id,
                                const std::string & context,
                                const std::string & prompt, std::string & err) {
    const std::string workspace = workspace_for_ ? workspace_for_(agent_id)
                                                 : std::string();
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

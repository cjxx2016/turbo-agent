#include "agent_session.h"

#include <filesystem>

namespace runtime {

std::shared_ptr<AgentSession> AgentSessions::get_or_create(
    const std::string & agent_id, const std::string & context_id,
    const AgentConfig & base, const std::string & sessions_dir, std::string & err) {
    if (agent_id.empty()) {
        err = "agent id is required";
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(mu_);
    const auto existing = sessions_.find(agent_id);
    if (existing != sessions_.end()) {
        err.clear();
        return existing->second;
    }

    const std::string cid = context_id.empty() ? agent_id : context_id;
    std::string dir = sessions_dir;
    if (dir.empty()) {
        dir = base.sessions_dir;
    }
    if (dir.empty()) {
        dir = (std::filesystem::u8path(
            base.workspace.empty() ? std::string(".") : base.workspace) /
            ".turbo-agent" / "sessions").u8string();
    }

    context::Manager * ctx = contexts_.get_or_create(cid, dir);
    if (!ctx) {
        err = "cannot create context '" + cid + "'";
        return nullptr;
    }

    auto session = std::make_shared<AgentSession>();
    session->id = agent_id;
    session->context_id = cid;
    session->context = ctx;
    session->base = base;
    sessions_.emplace(agent_id, session);
    err.clear();
    return session;
}

std::shared_ptr<AgentSession> AgentSessions::find(const std::string & agent_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = sessions_.find(agent_id);
    return it == sessions_.end() ? nullptr : it->second;
}

std::vector<std::string> AgentSessions::ids() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> out;
    out.reserve(sessions_.size());
    for (const auto & kv : sessions_) {
        out.push_back(kv.first);
    }
    return out;
}

size_t AgentSessions::size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return sessions_.size();
}

} // namespace runtime

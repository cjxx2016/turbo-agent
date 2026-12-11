#pragma once

// Internal seams for the Agent implementation.
//
// agent.cpp is split into independent translation units:
//   agent.cpp         lifecycle, sessions, context queries, capabilities
//   agent_chat.cpp    one streaming request, tool execution, task loop
//   agent_fast.cpp    display-only fast preview
//   agent_harness.cpp the harness2 workflow entry
//   agent_util.cpp    prompt/schema and filesystem helpers shared by the above
//
// These helpers are not part of the public Agent API. Keep them here instead
// of growing agent.h; only declarations needed across the implementation
// units belong in this header.

#include "agent.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace agent_detail {

// streaming / schema helpers ------------------------------------------------
std::string extract_streaming_text(const std::string & json);
nlohmann::json build_tools_schema(bool include_vision,
                                  const core::ToolPolicy * policy = nullptr);
nlohmann::json build_anthropic_tools(bool include_vision,
                                     const core::ToolPolicy * policy = nullptr);
nlohmann::json build_anthropic_messages(
    const std::vector<nlohmann::json> & history, std::string & system);

// text helpers --------------------------------------------------------------
std::string brief(const std::string & s, size_t max_len);
std::string slurp(const std::string & path);
std::string lower_copy(std::string s);
std::string extract_inline_js(const std::string & html);
std::string syntax_report(const std::string & code);
std::string write_report(tools::Context & ctx, const std::string & path);
std::string get_str(const nlohmann::json & j, const char * key,
                    const std::string & dflt = "");
int64_t get_num(const nlohmann::json & j, const char * key, int64_t dflt = 0);
bool get_bool(const nlohmann::json & j, const char * key, bool dflt = false);
bool valid_skill_name(const std::string & name);
std::string available_skills(tools::Context & ctx, const std::string & root);
std::string trim_copy(const std::string & s);
int msg_tokens(const nlohmann::json & m);

// workspace / session paths -------------------------------------------------
std::string read_text(const std::filesystem::path & path);
std::string workspace_for_config(const AgentConfig & cfg);
std::string sessions_for_config(const AgentConfig & cfg);

} // namespace agent_detail

// The fast-preview handle is owned by Agent::run_task/run_harness2_task. Its
// definition lives here so both implementation units can wait for or release
// it without exposing it in the public agent.h surface.
struct Agent::FastPreview {
    std::future<void> future;
    std::shared_ptr<std::atomic<bool>> closed =
        std::make_shared<std::atomic<bool>>(false);

    void wait(int milliseconds) {
        if (future.valid() && milliseconds >= 0) {
            future.wait_for(std::chrono::milliseconds(milliseconds));
        }
    }

    void close() {
        closed->store(true);
        if (future.valid()) {
            try { (void) future.get(); } catch (...) {}
        }
    }

    ~FastPreview() { close(); }
};

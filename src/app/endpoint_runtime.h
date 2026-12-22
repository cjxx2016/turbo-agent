#pragma once

// Client-side bridge between the endpoint configuration file, the SlotManager
// and the rest of the app: loads endpoints at startup, probes local/remote
// services, converts an endpoint into an AgentConfig, and exposes the
// operations the web console needs (edit endpoint config, probe, restart/stop
// the local controllable server).

#include "../agent.h"
#include "../runtime/endpoint_config.h"
#include "../runtime/slot_manager.h"

#include <memory>
#include <string>

namespace app {

struct EndpointRuntime {
    std::shared_ptr<runtime::SlotManager> manager;
    std::string config_path;   // file that was loaded, or where edits are saved
    bool has_config_file = false;
};

// Find the endpoint config file: explicit path > TURBO_AGENT_ENDPOINTS >
// <repo>/.turbo-agent/endpoints.json > <cwd>/.turbo-agent/endpoints.json >
// <cwd>/endpoints.json > <exe dir>/endpoints.json. Returns "" when none exists.
std::string resolve_endpoint_config_path(const std::string & explicit_path,
                                         const std::string & repo_dir);

// Load the config file into `out.manager` (or seed one local endpoint from
// `base_cfg` when no file exists). The local endpoint is probed synchronously;
// remote endpoints are probed in the background. Returns false only when an
// existing config file is invalid.
bool init_endpoint_runtime(EndpointRuntime & out,
                           const std::string & explicit_path,
                           const std::string & repo_dir,
                           const AgentConfig & base_cfg,
                           int fallback_slots, std::string & err);

// Probe one endpoint and record the result in the SlotManager.
bool probe_endpoint(runtime::SlotManager & mgr, const std::string & id,
                    runtime::EndpointInfo & out, std::string & err);

// Probe enabled endpoints; local endpoints synchronously when requested and
// remote endpoints on a detached thread.
void probe_endpoints_async(std::shared_ptr<runtime::SlotManager> mgr,
                           bool local_sync);

// AgentConfig derived from an endpoint snapshot (connection, model, context
// clamp, budgets, tools/vision capabilities).
AgentConfig agent_config_for_endpoint(const AgentConfig & base,
                                      const runtime::EndpointInfo & info);

// Active endpoint lookup: explicit id, else the local endpoint, else the first
// enabled endpoint, else the first endpoint. Returns nullptr when empty.
const runtime::EndpointInfo * select_endpoint(const runtime::SlotManager & mgr,
                                              const std::string & id,
                                              runtime::EndpointInfo & storage);

// Web console operations. Each returns {"ok":bool, "error":string, ...}.
nlohmann::json save_endpoint_from_ui(EndpointRuntime & rt,
                                     const nlohmann::json & req);
nlohmann::json delete_endpoint_from_ui(EndpointRuntime & rt,
                                       const std::string & id);
nlohmann::json probe_endpoints_for_ui(EndpointRuntime & rt,
                                      const nlohmann::json & req);
nlohmann::json local_control_for_ui(EndpointRuntime & rt,
                                    const nlohmann::json & req);

} // namespace app

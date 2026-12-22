#pragma once

// Scripted-duel blueprint: a small, persisted node list (id/title/role/slot/
// endpoint/min_tier/prompt/NL script) plus global prompt variables and a
// localhost web console. The store is policy-free: the assistant script reads
// the nodes each batch and reloads their scripts; the web UI mutates the same
// list and changes take effect on the next batch.
//
// Prompts support {{var}} substitution (see docs/BLUEPRINT-WEB.md):
// node_prompt(id) returns the expanded text, node_prompt_raw(id) the template.

#include "../json.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace app {

struct BlueprintNode {
    std::string id;
    std::string title;
    std::string role;
    std::string slot;      // legacy local slot id ("s0"...), still honored
    std::string endpoint;  // explicit endpoint id; empty = auto
    int min_tier = 0;      // requested capability tier 1..5; 0 = any
    std::string description;
    std::string prompt;    // raw template, may contain {{var}}
    std::string script;
    bool custom_script = false;
    bool enabled = true;
    std::string run_mode = "parallel"; // parallel | sequential (advisory)
    std::vector<std::string> after;    // dependencies (advisory ordering)
    nlohmann::json caps = nlohmann::json::object();
    std::vector<std::string> requirements;
};

struct BlueprintVariable {
    std::string name;
    std::string value;
    std::string description;
};

class BlueprintStore {
public:
    BlueprintStore(std::string run_dir, std::string script_dir,
                   int developer_count = 0);
    ~BlueprintStore();

    bool load(std::string & err);
    // Configure how many standard developer nodes to create when the stored
    // blueprint is empty or consists only of the auto-generated dev1..devN
    // nodes. Call before load() when reusing a store across duel sessions.
    // 0 = console/blueprint mode: an empty blueprint stays empty (the page
    // shows only the real assistant node until the user adds nodes).
    void set_developer_count(int developer_count);
    nlohmann::json nodes_json() const;
    // True when at least one enabled developer node exists.
    bool has_enabled_nodes() const;
    // Main assistant node configuration (title + prompt template + editable
    // NLSay control-flow scripts for duel and console modes).
    nlohmann::json assistant_json() const;
    bool set_assistant(const nlohmann::json & req, std::string & err);
    // Custom duel assistant script saved in blueprint.json ("" = default file).
    std::string assistant_custom_script() const;
    // Effective console assistant script (custom or scripts/default_agent.nl).
    std::string console_assistant_script() const;
    bool has(const std::string & id) const;
    // Expanded prompt ({{var}} substituted). Scripts call this one.
    std::string node_prompt(const std::string & id) const;
    // Unexpanded template as typed by the user.
    std::string node_prompt_raw(const std::string & id) const;
    std::string node_script(const std::string & id) const;

    bool add_node(const nlohmann::json & req, std::string & err);
    bool update_node(const std::string & id, const nlohmann::json & req,
                     std::string & err);
    bool remove_node(const std::string & id, std::string & err);
    // New order of node ids; ids not listed keep their relative order at the end.
    bool reorder_nodes(const std::vector<std::string> & ids, std::string & err);

    // Global variables ({{name}}). set_variables replaces the whole list.
    nlohmann::json variables_json() const;
    bool set_variables(const nlohmann::json & list, std::string & err);

    // Built-in values: task, round, repo, mainline (node.* are per node).
    void set_builtin(const std::string & name, const std::string & value);
    nlohmann::json builtins_json() const;

    // Expand arbitrary text. `req` = {"id"?, "prompt"?, "node"?{overrides}}.
    // Returns {"expanded", "undefined":[...], "used":[...]}.
    nlohmann::json preview_prompt(const nlohmann::json & req) const;

    // Export / import ({"version","variables","nodes"}). Import upserts nodes
    // by id; `replace_variables` replaces the variable list instead of merging.
    nlohmann::json export_json() const;
    bool import_json(const nlohmann::json & doc, bool replace_variables,
                     nlohmann::json & report, std::string & err);

private:
    bool save_locked(std::string & err);
    std::string generate_script_locked(const std::string & id,
                                       const std::string & role) const;
    BlueprintNode * find_locked(const std::string & id);
    const BlueprintNode * find_locked(const std::string & id) const;
    bool apply_fields_locked(BlueprintNode & node, const nlohmann::json & req,
                             std::string & err) const;
    bool check_after_locked(const BlueprintNode & node, bool is_new,
                            std::string & err) const;
    std::string expand_locked(const std::string & text,
                              const BlueprintNode * node,
                              std::vector<std::string> * undefined,
                              std::vector<std::string> * used,
                              int depth) const;

    mutable std::mutex mu_;
    std::filesystem::path path_;
    std::string script_dir_;
    std::string template_;
    int developer_count_ = 0;
    std::vector<BlueprintNode> nodes_;
    std::string assistant_title_ = "Assistant";
    std::string assistant_prompt_;
    std::string assistant_script_;         // custom duel assistant NL script
    std::string console_script_;           // custom console assistant NL script
    std::string assistant_default_script_; // scripts/duel/assistant.nl
    std::string console_default_script_;   // scripts/default_agent.nl
    std::vector<BlueprintVariable> variables_;
    std::map<std::string, std::string> builtins_;
    bool loaded_ = false;
};

class BlueprintServer {
public:
    using StateFn = std::function<nlohmann::json()>;
    using AddFn =
        std::function<bool(const nlohmann::json &, std::string &)>;
    using UpdateFn = std::function<bool(const std::string &,
                                        const nlohmann::json &, std::string &)>;
    using RemoveFn =
        std::function<bool(const std::string &, std::string &)>;
    // Returns the endpoint list: either a JSON array or {"endpoints":[...]}.
    // Each item: {id,type,model,tier(1..5),slots,context,...}.
    using EndpointsFn = std::function<nlohmann::json()>;
    // Endpoint / local-service actions exposed to the web console. Each
    // receives the posted JSON body and returns {"ok":bool, "error":...}.
    using JsonActionFn = std::function<nlohmann::json(const nlohmann::json &)>;

    BlueprintServer(StateFn state, AddFn add, UpdateFn update, RemoveFn remove,
                    std::string html_path);
    ~BlueprintServer();
    BlueprintServer(const BlueprintServer &) = delete;
    BlueprintServer & operator=(const BlueprintServer &) = delete;

    // Optional; call before start(). Without a provider /api/endpoints is [].
    void set_endpoints_provider(EndpointsFn fn);
    // Optional endpoint management / local-server control callbacks.
    void set_endpoint_save(JsonActionFn fn);
    void set_endpoint_delete(JsonActionFn fn);
    void set_endpoint_probe(JsonActionFn fn);
    void set_local_control(JsonActionFn fn);
    // Real execution hooks: submit text into the console loop / send an
    // adjustment message to a specific node.
    void set_console_input(JsonActionFn fn);
    void set_node_message(JsonActionFn fn);
    // Optional; call before start(). Enables variables / reorder / preview /
    // import / export APIs. The store must outlive the server.
    void set_store(BlueprintStore * store);

    bool start(const std::string & host, std::string & err);
    void stop();
    bool running() const;
    int port() const;
    std::string url() const;
    void on_event(const nlohmann::json & event);
    // Clear live per-agent/pair/promotion status without touching the
    // persisted blueprint (used when a duel session starts/stops).
    void reset_live();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

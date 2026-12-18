#pragma once

// Scripted-duel blueprint: a small, persisted node list (id/title/role/slot/
// prompt/NL script) plus a localhost web console. The store is policy-free:
// the assistant script reads the nodes each batch and reloads their scripts;
// the web UI mutates the same list and changes take effect on the next batch.

#include "../json.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace app {

struct BlueprintNode {
    std::string id;
    std::string title;
    std::string role;
    std::string slot;
    std::string prompt;
    std::string script;
    bool custom_script = false;
    bool enabled = true;
    nlohmann::json caps = nlohmann::json::object();
    std::vector<std::string> requirements;
};

class BlueprintStore {
public:
    BlueprintStore(std::string run_dir, std::string script_dir,
                   int developer_count = 0);
    ~BlueprintStore();

    bool load(std::string & err);
    nlohmann::json nodes_json() const;
    bool has(const std::string & id) const;
    std::string node_prompt(const std::string & id) const;
    std::string node_script(const std::string & id) const;

    bool add_node(const nlohmann::json & req, std::string & err);
    bool update_node(const std::string & id, const nlohmann::json & req,
                     std::string & err);
    bool remove_node(const std::string & id, std::string & err);

private:
    bool save_locked(std::string & err);
    std::string generate_script_locked(const std::string & id,
                                       const std::string & role) const;
    BlueprintNode * find_locked(const std::string & id);

    mutable std::mutex mu_;
    std::filesystem::path path_;
    std::string script_dir_;
    std::string template_;
    int developer_count_ = 0;
    std::vector<BlueprintNode> nodes_;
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

    BlueprintServer(StateFn state, AddFn add, UpdateFn update, RemoveFn remove,
                    std::string html_path);
    ~BlueprintServer();
    BlueprintServer(const BlueprintServer &) = delete;
    BlueprintServer & operator=(const BlueprintServer &) = delete;

    bool start(const std::string & host, std::string & err);
    void stop();
    bool running() const;
    int port() const;
    std::string url() const;
    void on_event(const nlohmann::json & event);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app

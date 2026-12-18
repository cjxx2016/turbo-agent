#include "blueprint.h"

#include "../httplib.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

namespace app {
namespace {

std::string read_text(const std::filesystem::path & path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

std::string replace_all(std::string text, const std::string & from,
                        const std::string & to) {
    if (from.empty()) return text;
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

bool valid_node_id(const std::string & id) {
    if (id.empty() || id == "assistant" || id == "mainline" ||
        id == "judge" || id == "integration") {
        return false;
    }
    for (char c : id) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!std::isalnum(u) && c != '_' && c != '-') return false;
    }
    return true;
}

std::string json_string(const nlohmann::json & j, const char * key,
                        const std::string & dflt) {
    return j.is_object() && j.contains(key) && j[key].is_string()
               ? j[key].get<std::string>()
               : dflt;
}

} // namespace

BlueprintStore::BlueprintStore(std::string run_dir, std::string script_dir,
                               int developer_count)
    : path_(std::filesystem::u8path(run_dir) / "blueprint.json"),
      script_dir_(std::move(script_dir)),
      developer_count_(developer_count > 0 ? developer_count : 0) {}

BlueprintStore::~BlueprintStore() = default;

namespace {

std::string template_signature(const std::string & text) {
    unsigned long long hash = 1469598103934665603ULL;
    for (const unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return std::to_string(hash);
}

struct DeveloperPerspective {
    const char * role;
    const char * title;
};

const DeveloperPerspective kDeveloperPerspectives[] = {
    {"architect", "Architect"},
    {"minimalist", "Minimalist"},
    {"detailer", "Detailer"},
    {"explorer", "Explorer"},
    {"optimizer", "Optimizer"},
    {"innovator", "Innovator"},
    {"pragmatist", "Pragmatist"},
    {"integrator", "Integrator"},
    {"reliability", "Reliability"},
    {"interaction", "Interaction"},
};

bool is_standard_dev_node(const BlueprintNode & node) {
    if (node.custom_script) return false;
    if (node.id.size() <= 3 || node.id.rfind("dev", 0) != 0) return false;
    for (size_t i = 3; i < node.id.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(node.id[i]);
        if (!std::isdigit(c)) return false;
    }
    return true;
}

} // namespace

bool BlueprintStore::load(std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    template_ = read_text(std::filesystem::u8path(script_dir_) / "developer.nl");
    const std::string current_signature =
        template_.empty() ? std::string() : template_signature(template_);
    nodes_.clear();
    if (std::filesystem::exists(path_)) {
        std::ifstream in(path_, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
        if (!root.is_discarded() && root.is_object() &&
            root.contains("nodes") && root["nodes"].is_array()) {
            const std::string stored_signature =
                root.value("template_hash", std::string());
            const bool template_changed =
                !current_signature.empty() &&
                stored_signature != current_signature;
            for (const auto & item : root["nodes"]) {
                if (!item.is_object()) continue;
                BlueprintNode node;
                node.id = json_string(item, "id", "");
                if (!valid_node_id(node.id)) continue;
                node.title = json_string(item, "title", node.id);
                node.role = json_string(item, "role", "detailer");
                node.slot = json_string(item, "slot", "s0");
                node.prompt = json_string(item, "prompt", "");
                node.script = json_string(item, "script", "");
                node.custom_script = item.value("custom_script", false);
                node.enabled = item.value("enabled", true);
                if (item.contains("caps") && item["caps"].is_object()) {
                    node.caps = item["caps"];
                }
                if (item.contains("requirements") &&
                    item["requirements"].is_array()) {
                    for (const auto & r : item["requirements"]) {
                        if (r.is_string()) {
                            node.requirements.push_back(r.get<std::string>());
                        }
                    }
                }
                // Migrate the old built-in default (dev3 was a verification-
                // only node, which made one competitor produce a test harness
                // instead of the shared deliverable). Custom scripts are left
                // untouched.
                if (!node.custom_script && node.id == "dev3" &&
                    node.role == "verifier" && node.title == "Verifier") {
                    node.role = "detailer";
                    node.title = "Detailer";
                    node.script.clear();
                }
                // developer.nl is the source of truth for non-custom nodes;
                // regenerate when the template changes so NL edits hot-reload
                // instead of being frozen inside blueprint.json.
                if (template_changed && !node.custom_script) {
                    node.script = generate_script_locked(node.id, node.role);
                } else if (node.script.empty()) {
                    node.script = generate_script_locked(node.id, node.role);
                }
                if (!node.script.empty()) nodes_.push_back(std::move(node));
            }
        }
    }
    auto append_default_nodes = [&](int count) {
        if (count < 1) count = 1;
        const size_t perspective_count =
            sizeof(kDeveloperPerspectives) / sizeof(kDeveloperPerspectives[0]);
        for (int i = 0; i < count; ++i) {
            const size_t index = static_cast<size_t>(i);
            BlueprintNode node;
            node.id = "dev" + std::to_string(i + 1);
            if (index < perspective_count) {
                node.role = kDeveloperPerspectives[index].role;
                node.title = kDeveloperPerspectives[index].title;
            } else {
                node.role = "developer" + std::to_string(i + 1);
                node.title = "Developer " + std::to_string(i + 1);
            }
            node.slot = "s" + std::to_string(i);
            node.script = generate_script_locked(node.id, node.role);
            if (!node.script.empty()) nodes_.push_back(std::move(node));
        }
    };

    // An explicit developer count is a requested blueprint structure (for
    // example /power 5 or --duel-developers 5). When the existing blueprint is
    // only the auto-generated dev1..devN set, regenerate it to the requested
    // size. Custom blueprints (custom scripts or non-dev nodes) are preserved.
    if (developer_count_ > 0 && !nodes_.empty()) {
        const bool all_standard =
            std::all_of(nodes_.begin(), nodes_.end(), is_standard_dev_node);
        if (all_standard &&
            static_cast<int>(nodes_.size()) != developer_count_) {
            nodes_.clear();
        }
    }
    if (nodes_.empty()) {
        append_default_nodes(developer_count_ > 0 ? developer_count_ : 3);
        if (nodes_.empty()) {
            err = "cannot create blueprint defaults (developer.nl missing or invalid)";
            return false;
        }
    }
    loaded_ = true;
    if (!save_locked(err)) return false;
    err.clear();
    return true;
}

std::string BlueprintStore::generate_script_locked(
    const std::string & id, const std::string & role) const {
    const std::string fallback =
        "start(task)\n"
        "    func ask(prompt)\n"
        "        let lease = slot_acquire(1)\n"
        "        let out = slot_run(lease, prompt)\n"
        "        slot_release(lease)\n"
        "        return out\n"
        "    end\n"
        "    context_create(\"work\")\n"
        "    context_switch(\"work\")\n"
        "    let out = ask(\"AGENT={{AGENT}} \" + task)\n"
        "    return out\n"
        "end\n";
    std::string source = template_.empty() ? fallback : template_;
    source = replace_all(std::move(source), "{{AGENT}}", id);
    source = replace_all(std::move(source), "{{ROLE}}", role);
    return source;
}

BlueprintNode * BlueprintStore::find_locked(const std::string & id) {
    for (auto & node : nodes_) {
        if (node.id == id) return &node;
    }
    return nullptr;
}

bool BlueprintStore::save_locked(std::string & err) {
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    nlohmann::json root = {
        {"version", 1},
        {"template_hash",
         template_.empty() ? std::string() : template_signature(template_)},
        {"nodes", nlohmann::json::array()}};
    for (const auto & node : nodes_) {
        root["nodes"].push_back({
            {"id", node.id},
            {"title", node.title},
            {"role", node.role},
            {"slot", node.slot},
            {"prompt", node.prompt},
            {"script", node.script},
            {"custom_script", node.custom_script},
            {"enabled", node.enabled},
            {"caps", node.caps},
            {"requirements", node.requirements},
        });
    }
    std::ofstream out(path_, std::ios::binary | std::ios::trunc);
    if (!out) {
        err = "cannot write " + path_.u8string();
        return false;
    }
    out << root.dump(2);
    out.close();
    err.clear();
    return true;
}

nlohmann::json BlueprintStore::nodes_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    nlohmann::json out = nlohmann::json::array();
    for (const auto & node : nodes_) {
        out.push_back({
            {"id", node.id},
            {"title", node.title},
            {"role", node.role},
            {"slot", node.slot},
            {"prompt", node.prompt},
            {"script", node.script},
            {"enabled", node.enabled},
            {"caps", node.caps},
            {"requirements", node.requirements},
        });
    }
    return out;
}

bool BlueprintStore::has(const std::string & id) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto & node : nodes_) {
        if (node.id == id) return true;
    }
    return false;
}

std::string BlueprintStore::node_prompt(const std::string & id) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto & node : nodes_) {
        if (node.id == id) return node.prompt;
    }
    return {};
}

std::string BlueprintStore::node_script(const std::string & id) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto & node : nodes_) {
        if (node.id == id) return node.script;
    }
    return {};
}

bool BlueprintStore::add_node(const nlohmann::json & req, std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!loaded_) {
        err = "blueprint is not loaded";
        return false;
    }
    const std::string id = json_string(req, "id", "");
    if (!valid_node_id(id)) {
        err = "invalid or reserved node id";
        return false;
    }
    if (find_locked(id)) {
        err = "node already exists: " + id;
        return false;
    }
    BlueprintNode node;
    node.id = id;
    node.title = json_string(req, "title", id);
    node.role = json_string(req, "role", "verifier");
    node.slot = json_string(req, "slot", "s0");
    node.prompt = json_string(req, "prompt", "");
    node.script = json_string(req, "script", "");
    node.custom_script = !node.script.empty();
    node.enabled = req.value("enabled", true);
    if (req.contains("caps") && req["caps"].is_object()) {
        node.caps = req["caps"];
    }
    if (req.contains("requirements") && req["requirements"].is_array()) {
        for (const auto & r : req["requirements"]) {
            if (r.is_string()) node.requirements.push_back(r.get<std::string>());
        }
    }
    if (node.script.empty()) {
        node.script = generate_script_locked(node.id, node.role);
    }
    if (node.script.empty()) {
        err = "cannot generate an NL script for " + id;
        return false;
    }
    nodes_.push_back(std::move(node));
    if (!save_locked(err)) {
        nodes_.pop_back();
        return false;
    }
    return true;
}

bool BlueprintStore::update_node(const std::string & id,
                                 const nlohmann::json & req, std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    BlueprintNode * node = find_locked(id);
    if (!node) {
        err = "unknown node: " + id;
        return false;
    }
    const std::string old_role = node->role;
    if (req.contains("title") && req["title"].is_string()) {
        node->title = req["title"].get<std::string>();
    }
    if (req.contains("role") && req["role"].is_string()) {
        node->role = req["role"].get<std::string>();
    }
    if (req.contains("slot") && req["slot"].is_string()) {
        node->slot = req["slot"].get<std::string>();
    }
    if (req.contains("prompt") && req["prompt"].is_string()) {
        node->prompt = req["prompt"].get<std::string>();
    }
    if (req.contains("enabled") && req["enabled"].is_boolean()) {
        node->enabled = req["enabled"].get<bool>();
    }
    if (req.contains("caps") && req["caps"].is_object()) {
        node->caps = req["caps"];
    }
    if (req.contains("requirements") && req["requirements"].is_array()) {
        node->requirements.clear();
        for (const auto & r : req["requirements"]) {
            if (r.is_string()) node->requirements.push_back(r.get<std::string>());
        }
    }
    bool regenerated = false;
    if (req.contains("script") && req["script"].is_string() &&
        !req["script"].get<std::string>().empty()) {
        node->script = req["script"].get<std::string>();
        node->custom_script = true;
    } else if (req.value("regenerate", false) ||
               (node->role != old_role && !node->custom_script)) {
        node->script = generate_script_locked(node->id, node->role);
        node->custom_script = false;
        regenerated = true;
    }
    if (node->script.empty()) {
        err = "generated script is empty for " + id;
        return false;
    }
    if (!save_locked(err)) return false;
    (void) regenerated;
    return true;
}

bool BlueprintStore::remove_node(const std::string & id, std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const BlueprintNode & n) {
                                     return n.id == id;
                                 });
    if (it == nodes_.end()) {
        err = "unknown node: " + id;
        return false;
    }
    BlueprintNode saved = *it;
    nodes_.erase(it);
    if (!save_locked(err)) {
        nodes_.insert(nodes_.begin(), std::move(saved));
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Web console

struct BlueprintServer::Impl {
    StateFn state;
    AddFn add;
    UpdateFn update;
    RemoveFn remove;
    std::string html_path;
    std::unique_ptr<httplib::Server> server;
    std::thread thread;
    std::string host = "127.0.0.1";
    int port = 0;
    bool running = false;

    mutable std::mutex mu;
    nlohmann::json agents = nlohmann::json::object();
    nlohmann::json pair = nlohmann::json::object();
    std::string pending;
    int round = 0;
    std::string mainline;

    nlohmann::json & agent_locked(const std::string & id) {
        if (!agents.contains(id) || !agents[id].is_object()) {
            agents[id] = nlohmann::json::object();
        }
        return agents[id];
    }

    void set_stage_locked(const std::string & id, const std::string & stage) {
        if (id.empty()) return;
        agent_locked(id)["stage"] = stage;
    }

    void on_event(const nlohmann::json & event) {
        std::lock_guard<std::mutex> lock(mu);
        const std::string type = event.value("type", "");
        if (type == "slot_start") {
            const std::string id = event.value("agent_id", "");
            auto & a = agent_locked(id);
            a["status"] = "thinking";
            a["context"] = event.value("context", "default");
            a["slot"] = event.value("slot_id", "");
            a["last_prompt"] = event.value("prompt", "");
        } else if (type == "slot_result") {
            const std::string id = event.value("agent_id", "");
            auto & a = agent_locked(id);
            a["status"] = "replied";
            a["context"] = event.value("context", "default");
            a["slot"] = event.value("slot_id", "");
            a["last_prompt"] = event.value("prompt", "");
            a["last_output"] = event.value("result", "");
        } else if (type == "agent_error") {
            const std::string id = event.value("agent", "");
            auto & a = agent_locked(id);
            a["status"] = "error";
            a["last_error"] = event.value("error", "");
        } else if (type == "promote_error") {
            const std::string reason = event.value("reason", "");
            const std::string err_text = event.value("error", "");
            const std::string detail =
                err_text.empty() ? reason : reason + ": " + err_text;
            for (const char * key : {"agent_a", "agent_b"}) {
                const std::string id = event.value(key, "");
                if (id.empty()) continue;
                auto & a = agent_locked(id);
                a["status"] = "error";
                a["last_error"] = detail;
            }
            auto & assistant = agent_locked("assistant");
            assistant["status"] = "error";
            assistant["last_error"] = detail;
            set_stage_locked("assistant", "promote_error");
        } else if (type == "promote_gate_failed") {
            auto & assistant = agent_locked("assistant");
            assistant["status"] = "active";
            assistant["last_error"] =
                event.value("reason", "") + ": " + event.value("error", "");
            set_stage_locked("assistant", "gate_failed");
        } else if (type == "promote_conflict") {
            auto & assistant = agent_locked("assistant");
            assistant["status"] = "active";
            assistant["last_error"] =
                event.value("reason", "") + ": " + event.value("error", "");
            set_stage_locked("assistant", "merge_conflict");
        } else if (type == "compliance_error" ||
                   type == "requirements_error") {
            auto & assistant = agent_locked("assistant");
            assistant["status"] = "active";
            assistant["last_error"] =
                event.value("reason", "") + ": " + event.value("error", "");
            set_stage_locked("assistant", type == "compliance_error"
                                            ? "compliance"
                                            : "requirements");
        } else if (type == "agent_reload_error" ||
                   type == "agent_create_error") {
            const std::string id = event.value("agent_id", "");
            auto & a = agent_locked(id);
            a["status"] = "error";
            a["last_error"] = event.value("error", "");
        } else if (type == "log") {
            const std::string id = event.value("agent_id", "assistant");
            const std::string text = event.value("text", "");
            if (id == "assistant") {
                agent_locked(id)["status"] = "active";
                if (text.find("planning") != std::string::npos) {
                    set_stage_locked(id, "planning");
                } else if (text.find("plan ready") != std::string::npos) {
                    set_stage_locked(id, "planned");
                } else if (text.find("batch ") != std::string::npos &&
                           text.find(" start:") != std::string::npos) {
                    const size_t p = text.find("batch ");
                    round = std::atoi(text.c_str() + p + 6);
                    set_stage_locked(id, "dispatching");
                } else if (text.find("pair review: ") != std::string::npos) {
                    const size_t p = text.find("pair review: ") + 13;
                    const size_t vs = text.find(" vs ", p);
                    if (vs != std::string::npos) {
                        pair = {{"a", text.substr(p, vs - p)},
                                {"b", text.substr(vs + 4)},
                                {"active", true}};
                        set_stage_locked(id, "pair_review");
                    }
                } else if (text.find("mutual review:") != std::string::npos) {
                    set_stage_locked(id, "mutual_review");
                } else if (text.find("judge pair:") != std::string::npos) {
                    set_stage_locked(id, "judging");
                } else if (text.find("synthesizing:") != std::string::npos) {
                    set_stage_locked(id, "synthesizing");
                } else if (text.find("pair ") == 0 &&
                           text.find(" -> ") != std::string::npos) {
                    const size_t arrow = text.find(" -> ") + 4;
                    const size_t space = text.find(' ', arrow);
                    const std::string best = text.substr(
                        arrow, space == std::string::npos ? std::string::npos
                                                          : space - arrow);
                    pair["best"] = best;
                    pair["active"] = false;
                    const size_t ml = text.find("mainline=");
                    if (ml != std::string::npos) {
                        mainline = text.substr(ml + 9);
                    }
                    set_stage_locked(id, "promoted");
                } else if (text.find("waiting for a partner:") != std::string::npos) {
                    const size_t p = text.find(':');
                    pending = p == std::string::npos ? "" : text.substr(p + 1);
                    while (!pending.empty() && pending.front() == ' ') {
                        pending.erase(pending.begin());
                    }
                    set_stage_locked(id, "waiting_pair");
                } else if (text.find("completion:") != std::string::npos) {
                    set_stage_locked(id, "dispatching");
                }
            } else {
                auto & a = agent_locked(id);
                if (text.find("preparing") != std::string::npos) {
                    a["stage"] = "preparing";
                } else if (text.find("implementing") != std::string::npos) {
                    a["stage"] = "implementing";
                } else if (text.find("self-review") != std::string::npos) {
                    a["stage"] = "self_review";
                } else if (text.find("cross-review") != std::string::npos) {
                    a["stage"] = "cross_review";
                }
            }
        } else if (type == "tick") {
            if (event.contains("payload") && event["payload"].is_object()) {
                const auto & p = event["payload"];
                if (p.contains("mainline_commit") &&
                    p["mainline_commit"].is_string()) {
                    mainline = p["mainline_commit"].get<std::string>();
                }
            }
        }
    }

    nlohmann::json snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        nlohmann::json base = nlohmann::json::object();
        try {
            base = state ? state() : nlohmann::json::object();
        } catch (const std::exception & e) {
            base = {{"error", e.what()}};
        }
        if (!base.is_object()) base = nlohmann::json::object();
        if (!base.contains("nodes") || !base["nodes"].is_array()) {
            base["nodes"] = nlohmann::json::array();
        }
        for (auto & node : base["nodes"]) {
            if (!node.is_object()) continue;
            const std::string id = node.value("id", "");
            if (agents.contains(id) && agents[id].is_object()) {
                for (auto it = agents[id].begin(); it != agents[id].end(); ++it) {
                    node[it.key()] = it.value();
                }
            }
            if (!node.contains("status")) node["status"] = "idle";
            if (!node.contains("stage")) node["stage"] = "idle";
        }
        base["assistant"] = agents.contains("assistant")
                                ? agents["assistant"]
                                : nlohmann::json::object();
        base["pair"] = pair;
        base["pending"] = pending;
        base["round"] = round;
        if (!mainline.empty()) base["mainline"] = mainline;

        nlohmann::json edges = nlohmann::json::array();
        for (const auto & node : base["nodes"]) {
            const std::string id = node.value("id", "");
            const bool active = node.value("status", "") == "thinking";
            edges.push_back({{"from", "assistant"}, {"to", id},
                             {"kind", "dispatch"}, {"active", active}});
            edges.push_back({{"from", "mainline"}, {"to", id},
                             {"kind", "sync"}, {"active", false}});
        }
        if (pair.is_object() && pair.contains("a") && pair.contains("b")) {
            const bool active = pair.value("active", false);
            const std::string a = pair.value("a", "");
            const std::string b = pair.value("b", "");
            if (!a.empty() && !b.empty()) {
                edges.push_back({{"from", a}, {"to", b},
                                 {"kind", "review"}, {"active", active}});
                edges.push_back({{"from", b}, {"to", a},
                                 {"kind", "review"}, {"active", active}});
            }
        }
        const std::string assistant_stage =
            agents.contains("assistant") && agents["assistant"].is_object()
                ? agents["assistant"].value("stage", "")
                : "";
        edges.push_back({{"from", "assistant"}, {"to", "mainline"},
                         {"kind", "merge"},
                         {"active", assistant_stage == "judging" ||
                                        assistant_stage == "promoted"}});
        base["edges"] = std::move(edges);
        return base;
    }

    bool start(std::string & err) {
        if (running) {
            err.clear();
            return true;
        }
        server = std::make_unique<httplib::Server>();
        server->Get("/", [this](const httplib::Request &,
                                httplib::Response & res) {
            std::string html = read_text(std::filesystem::u8path(html_path));
            if (html.empty()) {
                html =
                    "<!doctype html><meta charset=\"utf-8\"><title>Duel "
                    "Blueprint</title><body style=\"font-family:system-ui;"
                    "background:#0b0e14;color:#dbe4f0;padding:2rem\">"
                    "<h1>Duel Blueprint</h1><p>Web asset not found: <code>" +
                    html_path +
                    "</code></p><p>Place <code>web/blueprint.html</code> next "
                    "to turbo-agent.exe.</p></body>";
            }
            res.set_content(html, "text/html; charset=utf-8");
        });
        server->Get("/api/health", [](const httplib::Request &,
                                      httplib::Response & res) {
            res.set_content("{\"ok\":true}", "application/json");
        });
        server->Get("/api/state", [this](const httplib::Request &,
                                         httplib::Response & res) {
            res.set_content(snapshot().dump(), "application/json");
        });
        server->Post("/api/nodes", [this](const httplib::Request & req,
                                          httplib::Response & res) {
            const nlohmann::json body =
                nlohmann::json::parse(req.body, nullptr, false);
            if (body.is_discarded()) {
                res.status = 400;
                res.set_content("{\"ok\":false,\"error\":\"invalid json\"}",
                                "application/json");
                return;
            }
            std::string err;
            const bool ok = add && add(body, err);
            res.status = ok ? 200 : 400;
            res.set_content(nlohmann::json({{"ok", ok}, {"error", err}}).dump(),
                            "application/json");
        });
        server->Post("/api/nodes/update", [this](const httplib::Request & req,
                                                 httplib::Response & res) {
            const nlohmann::json body =
                nlohmann::json::parse(req.body, nullptr, false);
            if (body.is_discarded() || !body.contains("id") ||
                !body["id"].is_string()) {
                res.status = 400;
                res.set_content("{\"ok\":false,\"error\":\"id required\"}",
                                "application/json");
                return;
            }
            std::string err;
            const bool ok = update && update(body["id"].get<std::string>(), body,
                                             err);
            res.status = ok ? 200 : 400;
            res.set_content(nlohmann::json({{"ok", ok}, {"error", err}}).dump(),
                            "application/json");
        });
        server->Post("/api/nodes/delete", [this](const httplib::Request & req,
                                                 httplib::Response & res) {
            const nlohmann::json body =
                nlohmann::json::parse(req.body, nullptr, false);
            if (body.is_discarded() || !body.contains("id") ||
                !body["id"].is_string()) {
                res.status = 400;
                res.set_content("{\"ok\":false,\"error\":\"id required\"}",
                                "application/json");
                return;
            }
            std::string err;
            const bool ok = remove && remove(body["id"].get<std::string>(), err);
            res.status = ok ? 200 : 400;
            res.set_content(nlohmann::json({{"ok", ok}, {"error", err}}).dump(),
                            "application/json");
        });

        port = server->bind_to_any_port(host);
        if (port <= 0) {
            err = "cannot bind the web console to localhost";
            server.reset();
            return false;
        }
        running = true;
        thread = std::thread([this] { server->listen_after_bind(); });
        err.clear();
        return true;
    }

    void stop() {
        if (!running) return;
        running = false;
        if (server) server->stop();
        if (thread.joinable()) thread.join();
        server.reset();
    }
};

BlueprintServer::BlueprintServer(StateFn state, AddFn add, UpdateFn update,
                                 RemoveFn remove, std::string html_path)
    : impl_(std::make_unique<Impl>()) {
    impl_->state = std::move(state);
    impl_->add = std::move(add);
    impl_->update = std::move(update);
    impl_->remove = std::move(remove);
    impl_->html_path = std::move(html_path);
}

BlueprintServer::~BlueprintServer() { impl_->stop(); }

bool BlueprintServer::start(const std::string & host, std::string & err) {
    impl_->host = host;
    return impl_->start(err);
}

void BlueprintServer::stop() { impl_->stop(); }
bool BlueprintServer::running() const { return impl_->running; }
int BlueprintServer::port() const { return impl_->port; }
std::string BlueprintServer::url() const {
    return "http://" + impl_->host + ":" + std::to_string(impl_->port) + "/";
}
void BlueprintServer::on_event(const nlohmann::json & event) {
    impl_->on_event(event);
}

} // namespace app

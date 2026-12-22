#include "blueprint.h"

#include "../httplib.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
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

bool valid_endpoint_ref(const std::string & s) {
    if (s.empty()) return true;
    if (s.size() > 64) return false;
    for (char c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!std::isalnum(u) && c != '_' && c != '-' && c != '.') return false;
    }
    return true;
}

bool valid_variable_name(const std::string & name) {
    if (name.empty() || name.size() > 48) return false;
    const unsigned char first = static_cast<unsigned char>(name[0]);
    if (!std::isalpha(first) && first != '_') return false;
    for (char c : name) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!std::isalnum(u) && c != '_') return false;
    }
    return true;
}

bool is_reserved_variable(const std::string & name) {
    static const std::set<std::string> kReserved = {
        "task",   "round",  "repo", "mainline", "agent",
        "role",   "title",  "slot", "endpoint", "min_tier",
        "node",   "AGENT",  "ROLE", "sid",
    };
    return kReserved.count(name) != 0;
}

std::string trim_copy(std::string s) {
    size_t b = 0;
    while (b < s.size() &&
           std::isspace(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    size_t e = s.size();
    while (e > b &&
           std::isspace(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return s.substr(b, e - b);
}

std::string lower_copy(std::string s) {
    for (char & c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string json_string(const nlohmann::json & j, const char * key,
                        const std::string & dflt) {
    return j.is_object() && j.contains(key) && j[key].is_string()
               ? j[key].get<std::string>()
               : dflt;
}

bool json_int(const nlohmann::json & j, const char * key, int & out) {
    if (!j.is_object() || !j.contains(key)) return false;
    const auto & v = j[key];
    if (v.is_number_integer()) {
        out = v.get<int>();
        return true;
    }
    if (v.is_number_unsigned()) {
        out = (int) v.get<unsigned>();
        return true;
    }
    if (v.is_number_float()) {
        out = (int) v.get<double>();
        return true;
    }
    return false;
}

std::vector<std::string> json_string_list(const nlohmann::json & v) {
    std::vector<std::string> out;
    auto push_one = [&](std::string s) {
        s = trim_copy(std::move(s));
        if (s.empty()) return;
        if (std::find(out.begin(), out.end(), s) == out.end()) {
            out.push_back(std::move(s));
        }
    };
    if (v.is_array()) {
        for (const auto & item : v) {
            if (item.is_string()) push_one(item.get<std::string>());
        }
    } else if (v.is_string()) {
        std::string text = v.get<std::string>();
        for (char & c : text) {
            if (c == ',' || c == '\n' || c == '\r') c = '\n';
        }
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line)) push_one(line);
    }
    return out;
}

// Tier parsing for node min_tier (0 = any; 1..5 capability tier).
int parse_min_tier(const nlohmann::json & v, int fallback) {
    if (v.is_null()) return 0;
    if (v.is_number_integer()) {
        const int t = v.get<int>();
        return (t >= 0 && t <= 5) ? t : fallback;
    }
    if (v.is_number_unsigned()) {
        const unsigned t = v.get<unsigned>();
        return t <= 5 ? (int) t : fallback;
    }
    if (v.is_number_float()) {
        const double d = v.get<double>();
        const int t = (int) d;
        return (d == (double) t && t >= 0 && t <= 5) ? t : fallback;
    }
    if (!v.is_string()) return fallback;
    std::string s = lower_copy(trim_copy(v.get<std::string>()));
    if (s.empty()) return 0;
    bool digits = !s.empty();
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) digits = false;
    }
    if (digits) {
        try {
            const int t = std::stoi(s);
            return (t >= 0 && t <= 5) ? t : fallback;
        } catch (...) {
            return fallback;
        }
    }
    if (s == "basic" || s == "基础" || s == "1") return 1;
    if (s == "standard" || s == "标准" || s == "2") return 2;
    if (s == "advanced" || s == "进阶" || s == "3") return 3;
    if (s == "expert" || s == "专家" || s == "4") return 4;
    if (s == "flagship" || s == "旗舰" || s == "5") return 5;
    if (s == "any" || s == "auto" || s == "任意") return 0;
    return fallback;
}

std::string run_mode_norm(const std::string & raw, bool & ok) {
    std::string s = lower_copy(trim_copy(raw));
    ok = true;
    if (s.empty() || s == "parallel" || s == "并发" || s == "并行") {
        return "parallel";
    }
    if (s == "sequential" || s == "serial" || s == "seq" ||
        s == "顺序" || s == "串行") {
        return "sequential";
    }
    ok = false;
    return raw;
}

nlohmann::json node_to_json(const BlueprintNode & node,
                            const std::string & prompt_preview) {
    nlohmann::json j = {
        {"id", node.id},
        {"title", node.title},
        {"role", node.role},
        {"slot", node.slot},
        {"endpoint", node.endpoint},
        {"min_tier", node.min_tier},
        {"description", node.description},
        {"prompt", node.prompt},
        {"script", node.script},
        {"custom_script", node.custom_script},
        {"enabled", node.enabled},
        {"run_mode", node.run_mode},
        {"after", node.after},
        {"caps", node.caps},
        {"requirements", node.requirements},
    };
    if (!prompt_preview.empty() || !node.prompt.empty()) {
        j["prompt_preview"] = prompt_preview;
    }
    return j;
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

void load_node_fields(const nlohmann::json & item, BlueprintNode & node) {
    node.title = json_string(item, "title", node.id);
    node.role = json_string(item, "role", "detailer");
    node.slot = json_string(item, "slot", "s0");
    node.endpoint = json_string(item, "endpoint", "");
    node.description = json_string(item, "description", "");
    if (item.contains("min_tier")) {
        node.min_tier = parse_min_tier(item["min_tier"], 0);
    }
    node.prompt = json_string(item, "prompt", "");
    node.script = json_string(item, "script", "");
    node.custom_script = item.value("custom_script", false);
    node.enabled = item.value("enabled", true);
    if (item.contains("run_mode")) {
        bool ok = true;
        node.run_mode = run_mode_norm(json_string(item, "run_mode", ""), ok);
        if (!ok) node.run_mode = "parallel";
    }
    if (item.contains("after")) {
        node.after = json_string_list(item["after"]);
    }
    if (item.contains("caps") && item["caps"].is_object()) {
        node.caps = item["caps"];
    }
    if (item.contains("requirements")) {
        node.requirements = json_string_list(item["requirements"]);
    }
}

void load_variable_fields(const nlohmann::json & item,
                          std::vector<BlueprintVariable> & out) {
    if (!item.is_object()) return;
    BlueprintVariable v;
    v.name = json_string(item, "name", "");
    if (!valid_variable_name(v.name) || is_reserved_variable(v.name)) return;
    v.value = item.contains("value") && item["value"].is_string()
                  ? item["value"].get<std::string>()
                  : (item.contains("value") && !item["value"].is_null()
                         ? item["value"].dump()
                         : std::string());
    v.description = json_string(item, "description", "");
    for (const auto & existing : out) {
        if (existing.name == v.name) return;
    }
    out.push_back(std::move(v));
}

} // namespace

bool BlueprintStore::load(std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    template_ = read_text(std::filesystem::u8path(script_dir_) / "developer.nl");
    const std::string current_signature =
        template_.empty() ? std::string() : template_signature(template_);
    nodes_.clear();
    variables_.clear();
    if (std::filesystem::exists(path_)) {
        std::ifstream in(path_, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
        if (!root.is_discarded() && root.is_object()) {
            if (root.contains("variables") && root["variables"].is_array()) {
                for (const auto & item : root["variables"]) {
                    load_variable_fields(item, variables_);
                }
            }
            if (root.contains("nodes") && root["nodes"].is_array()) {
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
                    load_node_fields(item, node);
                    // Migrate the old built-in default (dev3 was a
                    // verification-only node, which made one competitor
                    // produce a test harness instead of the shared
                    // deliverable). Custom scripts are left untouched.
                    if (!node.custom_script && node.id == "dev3" &&
                        node.role == "verifier" && node.title == "Verifier") {
                        node.role = "detailer";
                        node.title = "Detailer";
                        node.script.clear();
                    }
                    // developer.nl is the source of truth for non-custom
                    // nodes; regenerate when the template changes so NL edits
                    // hot-reload instead of being frozen inside blueprint.json.
                    if (template_changed && !node.custom_script) {
                        node.script =
                            generate_script_locked(node.id, node.role);
                    } else if (node.script.empty()) {
                        node.script =
                            generate_script_locked(node.id, node.role);
                    }
                    if (!node.script.empty()) nodes_.push_back(std::move(node));
                }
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
    // Clean dangling dependencies from older/edited files.
    for (auto & node : nodes_) {
        std::vector<std::string> cleaned;
        for (const auto & dep : node.after) {
            if (dep == node.id) continue;
            const bool exists = std::any_of(
                nodes_.begin(), nodes_.end(),
                [&](const BlueprintNode & n) { return n.id == dep; });
            if (exists) cleaned.push_back(dep);
        }
        node.after = std::move(cleaned);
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

const BlueprintNode * BlueprintStore::find_locked(
    const std::string & id) const {
    for (const auto & node : nodes_) {
        if (node.id == id) return &node;
    }
    return nullptr;
}

bool BlueprintStore::save_locked(std::string & err) {
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    nlohmann::json root = {
        {"version", 2},
        {"template_hash",
         template_.empty() ? std::string() : template_signature(template_)},
        {"variables", nlohmann::json::array()},
        {"nodes", nlohmann::json::array()}};
    for (const auto & v : variables_) {
        root["variables"].push_back({{"name", v.name},
                                     {"value", v.value},
                                     {"description", v.description}});
    }
    for (const auto & node : nodes_) {
        root["nodes"].push_back({
            {"id", node.id},
            {"title", node.title},
            {"role", node.role},
            {"slot", node.slot},
            {"endpoint", node.endpoint},
            {"min_tier", node.min_tier},
            {"description", node.description},
            {"prompt", node.prompt},
            {"script", node.script},
            {"custom_script", node.custom_script},
            {"enabled", node.enabled},
            {"run_mode", node.run_mode},
            {"after", node.after},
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

void BlueprintStore::set_developer_count(int developer_count) {
    std::lock_guard<std::mutex> lock(mu_);
    developer_count_ = developer_count > 0 ? developer_count : 0;
}

nlohmann::json BlueprintStore::nodes_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    nlohmann::json out = nlohmann::json::array();
    for (const auto & node : nodes_) {
        const std::string preview =
            expand_locked(node.prompt, &node, nullptr, nullptr, 0);
        out.push_back(node_to_json(node, preview));
    }
    return out;
}

bool BlueprintStore::has(const std::string & id) const {
    std::lock_guard<std::mutex> lock(mu_);
    return find_locked(id) != nullptr;
}

std::string BlueprintStore::node_prompt(const std::string & id) const {
    std::lock_guard<std::mutex> lock(mu_);
    const BlueprintNode * node = find_locked(id);
    if (!node) return {};
    return expand_locked(node->prompt, node, nullptr, nullptr, 0);
}

std::string BlueprintStore::node_prompt_raw(const std::string & id) const {
    std::lock_guard<std::mutex> lock(mu_);
    const BlueprintNode * node = find_locked(id);
    return node ? node->prompt : std::string();
}

std::string BlueprintStore::node_script(const std::string & id) const {
    std::lock_guard<std::mutex> lock(mu_);
    const BlueprintNode * node = find_locked(id);
    return node ? node->script : std::string();
}

bool BlueprintStore::apply_fields_locked(BlueprintNode & node,
                                         const nlohmann::json & req,
                                         std::string & err) const {
    if (!req.is_object()) {
        err = "node payload must be a JSON object";
        return false;
    }
    if (req.contains("title") && req["title"].is_string()) {
        node.title = req["title"].get<std::string>();
    }
    if (req.contains("role") && req["role"].is_string()) {
        node.role = req["role"].get<std::string>();
    }
    if (req.contains("slot") && req["slot"].is_string()) {
        node.slot = req["slot"].get<std::string>();
    }
    if (req.contains("endpoint")) {
        if (req["endpoint"].is_null()) {
            node.endpoint.clear();
        } else if (req["endpoint"].is_string()) {
            const std::string ep =
                trim_copy(req["endpoint"].get<std::string>());
            if (!valid_endpoint_ref(ep)) {
                err = "invalid endpoint id reference: " + ep;
                return false;
            }
            node.endpoint = ep;
        } else {
            err = "endpoint must be a string";
            return false;
        }
    }
    if (req.contains("min_tier")) {
        const int t = parse_min_tier(req["min_tier"], -1);
        if (t < 0) {
            err = "min_tier must be 0..5 or one of "
                  "basic/standard/advanced/expert/flagship";
            return false;
        }
        node.min_tier = t;
    }
    if (req.contains("description") && req["description"].is_string()) {
        node.description = req["description"].get<std::string>();
    }
    if (req.contains("prompt") && req["prompt"].is_string()) {
        node.prompt = req["prompt"].get<std::string>();
    }
    if (req.contains("enabled") && req["enabled"].is_boolean()) {
        node.enabled = req["enabled"].get<bool>();
    }
    if (req.contains("enabled") && req["enabled"].is_number_integer()) {
        node.enabled = req["enabled"].get<int>() != 0;
    }
    if (req.contains("run_mode")) {
        if (!req["run_mode"].is_string()) {
            err = "run_mode must be 'parallel' or 'sequential'";
            return false;
        }
        bool ok = true;
        const std::string norm =
            run_mode_norm(req["run_mode"].get<std::string>(), ok);
        if (!ok) {
            err = "run_mode must be 'parallel' or 'sequential'";
            return false;
        }
        node.run_mode = norm;
    }
    if (req.contains("after")) {
        node.after = json_string_list(req["after"]);
    }
    if (req.contains("caps") && req["caps"].is_object()) {
        node.caps = req["caps"];
    } else if (req.contains("caps") && req["caps"].is_null()) {
        node.caps = nlohmann::json::object();
    }
    if (req.contains("requirements")) {
        node.requirements = json_string_list(req["requirements"]);
    }
    return true;
}

bool BlueprintStore::check_after_locked(const BlueprintNode & node,
                                        bool is_new, std::string & err) const {
    // Candidate dependency map: existing nodes, with `node` replaced/added.
    std::map<std::string, std::vector<std::string>> graph;
    for (const auto & n : nodes_) {
        if (!is_new && n.id == node.id) continue;
        graph[n.id] = n.after;
    }
    graph[node.id] = node.after;
    for (const auto & dep : node.after) {
        if (dep == node.id) {
            err = "node '" + node.id + "' cannot depend on itself";
            return false;
        }
        if (graph.find(dep) == graph.end()) {
            err = "unknown dependency '" + dep + "' for node '" + node.id + "'";
            return false;
        }
    }
    // Cycle detection over the whole dependency graph.
    std::set<std::string> visited;
    std::set<std::string> on_stack;
    std::function<bool(const std::string &)> visit =
        [&](const std::string & id) -> bool {
        if (on_stack.count(id)) return false;
        if (visited.count(id)) return true;
        on_stack.insert(id);
        auto it = graph.find(id);
        if (it != graph.end()) {
            for (const auto & dep : it->second) {
                if (graph.find(dep) == graph.end()) continue;
                if (!visit(dep)) return false;
            }
        }
        on_stack.erase(id);
        visited.insert(id);
        return true;
    };
    for (const auto & kv : graph) {
        if (!visit(kv.first)) {
            err = "dependency cycle detected involving '" + kv.first + "'";
            return false;
        }
    }
    return true;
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
    node.title = id;
    node.role = "developer";
    node.slot = "s0";
    if (!apply_fields_locked(node, req, err)) return false;
    if (!check_after_locked(node, true, err)) return false;
    if (req.contains("script") && req["script"].is_string() &&
        !req["script"].get<std::string>().empty()) {
        node.script = req["script"].get<std::string>();
        node.custom_script = true;
    } else if (req.contains("script") && req["script"].is_string() &&
               req["script"].get<std::string>().empty()) {
        node.custom_script = false;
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
                                 const nlohmann::json & req,
                                 std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    BlueprintNode * node = find_locked(id);
    if (!node) {
        err = "unknown node: " + id;
        return false;
    }
    BlueprintNode backup = *node;
    const std::string old_role = node->role;
    if (!apply_fields_locked(*node, req, err)) {
        *node = backup;
        return false;
    }
    if (!check_after_locked(*node, false, err)) {
        *node = backup;
        return false;
    }
    bool regenerated = false;
    const bool script_provided =
        req.contains("script") && req["script"].is_string();
    const std::string script_text =
        script_provided ? req["script"].get<std::string>() : std::string();
    if (script_provided && !script_text.empty()) {
        node->script = script_text;
        node->custom_script = true;
    } else if (req.value("regenerate", false) ||
               (script_provided && script_text.empty()) ||
               (node->role != old_role && !node->custom_script)) {
        node->script = generate_script_locked(node->id, node->role);
        node->custom_script = false;
        regenerated = true;
    }
    if (node->script.empty()) {
        err = "generated script is empty for " + id;
        *node = backup;
        return false;
    }
    if (!save_locked(err)) {
        *node = backup;
        return false;
    }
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
    std::vector<BlueprintNode> backup = nodes_;
    nodes_.erase(it);
    for (auto & node : nodes_) {
        node.after.erase(
            std::remove(node.after.begin(), node.after.end(), id),
            node.after.end());
    }
    if (!save_locked(err)) {
        nodes_ = std::move(backup);
        return false;
    }
    return true;
}

bool BlueprintStore::reorder_nodes(const std::vector<std::string> & ids,
                                   std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<BlueprintNode> reordered;
    reordered.reserve(nodes_.size());
    std::set<std::string> seen;
    for (const auto & id : ids) {
        if (seen.count(id)) {
            err = "duplicate node id in reorder list: " + id;
            return false;
        }
        const BlueprintNode * node = find_locked(id);
        if (!node) {
            err = "unknown node in reorder list: " + id;
            return false;
        }
        reordered.push_back(*node);
        seen.insert(id);
    }
    for (const auto & node : nodes_) {
        if (!seen.count(node.id)) reordered.push_back(node);
    }
    std::vector<BlueprintNode> backup = nodes_;
    nodes_ = std::move(reordered);
    if (!save_locked(err)) {
        nodes_ = std::move(backup);
        return false;
    }
    return true;
}

nlohmann::json BlueprintStore::variables_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    nlohmann::json out = nlohmann::json::array();
    for (const auto & v : variables_) {
        out.push_back({{"name", v.name},
                       {"value", v.value},
                       {"description", v.description}});
    }
    return out;
}

bool BlueprintStore::set_variables(const nlohmann::json & list,
                                   std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    nlohmann::json items = list;
    if (list.is_object() && list.contains("variables")) {
        items = list["variables"];
    }
    if (!items.is_array()) {
        err = "variables must be a JSON array";
        return false;
    }
    std::vector<BlueprintVariable> next;
    std::set<std::string> seen;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto & item = items[i];
        if (!item.is_object()) {
            err = "variable[" + std::to_string(i) + "] must be an object";
            return false;
        }
        BlueprintVariable v;
        v.name = trim_copy(json_string(item, "name", ""));
        if (!valid_variable_name(v.name)) {
            err = "invalid variable name '" + v.name +
                  "' (use letters, digits, '_', starting with a letter or '_')";
            return false;
        }
        if (is_reserved_variable(v.name)) {
            err = "variable name '" + v.name + "' is reserved";
            return false;
        }
        if (seen.count(v.name)) {
            err = "duplicate variable name: " + v.name;
            return false;
        }
        seen.insert(v.name);
        if (item.contains("value") && item["value"].is_string()) {
            v.value = item["value"].get<std::string>();
        } else if (item.contains("value") && !item["value"].is_null()) {
            v.value = item["value"].dump();
        }
        v.description = json_string(item, "description", "");
        next.push_back(std::move(v));
    }
    std::vector<BlueprintVariable> backup = variables_;
    variables_ = std::move(next);
    if (!save_locked(err)) {
        variables_ = std::move(backup);
        return false;
    }
    return true;
}

void BlueprintStore::set_builtin(const std::string & name,
                                 const std::string & value) {
    if (name.empty()) return;
    std::lock_guard<std::mutex> lock(mu_);
    builtins_[name] = value;
}

nlohmann::json BlueprintStore::builtins_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    nlohmann::json out = nlohmann::json::object();
    out["task"] = "";
    out["round"] = "0";
    out["repo"] = "";
    out["mainline"] = "";
    for (const auto & kv : builtins_) out[kv.first] = kv.second;
    return out;
}

std::string BlueprintStore::expand_locked(
    const std::string & text, const BlueprintNode * node,
    std::vector<std::string> * undefined, std::vector<std::string> * used,
    int depth) const {
    auto add_unique = [](std::vector<std::string> * list,
                         const std::string & item) {
        if (!list) return;
        if (std::find(list->begin(), list->end(), item) == list->end()) {
            list->push_back(item);
        }
    };
    auto node_field = [&](const std::string & key,
                          std::string & out) -> bool {
        if (!node) return false;
        std::string field = key;
        if (field.rfind("node.", 0) == 0) field = field.substr(5);
        if (field == "id" || field == "agent" || field == "AGENT" ||
            field == "name") {
            out = node->id;
            return true;
        }
        if (field == "title") {
            out = node->title;
            return true;
        }
        if (field == "role" || field == "ROLE") {
            out = node->role;
            return true;
        }
        if (field == "slot") {
            out = node->slot;
            return true;
        }
        if (field == "endpoint") {
            out = node->endpoint;
            return true;
        }
        if (field == "min_tier") {
            out = std::to_string(node->min_tier);
            return true;
        }
        if (field == "description") {
            out = node->description;
            return true;
        }
        if (field == "run_mode") {
            out = node->run_mode;
            return true;
        }
        return false;
    };

    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        const size_t open = text.find("{{", i);
        if (open == std::string::npos) {
            out.append(text, i, std::string::npos);
            break;
        }
        out.append(text, i, open - i);
        const size_t close = text.find("}}", open + 2);
        if (close == std::string::npos) {
            out.append(text, open, std::string::npos);
            break;
        }
        const std::string raw_key =
            trim_copy(text.substr(open + 2, close - open - 2));
        if (raw_key.empty()) {
            out.append(text, open, close + 2 - open);
            i = close + 2;
            continue;
        }
        std::string value;
        bool resolved = false;
        if (raw_key.rfind("node.", 0) == 0) {
            resolved = node_field(raw_key, value);
            if (!resolved && node && raw_key == "node.id") {
                value = node->id;
                resolved = true;
            }
        } else if (raw_key == "AGENT" || raw_key == "agent" ||
                   raw_key == "ROLE" || raw_key == "role" ||
                   raw_key == "slot" || raw_key == "endpoint" ||
                   raw_key == "min_tier" || raw_key == "title" ||
                   raw_key == "run_mode") {
            resolved = node_field(raw_key, value);
        }
        if (!resolved) {
            auto bit = builtins_.find(raw_key);
            if (bit != builtins_.end()) {
                value = bit->second;
                resolved = true;
            } else if (raw_key == "task" || raw_key == "round" ||
                       raw_key == "repo" || raw_key == "mainline") {
                value.clear();
                resolved = true;
            }
        }
        if (!resolved) {
            for (const auto & v : variables_) {
                if (v.name == raw_key) {
                    value = v.value;
                    resolved = true;
                    break;
                }
            }
        }
        if (!resolved) {
            add_unique(undefined, raw_key);
            out.append(text, open, close + 2 - open);
            i = close + 2;
            continue;
        }
        add_unique(used, raw_key);
        if (depth < 8 && value.find("{{") != std::string::npos) {
            value = expand_locked(value, node, undefined, used, depth + 1);
        }
        out.append(value);
        i = close + 2;
    }
    return out;
}

nlohmann::json BlueprintStore::preview_prompt(
    const nlohmann::json & req) const {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string id = req.is_object() ? json_string(req, "id", "")
                                           : std::string();
    const BlueprintNode * existing = id.empty() ? nullptr : find_locked(id);
    BlueprintNode temp;
    const BlueprintNode * node = existing;
    if (req.is_object() && req.contains("node") && req["node"].is_object()) {
        if (existing) temp = *existing;
        if (!existing) {
            temp.id = id.empty() ? "preview" : id;
            temp.title = temp.id;
            temp.role = "developer";
            temp.slot = "s0";
        }
        const auto & ov = req["node"];
        if (ov.contains("title") && ov["title"].is_string()) {
            temp.title = ov["title"].get<std::string>();
        }
        if (ov.contains("role") && ov["role"].is_string()) {
            temp.role = ov["role"].get<std::string>();
        }
        if (ov.contains("slot") && ov["slot"].is_string()) {
            temp.slot = ov["slot"].get<std::string>();
        }
        if (ov.contains("endpoint")) {
            temp.endpoint = ov["endpoint"].is_string()
                                ? ov["endpoint"].get<std::string>()
                                : std::string();
        }
        if (ov.contains("min_tier")) {
            temp.min_tier = parse_min_tier(ov["min_tier"], 0);
        }
        if (ov.contains("description") && ov["description"].is_string()) {
            temp.description = ov["description"].get<std::string>();
        }
        if (ov.contains("run_mode") && ov["run_mode"].is_string()) {
            bool ok = true;
            const std::string norm =
                run_mode_norm(ov["run_mode"].get<std::string>(), ok);
            if (ok) temp.run_mode = norm;
        }
        if (!existing && ov.contains("id") && ov["id"].is_string()) {
            temp.id = ov["id"].get<std::string>();
        }
        node = &temp;
    } else if (!existing && req.is_object() && req.contains("node") &&
               req["node"].is_object()) {
        node = &temp;
    }
    std::string template_text;
    if (req.is_object() && req.contains("prompt") && req["prompt"].is_string()) {
        template_text = req["prompt"].get<std::string>();
    } else if (existing) {
        template_text = existing->prompt;
    }
    std::vector<std::string> undefined;
    std::vector<std::string> used;
    const std::string expanded =
        expand_locked(template_text, node, &undefined, &used, 0);
    return nlohmann::json{{"expanded", expanded},
                          {"undefined", undefined},
                          {"used", used}};
}

nlohmann::json BlueprintStore::export_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    nlohmann::json variables = nlohmann::json::array();
    for (const auto & v : variables_) {
        variables.push_back({{"name", v.name},
                             {"value", v.value},
                             {"description", v.description}});
    }
    nlohmann::json nodes = nlohmann::json::array();
    for (const auto & node : nodes_) {
        nlohmann::json j = {
            {"id", node.id},
            {"title", node.title},
            {"role", node.role},
            {"slot", node.slot},
            {"endpoint", node.endpoint},
            {"min_tier", node.min_tier},
            {"description", node.description},
            {"prompt", node.prompt},
            {"enabled", node.enabled},
            {"run_mode", node.run_mode},
            {"after", node.after},
            {"caps", node.caps},
            {"requirements", node.requirements},
            {"custom_script", node.custom_script},
        };
        if (node.custom_script) j["script"] = node.script;
        nodes.push_back(std::move(j));
    }
    return nlohmann::json{{"version", 2},
                          {"variables", variables},
                          {"nodes", nodes}};
}

bool BlueprintStore::import_json(const nlohmann::json & doc,
                                 bool replace_variables,
                                 nlohmann::json & report,
                                 std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!doc.is_object()) {
        err = "import document must be a JSON object";
        return false;
    }
    const auto backup_nodes = nodes_;
    const auto backup_vars = variables_;
    report = {{"added", 0},
              {"updated", 0},
              {"skipped", 0},
              {"variables", 0},
              {"warnings", nlohmann::json::array()}};
    auto warn = [&](const std::string & w) {
        report["warnings"].push_back(w);
    };

    if (doc.contains("variables") && doc["variables"].is_array()) {
        std::vector<BlueprintVariable> incoming;
        for (const auto & item : doc["variables"]) {
            if (!item.is_object()) continue;
            BlueprintVariable v;
            v.name = trim_copy(json_string(item, "name", ""));
            if (!valid_variable_name(v.name) ||
                is_reserved_variable(v.name)) {
                warn("skipped variable with invalid/reserved name: " + v.name);
                continue;
            }
            v.value = item.contains("value") && item["value"].is_string()
                          ? item["value"].get<std::string>()
                          : (item.contains("value") && !item["value"].is_null()
                                 ? item["value"].dump()
                                 : std::string());
            v.description = json_string(item, "description", "");
            bool merged = false;
            for (auto & existing : incoming) {
                if (existing.name == v.name) {
                    existing = v;
                    merged = true;
                    break;
                }
            }
            if (!merged) incoming.push_back(v);
        }
        if (replace_variables) {
            variables_ = incoming;
            report["variables"] = (int) variables_.size();
        } else {
            int changed = 0;
            for (const auto & v : incoming) {
                bool found = false;
                for (auto & existing : variables_) {
                    if (existing.name == v.name) {
                        existing = v;
                        found = true;
                        break;
                    }
                }
                if (!found) variables_.push_back(v);
                ++changed;
            }
            report["variables"] = changed;
        }
    }

    std::vector<BlueprintNode> incoming_nodes;
    if (doc.contains("nodes") && doc["nodes"].is_array()) {
        std::set<std::string> seen;
        for (const auto & item : doc["nodes"]) {
            if (!item.is_object()) continue;
            BlueprintNode node;
            node.id = json_string(item, "id", "");
            if (!valid_node_id(node.id)) {
                report["skipped"] = report["skipped"].get<int>() + 1;
                warn("skipped node with invalid id: " + node.id);
                continue;
            }
            if (seen.count(node.id)) {
                report["skipped"] = report["skipped"].get<int>() + 1;
                warn("skipped duplicate node: " + node.id);
                continue;
            }
            load_node_fields(item, node);
            node.script = json_string(item, "script", "");
            node.custom_script = node.custom_script && !node.script.empty();
            if (node.script.empty()) {
                node.script = generate_script_locked(node.id, node.role);
            }
            if (node.script.empty()) {
                report["skipped"] = report["skipped"].get<int>() + 1;
                warn("skipped node without usable script: " + node.id);
                continue;
            }
            seen.insert(node.id);
            incoming_nodes.push_back(std::move(node));
        }
    } else if (doc.contains("nodes")) {
        err = "'nodes' must be an array";
        nodes_ = backup_nodes;
        variables_ = backup_vars;
        return false;
    }

    // Validate dependencies against the union of existing + incoming nodes.
    std::set<std::string> universe;
    for (const auto & n : nodes_) universe.insert(n.id);
    for (const auto & n : incoming_nodes) universe.insert(n.id);
    for (auto & node : incoming_nodes) {
        std::vector<std::string> cleaned;
        for (const auto & dep : node.after) {
            if (dep == node.id) {
                warn("removed self dependency for " + node.id);
                continue;
            }
            if (!universe.count(dep)) {
                warn("removed unknown dependency '" + dep + "' from " +
                     node.id);
                continue;
            }
            cleaned.push_back(dep);
        }
        node.after = std::move(cleaned);
    }

    for (auto & node : incoming_nodes) {
        BlueprintNode * existing = find_locked(node.id);
        if (existing) {
            *existing = node;
            report["updated"] = report["updated"].get<int>() + 1;
        } else {
            nodes_.push_back(node);
            report["added"] = report["added"].get<int>() + 1;
        }
    }
    // Reject dependency cycles introduced by the import.
    {
        std::set<std::string> done;
        std::set<std::string> active;
        std::function<bool(const std::string &)> visit =
            [&](const std::string & id) -> bool {
            if (active.count(id)) return false;
            if (done.count(id)) return true;
            active.insert(id);
            const BlueprintNode * n = find_locked(id);
            if (n) {
                for (const auto & dep : n->after) {
                    if (!visit(dep)) return false;
                }
            }
            active.erase(id);
            done.insert(id);
            return true;
        };
        bool acyclic = true;
        for (const auto & n : nodes_) {
            if (!visit(n.id)) {
                acyclic = false;
                break;
            }
        }
        if (!acyclic) {
            nodes_ = backup_nodes;
            variables_ = backup_vars;
            err = "import would create a dependency cycle";
            return false;
        }
    }
    if (!save_locked(err)) {
        nodes_ = backup_nodes;
        variables_ = backup_vars;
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
    EndpointsFn endpoints;
    JsonActionFn endpoint_save;
    JsonActionFn endpoint_delete;
    JsonActionFn endpoint_probe;
    JsonActionFn local_control;
    BlueprintStore * store = nullptr;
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
                if (text.find("iteration") != std::string::npos &&
                    text.find("start") != std::string::npos) {
                    a["stage"] = "implementing";
                } else if (text.find("preparing") != std::string::npos) {
                    a["stage"] = "preparing";
                } else if (text.find("implementing") != std::string::npos) {
                    a["stage"] = "implementing";
                } else if (text.find("self-review") != std::string::npos) {
                    a["stage"] = "self_review";
                } else if (text.find("cross-review") != std::string::npos) {
                    a["stage"] = "cross_review";
                } else if (text.find("verdict=") != std::string::npos) {
                    a["stage"] = "reviewing";
                } else if (text.find("merge") != std::string::npos) {
                    a["stage"] = "merging";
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

    void reset_live() {
        std::lock_guard<std::mutex> lock(mu);
        agents = nlohmann::json::object();
        pair = nlohmann::json::object();
        pending.clear();
        round = 0;
        mainline.clear();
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

        if (store) {
            try {
                base["variables"] = store->variables_json();
                base["builtins"] = store->builtins_json();
            } catch (...) {
            }
        }
        if (!base.contains("endpoints") && endpoints) {
            try {
                base["endpoints"] = endpoints();
            } catch (...) {
            }
        }
        base["edges"] = build_edges(base);
        return base;
    }

    nlohmann::json build_edges(const nlohmann::json & base) const {
        nlohmann::json edges = nlohmann::json::array();
        for (const auto & node : base["nodes"]) {
            if (!node.is_object()) continue;
            const std::string id = node.value("id", "");
            const bool active = node.value("status", "") == "thinking";
            edges.push_back({{"from", "assistant"}, {"to", id},
                             {"kind", "dispatch"}, {"active", active}});
            edges.push_back({{"from", "mainline"}, {"to", id},
                             {"kind", "sync"}, {"active", false}});
            if (node.contains("after") && node["after"].is_array()) {
                for (const auto & dep : node["after"]) {
                    if (dep.is_string()) {
                        edges.push_back({{"from", dep.get<std::string>()},
                                         {"to", id},
                                         {"kind", "after"},
                                         {"active", active}});
                    }
                }
            }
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
        return edges;
    }

    static void reply_json(httplib::Response & res, int status,
                           const nlohmann::json & body) {
        res.status = status;
        res.set_content(body.dump(), "application/json");
    }

    static bool parse_body(const httplib::Request & req, httplib::Response & res,
                           nlohmann::json & body) {
        body = nlohmann::json::parse(req.body, nullptr, false);
        if (body.is_discarded()) {
            reply_json(res, 400, {{"ok", false}, {"error", "invalid json"}});
            return false;
        }
        return true;
    }

    nlohmann::json run_action(const JsonActionFn & fn,
                              const nlohmann::json & body,
                              const char * unavailable) {
        if (!fn) return {{"ok", false}, {"error", unavailable}};
        try {
            nlohmann::json result = fn(body);
            if (!result.is_object()) {
                result = {{"ok", true}, {"result", result}};
            }
            if (!result.contains("ok")) result["ok"] = true;
            return result;
        } catch (const std::exception & e) {
            return {{"ok", false}, {"error", e.what()}};
        } catch (...) {
            return {{"ok", false}, {"error", "action failed"}};
        }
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
        server->Get("/api/endpoints", [this](const httplib::Request &,
                                             httplib::Response & res) {
            nlohmann::json body = {{"tiers", nlohmann::json::array()},
                                   {"endpoints", nlohmann::json::array()},
                                   {"local", ""}};
            if (endpoints) {
                try {
                    nlohmann::json got = endpoints();
                    if (got.is_array()) {
                        body["endpoints"] = got;
                    } else if (got.is_object()) {
                        body = got;
                        if (!body.contains("tiers")) {
                            body["tiers"] = nlohmann::json::array();
                        }
                        if (!body.contains("endpoints")) {
                            body["endpoints"] = nlohmann::json::array();
                        }
                    }
                } catch (const std::exception & e) {
                    body["error"] = e.what();
                }
            }
            reply_json(res, 200, body);
        });
        server->Get("/api/variables", [this](const httplib::Request &,
                                             httplib::Response & res) {
            if (!store) {
                reply_json(res, 200,
                           {{"variables", nlohmann::json::array()},
                            {"builtins", nlohmann::json::object()},
                            {"reserved",
                             {"task", "round", "repo", "mainline", "agent",
                              "role", "title", "slot", "endpoint", "min_tier",
                              "node", "AGENT", "ROLE", "sid"}}});
                return;
            }
            reply_json(res, 200,
                       {{"variables", store->variables_json()},
                        {"builtins", store->builtins_json()},
                        {"reserved",
                         {"task", "round", "repo", "mainline", "agent", "role",
                          "title", "slot", "endpoint", "min_tier", "node",
                          "AGENT", "ROLE", "sid"}}});
        });
        server->Post("/api/variables", [this](const httplib::Request & req,
                                              httplib::Response & res) {
            if (!store) {
                reply_json(res, 400,
                           {{"ok", false},
                            {"error", "blueprint store is not attached"}});
                return;
            }
            nlohmann::json body;
            if (!parse_body(req, res, body)) return;
            std::string err;
            const bool ok = store->set_variables(body, err);
            reply_json(res, ok ? 200 : 400,
                       {{"ok", ok},
                        {"error", err},
                        {"variables", store->variables_json()},
                        {"builtins", store->builtins_json()}});
        });
        server->Post("/api/prompt/preview", [this](const httplib::Request & req,
                                                   httplib::Response & res) {
            if (!store) {
                reply_json(res, 400,
                           {{"ok", false},
                            {"error", "blueprint store is not attached"}});
                return;
            }
            nlohmann::json body;
            if (!parse_body(req, res, body)) return;
            nlohmann::json preview = store->preview_prompt(body);
            preview["ok"] = true;
            reply_json(res, 200, preview);
        });
        server->Post("/api/nodes/reorder", [this](const httplib::Request & req,
                                                  httplib::Response & res) {
            if (!store) {
                reply_json(res, 400,
                           {{"ok", false},
                            {"error", "blueprint store is not attached"}});
                return;
            }
            nlohmann::json body;
            if (!parse_body(req, res, body)) return;
            if (!body.is_object() || !body.contains("ids") ||
                !body["ids"].is_array()) {
                reply_json(res, 400,
                           {{"ok", false},
                            {"error", "ids array is required"}});
                return;
            }
            std::vector<std::string> ids;
            for (const auto & id : body["ids"]) {
                if (id.is_string()) ids.push_back(id.get<std::string>());
            }
            std::string err;
            const bool ok = store->reorder_nodes(ids, err);
            reply_json(res, ok ? 200 : 400,
                       {{"ok", ok}, {"error", err}});
        });
        server->Get("/api/export", [this](const httplib::Request &,
                                          httplib::Response & res) {
            if (!store) {
                reply_json(res, 400,
                           {{"ok", false},
                            {"error", "blueprint store is not attached"}});
                return;
            }
            reply_json(res, 200, store->export_json());
        });
        server->Get("/api/blueprint/export",
                    [this](const httplib::Request &, httplib::Response & res) {
                        if (!store) {
                            reply_json(res, 400,
                                       {{"ok", false},
                                        {"error",
                                         "blueprint store is not attached"}});
                            return;
                        }
                        reply_json(res, 200, store->export_json());
                    });
        server->Post("/api/import", [this](const httplib::Request & req,
                                           httplib::Response & res) {
            if (!store) {
                reply_json(res, 400,
                           {{"ok", false},
                            {"error", "blueprint store is not attached"}});
                return;
            }
            nlohmann::json body;
            if (!parse_body(req, res, body)) return;
            const bool replace_variables =
                body.is_object() && body.value("replace_variables", false);
            nlohmann::json doc = body;
            if (body.is_object() && body.contains("doc") &&
                body["doc"].is_object()) {
                doc = body["doc"];
            }
            nlohmann::json report;
            std::string err;
            const bool ok =
                store->import_json(doc, replace_variables, report, err);
            reply_json(res, ok ? 200 : 400,
                       {{"ok", ok}, {"error", err}, {"report", report}});
        });
        server->Post("/api/nodes", [this](const httplib::Request & req,
                                          httplib::Response & res) {
            nlohmann::json body;
            if (!parse_body(req, res, body)) return;
            std::string err;
            const bool ok = add && add(body, err);
            reply_json(res, ok ? 200 : 400, {{"ok", ok}, {"error", err}});
        });
        server->Post("/api/nodes/update", [this](const httplib::Request & req,
                                                 httplib::Response & res) {
            nlohmann::json body;
            if (!parse_body(req, res, body)) return;
            if (!body.is_object() || !body.contains("id") ||
                !body["id"].is_string()) {
                reply_json(res, 400,
                           {{"ok", false}, {"error", "id required"}});
                return;
            }
            std::string err;
            const bool ok = update && update(body["id"].get<std::string>(), body,
                                             err);
            reply_json(res, ok ? 200 : 400, {{"ok", ok}, {"error", err}});
        });
        server->Post("/api/nodes/delete", [this](const httplib::Request & req,
                                                 httplib::Response & res) {
            nlohmann::json body;
            if (!parse_body(req, res, body)) return;
            if (!body.is_object() || !body.contains("id") ||
                !body["id"].is_string()) {
                reply_json(res, 400,
                           {{"ok", false}, {"error", "id required"}});
                return;
            }
            std::string err;
            const bool ok = remove && remove(body["id"].get<std::string>(), err);
            reply_json(res, ok ? 200 : 400, {{"ok", ok}, {"error", err}});
        });
        server->Post("/api/endpoints/save", [this](const httplib::Request & req,
                                                   httplib::Response & res) {
            nlohmann::json body;
            if (!parse_body(req, res, body)) return;
            const nlohmann::json result =
                run_action(endpoint_save, body,
                           "endpoint editing is not available in this session");
            reply_json(res, result.value("ok", false) ? 200 : 400, result);
        });
        server->Post("/api/endpoints/delete",
                     [this](const httplib::Request & req,
                            httplib::Response & res) {
                         nlohmann::json body;
                         if (!parse_body(req, res, body)) return;
                         const nlohmann::json result =
                             run_action(endpoint_delete, body,
                                        "endpoint editing is not available in this session");
                         reply_json(res, result.value("ok", false) ? 200 : 400,
                                    result);
                     });
        server->Post("/api/endpoints/probe",
                     [this](const httplib::Request & req,
                            httplib::Response & res) {
                         nlohmann::json body;
                         if (!parse_body(req, res, body)) return;
                         const nlohmann::json result =
                             run_action(endpoint_probe, body,
                                        "endpoint probing is not available in this session");
                         reply_json(res, result.value("ok", false) ? 200 : 400,
                                    result);
                     });
        server->Post("/api/local/control",
                     [this](const httplib::Request & req,
                            httplib::Response & res) {
                         nlohmann::json body;
                         if (!parse_body(req, res, body)) return;
                         const nlohmann::json result =
                             run_action(local_control, body,
                                        "local server control is not available in this session");
                         reply_json(res, result.value("ok", false) ? 200 : 400,
                                    result);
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

void BlueprintServer::set_endpoints_provider(EndpointsFn fn) {
    impl_->endpoints = std::move(fn);
}

void BlueprintServer::set_endpoint_save(JsonActionFn fn) {
    impl_->endpoint_save = std::move(fn);
}

void BlueprintServer::set_endpoint_delete(JsonActionFn fn) {
    impl_->endpoint_delete = std::move(fn);
}

void BlueprintServer::set_endpoint_probe(JsonActionFn fn) {
    impl_->endpoint_probe = std::move(fn);
}

void BlueprintServer::set_local_control(JsonActionFn fn) {
    impl_->local_control = std::move(fn);
}

void BlueprintServer::set_store(BlueprintStore * store) {
    impl_->store = store;
}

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

void BlueprintServer::reset_live() { impl_->reset_live(); }

} // namespace app

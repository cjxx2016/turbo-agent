#include "requirement_store.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace app {
namespace {

std::string trim(std::string s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string upper(std::string s) {
    for (char & c : s) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string json_string(const nlohmann::json & j, const char * key,
                        const std::string & fallback = {}) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : fallback;
}

bool contains_agent(const std::vector<std::string> & agents,
                    const std::string & id) {
    return std::find(agents.begin(), agents.end(), id) != agents.end();
}

std::string first_text(const nlohmann::json & j) {
    for (const char * key :
         {"text", "requirement", "content", "description", "statement"}) {
        const auto it = j.find(key);
        if (it != j.end() && it->is_string() && !it->get<std::string>().empty()) {
            return it->get<std::string>();
        }
    }
    return {};
}

// Locate a JSON payload inside a fenced / chatty model response.
std::string json_payload(std::string text) {
    text = trim(std::move(text));
    const size_t fence = text.find("```");
    if (fence != std::string::npos) {
        size_t start = text.find('\n', fence);
        if (start == std::string::npos) start = fence + 3;
        else ++start;
        const size_t end = text.find("```", start);
        if (end != std::string::npos) {
            text = trim(text.substr(start, end - start));
        }
    }
    const size_t arr = text.find('[');
    const size_t obj = text.find('{');
    if (arr != std::string::npos &&
        (obj == std::string::npos || arr < obj)) {
        const size_t end = text.rfind(']');
        if (end != std::string::npos && end > arr) {
            return text.substr(arr, end - arr + 1);
        }
    }
    if (obj != std::string::npos) {
        const size_t end = text.rfind('}');
        if (end != std::string::npos && end > obj) {
            return text.substr(obj, end - obj + 1);
        }
    }
    return text;
}

} // namespace

RequirementStore::RequirementStore(std::string run_dir)
    : path_(std::filesystem::u8path(run_dir) / "requirements.json") {}

RequirementStore::~RequirementStore() = default;

bool RequirementStore::load(std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    items_.clear();
    task_.clear();
    next_id_ = 1;
    std::ifstream in(path_, std::ios::binary);
    if (!in) {
        loaded_ = true;
        err.clear();
        return true;
    }
    std::string text((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    const auto root = nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        err = "cannot parse requirements file: " + path_.u8string();
        return false;
    }
    task_ = root.value("task", "");
    next_id_ = std::max(1, root.value("next_id", 1));
    if (root.contains("items") && root["items"].is_array()) {
        for (const auto & j : root["items"]) {
            if (!j.is_object()) continue;
            RequirementItem item;
            item.id = j.value("id", "");
            item.kind = upper(j.value("kind", "REQUIREMENT"));
            item.text = j.value("text", "");
            item.scope = j.value("scope", "global");
            item.source = j.value("source", "assistant");
            item.hard = j.value("hard", item.kind == "HARD" ||
                                           item.kind == "FORBIDDEN");
            item.version = j.value("version", 1);
            if (j.contains("agents") && j["agents"].is_array()) {
                for (const auto & a : j["agents"]) {
                    if (a.is_string()) item.agents.push_back(a.get<std::string>());
                }
            }
            if (!item.text.empty()) items_.push_back(std::move(item));
        }
    }
    loaded_ = true;
    err.clear();
    return true;
}

bool RequirementStore::save_locked(std::string & err) {
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    nlohmann::json root = {
        {"version", 1},
        {"task", task_},
        {"next_id", next_id_},
        {"items", nlohmann::json::array()},
    };
    for (const auto & item : items_) {
        root["items"].push_back({
            {"id", item.id},
            {"kind", item.kind},
            {"text", item.text},
            {"scope", item.scope},
            {"source", item.source},
            {"hard", item.hard},
            {"version", item.version},
            {"agents", item.agents},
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

bool RequirementStore::reset(const std::string & task, std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    items_.clear();
    task_ = task;
    next_id_ = 1;
    loaded_ = true;
    return save_locked(err);
}

RequirementItem RequirementStore::normalize_locked(
    const nlohmann::json & req, std::string & err) {
    RequirementItem item;
    if (!req.is_object()) {
        err = "requirement must be an object";
        return item;
    }
    item.text = trim(first_text(req));
    if (item.text.empty()) {
        err = "requirement has no text";
        return item;
    }
    item.kind = upper(json_string(req, "kind", "REQUIREMENT"));
    if (item.kind.empty()) item.kind = "REQUIREMENT";
    item.scope = json_string(req, "scope", "global");
    item.source = json_string(req, "source", "assistant");
    item.hard = req.value("hard", item.kind == "HARD" ||
                                     item.kind == "FORBIDDEN");
    item.version = std::max(1, req.value("version", 1));

    if (req.contains("agents") && req["agents"].is_array()) {
        for (const auto & a : req["agents"]) {
            if (a.is_string() && !a.get<std::string>().empty()) {
                item.agents.push_back(a.get<std::string>());
            }
        }
    } else {
        const std::string agent = json_string(req, "agent", "");
        if (!agent.empty()) item.agents.push_back(agent);
    }
    if (!item.agents.empty() && (item.scope.empty() || item.scope == "global")) {
        item.scope = "agents";
    }
    if (item.scope.rfind("agent:", 0) == 0 &&
        item.scope.size() > 6) {
        item.agents.push_back(item.scope.substr(6));
    }

    item.id = json_string(req, "id", "");
    if (item.id.empty()) {
        item.id = "R" + std::to_string(next_id_++);
    } else {
        const auto duplicate =
            std::find_if(items_.begin(), items_.end(),
                         [&](const RequirementItem & i) { return i.id == item.id; });
        if (duplicate != items_.end()) {
            item.id = "R" + std::to_string(next_id_++);
        }
    }
    err.clear();
    return item;
}

bool RequirementStore::put(const nlohmann::json & req, std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    RequirementItem item = normalize_locked(req, err);
    if (!err.empty()) return false;
    for (const auto & existing : items_) {
        if (existing.text == item.text && existing.agents == item.agents) {
            err.clear();
            return true;
        }
    }
    items_.push_back(std::move(item));
    return save_locked(err);
}

int RequirementStore::import_json(const std::string & text, std::string & err) {
    const std::string payload = json_payload(text);
    auto root = nlohmann::json::parse(payload, nullptr, false);
    if (root.is_discarded()) {
        err = "requirements are not valid JSON";
        return 0;
    }
    std::vector<nlohmann::json> input;
    if (root.is_array()) {
        for (const auto & j : root) input.push_back(j);
    } else if (root.is_object() && root.contains("requirements") &&
               root["requirements"].is_array()) {
        for (const auto & j : root["requirements"]) input.push_back(j);
    } else if (root.is_object()) {
        input.push_back(root);
    } else {
        err = "requirements must be a JSON array or object";
        return 0;
    }

    std::lock_guard<std::mutex> lock(mu_);
    int added = 0;
    for (const auto & j : input) {
        std::string item_err;
        RequirementItem item = normalize_locked(j, item_err);
        if (!item_err.empty()) continue;
        bool duplicate = false;
        for (const auto & existing : items_) {
            if (existing.text == item.text &&
                existing.agents == item.agents) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        items_.push_back(std::move(item));
        ++added;
    }
    if (added == 0) {
        err = "no requirements found";
        return 0;
    }
    if (!save_locked(err)) return 0;
    return added;
}

bool RequirementStore::remove(const std::string & id, std::string & err) {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = std::find_if(
        items_.begin(), items_.end(),
        [&](const RequirementItem & item) { return item.id == id; });
    if (it == items_.end()) {
        err = "unknown requirement: " + id;
        return false;
    }
    items_.erase(it);
    return save_locked(err);
}

bool RequirementStore::applies(const RequirementItem & item,
                               const std::string & agent_id) const {
    if (agent_id.empty()) return true; // all
    if (!item.agents.empty()) return contains_agent(item.agents, agent_id);
    if (item.scope.empty() || item.scope == "global") return true;
    if (item.scope == agent_id) return true;
    if (item.scope == "agent:" + agent_id) return true;
    if (item.scope == "node:" + agent_id) return true;
    return false;
}

nlohmann::json RequirementStore::list_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    nlohmann::json out = nlohmann::json::array();
    for (const auto & item : items_) {
        out.push_back({
            {"id", item.id},
            {"kind", item.kind},
            {"text", item.text},
            {"scope", item.scope},
            {"source", item.source},
            {"hard", item.hard},
            {"version", item.version},
            {"agents", item.agents},
        });
    }
    return out;
}

nlohmann::json RequirementStore::for_agent(const std::string & agent_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    nlohmann::json out = nlohmann::json::array();
    for (const auto & item : items_) {
        if (!applies(item, agent_id)) continue;
        out.push_back({
            {"id", item.id},
            {"kind", item.kind},
            {"text", item.text},
            {"scope", item.scope},
            {"source", item.source},
            {"hard", item.hard},
            {"version", item.version},
            {"agents", item.agents},
        });
    }
    return out;
}

std::string RequirementStore::digest_items(
    const std::vector<const RequirementItem *> & items) const {
    if (items.empty()) return {};
    std::ostringstream out;
    for (const auto * item : items) {
        out << "[" << item->id << "][" << item->kind << "]";
        if (item->hard) out << "[HARD]";
        if (!item->agents.empty()) {
            out << "[agents:";
            for (size_t i = 0; i < item->agents.size(); ++i) {
                if (i) out << ",";
                out << item->agents[i];
            }
            out << "]";
        } else if (!item->scope.empty() && item->scope != "global") {
            out << "[" << item->scope << "]";
        }
        out << " " << item->text << "\n";
    }
    return out.str();
}

std::string RequirementStore::digest(const std::string & agent_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<const RequirementItem *> selected;
    for (const auto & item : items_) {
        if (applies(item, agent_id)) selected.push_back(&item);
    }
    return digest_items(selected);
}

std::string RequirementStore::digest_all() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<const RequirementItem *> selected;
    selected.reserve(items_.size());
    for (const auto & item : items_) selected.push_back(&item);
    return digest_items(selected);
}

int RequirementStore::count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return static_cast<int>(items_.size());
}

std::string RequirementStore::task() const {
    std::lock_guard<std::mutex> lock(mu_);
    return task_;
}

} // namespace app

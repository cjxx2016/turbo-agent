#pragma once

// Per-task structured requirements. The assistant extracts these from the
// user's request and the enabled node prompts, stores them, and every agent
// prompt can reference the subset that applies to it. The store is generic:
// it does not know how a requirement is satisfied, only how it is scoped,
// versioned and rendered into a stable digest.

#include "../json.hpp"

#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace app {

struct RequirementItem {
    std::string id;
    std::string kind;   // HARD | SOURCE | FACTUAL | FORMAT | FORBIDDEN | ...
    std::string text;
    std::string scope;  // global | agent:<id> | node:<id>
    std::string source; // user | assistant | node | plan
    bool hard = false;
    int version = 1;
    std::vector<std::string> agents;
};

class RequirementStore {
public:
    explicit RequirementStore(std::string run_dir);
    ~RequirementStore();

    RequirementStore(const RequirementStore &) = delete;
    RequirementStore & operator=(const RequirementStore &) = delete;

    bool load(std::string & err);
    bool reset(const std::string & task, std::string & err);
    // Parses a JSON array (or {"requirements": [...]}) and stores the items.
    // Returns the number stored. `err` is set when the text is not parseable.
    int import_json(const std::string & text, std::string & err);
    bool put(const nlohmann::json & req, std::string & err);
    bool remove(const std::string & id, std::string & err);

    nlohmann::json list_json() const;
    nlohmann::json for_agent(const std::string & agent_id) const;
    std::string digest(const std::string & agent_id) const;
    std::string digest_all() const;
    int count() const;
    std::string task() const;

private:
    bool save_locked(std::string & err);
    RequirementItem normalize_locked(const nlohmann::json & req,
                                     std::string & err);
    bool applies(const RequirementItem & item,
                 const std::string & agent_id) const;
    std::string digest_items(const std::vector<const RequirementItem *> & items)
        const;

    mutable std::mutex mu_;
    std::filesystem::path path_;
    std::string task_;
    std::vector<RequirementItem> items_;
    int next_id_ = 1;
    bool loaded_ = false;
};

} // namespace app

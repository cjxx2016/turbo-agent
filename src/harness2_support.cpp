// harness2 engine: recursive agent harnessing after the Harness^2 method.
// One task = propose-probe-compose recursion over an editable harness tree,
// blind selection among anonymized rollouts, then experience reflection into
// a cross-task library. All model-visible evidence lives on disk under
// .turbo-agent/h2/<task-id>/; prompts are short pointers into that tree.

#include "harness2.h"
#include "agent.h"
#include "tools.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;
using nlohmann::json;
#include "harness2_internal.h"

namespace h2 {
namespace detail {

const size_t ALWAYS_ON_CAP = 8000;
const char * ALWAYS_ON_FILES[] = {
    "systemprompt.md", "guardrails.md", "memory.md", "tool_guidance.md",
};

// ---------------------------------------------------------------- small text

std::string get_str(const json & j, const char * key, const std::string & dflt = "") {
    auto it = j.find(key);
    if (it != j.end() && it->is_string()) {
        return it->get_ref<const std::string &>();
    }
    return dflt;
}

std::string brief(const std::string & s, size_t max_len) {
    std::string r;
    for (char c : s) {
        r += (c == '\n' || c == '\r') ? ' ' : c;
        if (r.size() >= max_len) {
            r += "...";
            break;
        }
    }
    return r;
}

std::string tagged(const std::string & text, const std::string & tag) {
    const std::string open = "<" + tag + ">";
    const std::string close = "</" + tag + ">";
    const size_t begin = text.find(open);
    if (begin == std::string::npos) {
        return {};
    }
    const size_t end = text.find(close, begin + open.size());
    if (end == std::string::npos) {
        return {};
    }
    return text.substr(begin + open.size(), end - begin - open.size());
}

std::string trim_copy(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t b = 0;
    while (b < s.size() && (s[b] == '\n' || s[b] == '\r' || s[b] == ' ' || s[b] == '\t')) {
        ++b;
    }
    return s.substr(b);
}

std::string join_lines(const std::vector<std::string> & parts, const char * sep) {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (!parts[i].empty()) {
            if (!out.empty()) {
                out += sep;
            }
            out += parts[i];
        }
    }
    return out;
}

std::string read_text(const fs::path & p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

bool write_text(const fs::path & p, const std::string & content, std::string & err) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    return tools::write_file(p.u8string(), content, err);
}

std::string timestamp_id() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    char buf[64];
    snprintf(buf, sizeof(buf), "t%04d%02d%02d-%02d%02d%02d",
             t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return buf;
}

// ------------------------------------------------------------------- surface

bool is_always_on(const std::string & rel) {
    for (const char * f : ALWAYS_ON_FILES) {
        if (rel == f) {
            return true;
        }
    }
    return false;
}

bool on_surface(const std::string & rel) {
    if (is_always_on(rel)) {
        return true;
    }
    if (rel.size() >= 17 && rel.rfind("skills/", 0) == 0 &&
        rel.compare(rel.size() - 9, 9, "/SKILL.md") == 0) {
        std::string mid = rel.substr(7, rel.size() - 16);
        return !mid.empty() && mid.find('/') == std::string::npos;
    }
    if (rel.size() > 8 && rel.rfind("scripts/", 0) == 0) {
        std::string name = rel.substr(8);
        return !name.empty() && name.find('/') == std::string::npos;
    }
    return false;
}

std::string skill_name_of(const std::string & rel) {
    return rel.substr(7, rel.size() - 7 - 9);
}

Tree read_tree_at(const fs::path & dir) {
    Tree out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return out;
    }
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code sec;
        if (!it->is_regular_file(sec) || sec) {
            continue;
        }
        std::string rel = it->path().lexically_relative(dir).generic_u8string();
        if (!on_surface(rel)) {
            continue;
        }
        out[rel] = read_text(it->path());
    }
    return out;
}

void delete_surface_files(const fs::path & dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return;
    }
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code sec;
        if (it->is_regular_file(sec) && !sec) {
            std::string rel = it->path().lexically_relative(dir).generic_u8string();
            if (on_surface(rel)) {
                std::error_code rmv;
                fs::remove(it->path(), rmv);
            }
        }
    }
}

bool write_tree(const fs::path & dir, const Tree & tree, std::string & err) {
    try {
        fs::create_directories(dir); // the dir exists even for an empty tree
        delete_surface_files(dir);
        for (const auto & kv : tree) {
            fs::path dest = dir / fs::u8path(kv.first);
            std::error_code ec;
            fs::create_directories(dest.parent_path(), ec);
            std::string werr;
            if (!tools::write_file(dest.u8string(), kv.second, werr)) {
                err = werr;
                return false;
            }
        }
    } catch (const std::exception & e) {
        err = e.what();
        return false;
    }
    return true;
}

// "key: value" on some early non-empty line of the body
std::string front_value(const std::string & body, const std::string & key) {
    std::istringstream in(body);
    std::string line;
    int seen = 0;
    while (std::getline(in, line) && seen++ < 8) {
        std::string t = trim_copy(line);
        if (t.rfind(key + ":", 0) == 0) {
            return trim_copy(t.substr(key.size() + 1));
        }
    }
    return {};
}

// validate the harvested tree; auto-appends missing skill trigger lines
// (autotrigger) like the reference implementation. Returns "" when the tree
// is acceptable, else every error in one message that is fed back to the
// editing model for its single retry.
std::string validate_tree(Tree & tree) {
    std::vector<std::string> errs;

    std::string trigger_target = "systemprompt.md";
    for (const auto & kv : tree) {
        if (kv.first.size() >= 17 && kv.first.rfind("skills/", 0) == 0 &&
            kv.first.compare(kv.first.size() - 9, 9, "/SKILL.md") == 0) {
            std::string desc = front_value(kv.second, "description");
            if (desc.empty()) {
                errs.push_back(kv.first + ": first content line must be 'description: <when to load it>'");
            }
        }
        if (kv.first.size() > 8 && kv.first.rfind("scripts/", 0) == 0 && kv.second.empty()) {
            errs.push_back(kv.first + ": script file is empty");
        }
    }

    // autotrigger: a skill name must appear in an always-on file
    std::string always_on_text;
    for (const char * f : ALWAYS_ON_FILES) {
        auto it = tree.find(f);
        if (it != tree.end()) {
            always_on_text += it->second;
        }
    }
    for (const auto & kv : tree) {
        if (kv.first.size() < 17 || kv.first.rfind("skills/", 0) != 0 ||
            kv.first.compare(kv.first.size() - 9, 9, "/SKILL.md") != 0) {
            continue;
        }
        std::string name = skill_name_of(kv.first);
        if (always_on_text.find(name) == std::string::npos) {
            tree[trigger_target] +=
                "- When the situation matches '" + name + "', load the '" + name + "' skill.\n";
        }
    }

    // recompute after autotrigger, then enforce the cap
    size_t always_on = 0;
    for (const char * f : ALWAYS_ON_FILES) {
        auto it = tree.find(f);
        if (it != tree.end()) {
            always_on += it->second.size();
        }
    }
    if (always_on > ALWAYS_ON_CAP) {
        errs.push_back("always-on files total " + std::to_string(always_on) +
                       " chars, cap is " + std::to_string(ALWAYS_ON_CAP) +
                       "; always-on is the most expensive option, prefer a skill");
    }

    // a skill that mentions scripts/<name> must carry that script in the tree
    std::set<std::string> scripts;
    for (const auto & kv : tree) {
        if (kv.first.size() > 8 && kv.first.rfind("scripts/", 0) == 0) {
            scripts.insert(kv.first);
        }
    }
    for (const auto & kv : tree) {
        if (kv.first.size() < 17 || kv.first.rfind("skills/", 0) != 0 ||
            kv.first.compare(kv.first.size() - 9, 9, "/SKILL.md") != 0) {
            continue;
        }
        size_t pos = 0;
        while ((pos = kv.second.find("scripts/", pos)) != std::string::npos) {
            size_t end = pos + 8;
            while (end < kv.second.size() &&
                   (isalnum((unsigned char) kv.second[end]) || kv.second[end] == '.' ||
                    kv.second[end] == '_' || kv.second[end] == '-')) {
                ++end;
            }
            std::string ref = kv.second.substr(pos, end - pos);
            if (end > pos + 8 && !scripts.count(ref)) {
                errs.push_back(kv.first + " references " + ref +
                               " but that script is not in the tree; add the file under scripts/");
            }
            pos = end;
        }
    }

    // grader-verdict tripwire: such strings must never enter the harness
    static const char * MARKERS[] = {"pass_rate", "grader expects", "grading criteria"};
    for (const auto & kv : tree) {
        for (const char * m : MARKERS) {
            if (kv.second.find(m) != std::string::npos) {
                errs.push_back(kv.first + " contains '" + m +
                               "'; files carrying grader-verdict markers are rejected");
            }
        }
    }

    std::string out;
    for (size_t i = 0; i < errs.size() && i < 12; ++i) {
        if (!out.empty()) {
            out += "\n";
        }
        out += "- " + errs[i];
    }
    return out;
}

// reject files under harness/ that are not editable components
std::string check_harness_dir(const fs::path & dir) {
    std::vector<std::string> errs;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return "harness/ is missing";
    }
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code sec;
        if (it->is_regular_file(sec) && !sec) {
            std::string rel = it->path().lexically_relative(dir).generic_u8string();
            if (!on_surface(rel) && errs.size() < 10) {
                errs.push_back("harness/" + rel + " is not an editable component; remove it");
            }
        }
    }
    std::string out;
    for (const auto & e : errs) {
        out += "- " + e + "\n";
    }
    return out;
}

// ------------------------------------------------------- system prompt build

std::string skills_listing_of_tree(const Tree & tree) {
    std::string out;
    for (const auto & kv : tree) {
        if (kv.first.size() < 17 || kv.first.rfind("skills/", 0) != 0 ||
            kv.first.compare(kv.first.size() - 9, 9, "/SKILL.md") != 0) {
            continue;
        }
        std::string name = skill_name_of(kv.first);
        std::string desc = front_value(kv.second, "description");
        out += "- " + name + (desc.empty() ? "" : ": " + desc) + "\n";
    }
    return out;
}

std::string compose_sys_suffix(const Tree & tree) {
    std::string out;
    auto section = [&](const char * rel, const char * title) {
        auto it = tree.find(rel);
        if (it != tree.end() && !it->second.empty()) {
            out += std::string("\n\n# ") + title + "\n\n" + it->second;
        }
    };
    section("systemprompt.md", "Working agreements");
    section("guardrails.md", "Guardrails");
    section("memory.md", "Long-term memory");
    section("tool_guidance.md", "Tool guidance");
    std::string skills = skills_listing_of_tree(tree);
    if (!skills.empty()) {
        out += "\n\nAvailable on-demand skills (load a matching one before acting):\n" + skills;
    }
    // a script nobody can find is dead weight: list the tree's scripts so a
    // rollout can invoke them (harness2 carries scripts inside skills, this
    // surface also allows standalone ones)
    std::string scripts;
    for (const auto & kv : tree) {
        if (kv.first.size() > 8 && kv.first.rfind("scripts/", 0) == 0) {
            scripts += "- " + kv.first + "\n";
        }
    }
    if (!scripts.empty()) {
        out += "\n\nAvailable helper scripts (run with run_command when relevant):\n" + scripts;
    }
    return out;
}

} // namespace detail

using namespace detail;

Tree read_tree(const std::string & dir) {
    return read_tree_at(fs::u8path(dir));
}

bool apply_project_harness(AgentConfig & cfg, std::string & sys_prompt,
                           const std::string & workspace) {
    const fs::path base = workspace.empty() ? fs::current_path()
                                            : fs::u8path(workspace);
    const fs::path dir = base / ".turbo-agent" / "harness";
    Tree tree = read_tree_at(dir);
    if (tree.empty()) {
        return false;
    }
    sys_prompt += compose_sys_suffix(tree);
    bool has_skills = false;
    for (const auto & kv : tree) {
        if (kv.first.rfind("skills/", 0) == 0) {
            has_skills = true;
            break;
        }
    }
    if (has_skills) {
        cfg.skills_dir = (dir / "skills").u8string();
    }
    return true;
}

bool apply_project_harness(AgentConfig & cfg, std::string & sys_prompt) {
    return apply_project_harness(cfg, sys_prompt, std::string());
}

namespace detail {

// ------------------------------------------------------ workspace primitives

bool should_skip_workspace_dir(const fs::path & path) {
    const std::string name = path.filename().u8string();
    return name == ".git" || name == ".turbo-agent" || name == "node_modules";
}

bool copy_workspace(const fs::path & from, const fs::path & to, std::string & err) {
    try {
        fs::create_directories(to);
        for (fs::recursive_directory_iterator it(from), end; it != end; ++it) {
            const auto rel = it->path().lexically_relative(from);
            if (it->is_symlink()) {
                if (it->is_directory()) {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (it->is_directory() && should_skip_workspace_dir(it->path())) {
                it.disable_recursion_pending();
                continue;
            }
            const auto dest = to / rel;
            if (it->is_directory()) {
                fs::create_directories(dest);
            } else if (it->is_regular_file()) {
                fs::create_directories(dest.parent_path());
                fs::copy_file(it->path(), dest, fs::copy_options::overwrite_existing);
            }
        }
        const auto skill_src = from / ".turbo-agent" / "skills";
        if (fs::is_directory(skill_src)) {
            fs::copy(skill_src, to / ".turbo-agent" / "skills",
                     fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        }
        const auto harness_src = from / ".turbo-agent" / "HARNESS.md";
        if (fs::is_regular_file(harness_src)) {
            fs::create_directories(to / ".turbo-agent");
            fs::copy_file(harness_src, to / ".turbo-agent" / "HARNESS.md",
                          fs::copy_options::overwrite_existing);
        }
    } catch (const std::exception & e) {
        err = e.what();
        return false;
    }
    return true;
}

bool same_file(const fs::path & a, const fs::path & b) {
    std::error_code ec;
    const auto a_size = fs::file_size(a, ec);
    if (ec) {
        return false;
    }
    const auto b_size = fs::file_size(b, ec);
    if (ec || a_size != b_size) {
        return false;
    }
    std::ifstream x(a, std::ios::binary), y(b, std::ios::binary);
    return x && y && std::equal(std::istreambuf_iterator<char>(x), std::istreambuf_iterator<char>(),
                                std::istreambuf_iterator<char>(y));
}

void list_workspace_files(const fs::path & root, std::map<std::string, fs::path> & files) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code sec;
        if (it->is_directory(sec) && should_skip_workspace_dir(it->path())) {
            it.disable_recursion_pending();
            continue;
        }
        if (!sec && it->is_regular_file(sec)) {
            files[it->path().lexically_relative(root).generic_u8string()] = it->path();
        }
    }
}

bool apply_workspace_diff(const fs::path & base, const fs::path & result,
                          const fs::path & target, std::string & err) {
    try {
        std::map<std::string, fs::path> before, after;
        list_workspace_files(base, before);
        list_workspace_files(result, after);
        for (const auto & item : before) {
            auto found = after.find(item.first);
            const auto dest = target / fs::u8path(item.first);
            if (found == after.end()) {
                std::error_code ec;
                fs::remove(dest, ec);
            } else if (!same_file(item.second, found->second)) {
                fs::create_directories(dest.parent_path());
                fs::copy_file(found->second, dest, fs::copy_options::overwrite_existing);
            }
        }
        for (const auto & item : after) {
            if (before.find(item.first) == before.end()) {
                const auto dest = target / fs::u8path(item.first);
                fs::create_directories(dest.parent_path());
                fs::copy_file(item.second, dest, fs::copy_options::overwrite_existing);
            }
        }
    } catch (const std::exception & e) {
        err = e.what();
        return false;
    }
    return true;
}


CwdRestore::CwdRestore(fs::path p, std::string c)
    : path(std::move(p)), cwd(std::move(c)) {}

CwdRestore::~CwdRestore() {
    SetCurrentDirectoryW(path.c_str());
    tools::cwd = cwd;
}

bool set_agent_cwd(const fs::path & path) {
    if (!SetCurrentDirectoryW(path.c_str())) {
        return false;
    }
    tools::cwd = path.u8string();
    return true;
}

// ------------------------------------------------------------- evidence text

std::string render_trajectory(const Agent & a) {
    std::string out;
    for (const auto & msg : a.history) {
        const std::string role = get_str(msg, "role");
        if (role == "assistant") {
            const std::string text = get_str(msg, "content");
            if (!text.empty()) {
                out += "[ASSISTANT] " + brief(text, 1200) + "\n";
            }
            if (msg.contains("tool_calls") && msg["tool_calls"].is_array()) {
                for (const auto & tc : msg["tool_calls"]) {
                    const auto fn = tc.contains("function") && tc["function"].is_object()
                        ? tc["function"] : json::object();
                    out += "[ACTION] " + get_str(fn, "name", "?") + "(" +
                           brief(get_str(fn, "arguments"), 240) + ")\n";
                }
            }
        } else if (role == "tool") {
            out += "[OBSERVATION] " + brief(get_str(msg, "content"), 2000) + "\n";
        }
        if (out.size() >= 48000) {
            out += "[truncated]\n";
            break;
        }
    }
    return out;
}

Deliverable make_deliverable(const fs::path & snapshot, const fs::path & run_dir,
                             const std::string & answer) {
    Deliverable d;
    std::map<std::string, fs::path> before, after;
    list_workspace_files(snapshot, before);
    list_workspace_files(run_dir, after);
    std::vector<std::string> added, modified, removed;
    for (const auto & kv : before) {
        auto f = after.find(kv.first);
        if (f == after.end()) {
            removed.push_back(kv.first);
        } else if (!same_file(kv.second, f->second)) {
            modified.push_back(kv.first);
        }
    }
    for (const auto & kv : after) {
        if (!before.count(kv.first)) {
            added.push_back(kv.first);
        }
    }

    // the deliverable is the largest new or changed html file: scratch scripts,
    // fixtures and mock harnesses must not reach the selector as candidate text
    std::string main_file;
    uintmax_t main_size = 0;
    auto is_scratch = [](const std::string & rel) {
        return rel.rfind("_scratch/", 0) == 0 || rel.rfind("_scratch\\", 0) == 0 ||
               rel.rfind(".turbo-agent/", 0) == 0 || rel.rfind(".turbo-agent\\", 0) == 0 ||
               rel.rfind("node_modules/", 0) == 0;
    };
    for (const auto & rel : added) {
        if (is_scratch(rel)) {
            continue;
        }
        if (rel.size() > 5 && (rel.compare(rel.size() - 5, 5, ".html") == 0 ||
                               rel.compare(rel.size() - 4, 4, ".htm") == 0)) {
            auto f = after.find(rel);
            if (f != after.end()) {
                std::error_code ec;
                const uintmax_t sz = fs::file_size(f->second, ec);
                if (!ec && sz > main_size) {
                    main_size = sz;
                    main_file = rel;
                }
            }
        }
    }
    for (const auto & rel : modified) {
        if (is_scratch(rel)) {
            continue;
        }
        if (rel.size() > 5 && (rel.compare(rel.size() - 5, 5, ".html") == 0 ||
                               rel.compare(rel.size() - 4, 4, ".htm") == 0)) {
            auto f = after.find(rel);
            if (f != after.end()) {
                std::error_code ec;
                const uintmax_t sz = fs::file_size(f->second, ec);
                if (!ec && sz > main_size) {
                    main_size = sz;
                    main_file = rel;
                }
            }
        }
    }

    std::string out;
    if (!answer.empty()) {
        out += "## Final answer\n\n" + tools::truncate_middle(answer, 3000) + "\n\n";
    }
    if (!main_file.empty()) {
        auto f = after.find(main_file);
        const std::string body = read_text(f->second);
        const size_t lines = 1 + (size_t) std::count(body.begin(), body.end(), '\n');
        out += "## Deliverable: " + main_file + " (" + std::to_string(body.size()) +
               " bytes, " + std::to_string(lines) + " lines, COMPLETE)\n\n" +
               tools::truncate_middle(body, 48000) + "\n\n";
        out += "## Other files in the run workspace\n";
        for (const auto & rel : added) {
            if (rel != main_file) {
                out += "- " + rel + " (new)\n";
            }
        }
        for (const auto & rel : modified) {
            if (rel != main_file) {
                out += "- " + rel + " (modified)\n";
            }
        }
    } else {
        // no html deliverable: fall back to a short diff of everything that changed
        out += "## Workspace changes\n\n";
        int shown = 0;
        for (const auto & rel : added) {
            out += "### " + rel + " (new)\n";
            if (shown++ < 10) {
                auto f = after.find(rel);
                if (f != after.end()) {
                    out += tools::truncate_middle(read_text(f->second), 4000) + "\n";
                }
            }
        }
        for (const auto & rel : modified) {
            out += "### " + rel + " (modified)\n";
            if (shown++ < 10) {
                auto f = after.find(rel);
                if (f != after.end()) {
                    out += tools::truncate_middle(read_text(f->second), 4000) + "\n";
                }
            }
        }
        if (added.empty() && modified.empty()) {
            out += "(no files added or modified)\n";
        }
    }
    for (const auto & rel : removed) {
        out += "### " + rel + " (deleted)\n";
    }
    d.text = out;
    d.delivered = !main_file.empty() || !added.empty() || !modified.empty() || answer.size() > 40;
    return d;
}

Rollout run_rollout(const AgentConfig & cfg, const fs::path & snapshot, const fs::path & dir,
                   const std::string & label, const Tree & tree, const std::string & task) {
    Rollout r;
    r.label = label;
    r.harness = tree;
    r.dir = dir;
    std::string err;
    if (!copy_workspace(snapshot, dir, err)) {
        r.trajectory = "[ERROR] workspace copy failed: " + err;
        return r;
    }
    if (!tree.empty()) {
        std::string werr;
        if (!write_tree(dir / ".turbo-agent" / "harness", tree, werr)) {
            r.trajectory = "[ERROR] harness materialization failed: " + werr;
            return r;
        }
    }
    CwdRestore restore{fs::current_path(), tools::cwd};
    if (!set_agent_cwd(dir)) {
        r.trajectory = "[ERROR] could not enter isolated workspace";
        return r;
    }
    AgentConfig c = cfg;
    c.quiet = true;
    // Rollouts run inside a private workspace copy; interactive approval is
    // not meaningful there, and the parent already owns the real workspace.
    c.approval_mode = "yolo";
    Agent child(c);
    r.answer = child.run_task(task);
    r.trajectory = render_trajectory(child);
    r.deliverable = make_deliverable(snapshot, dir, r.answer);
    r.ok = true;
    return r;
}

// -------------------------------------------------------------------- diffs

std::string render_tree_diff(const Tree & before, const Tree & after) {
    std::vector<std::string> added, removed, modified;
    for (const auto & kv : after) {
        auto it = before.find(kv.first);
        if (it == before.end()) {
            added.push_back(kv.first);
        } else if (it->second != kv.second) {
            modified.push_back(kv.first);
        }
    }
    for (const auto & kv : before) {
        if (!after.count(kv.first)) {
            removed.push_back(kv.first);
        }
    }
    std::string out;
    for (const auto & rel : added) {
        out += "+ " + rel + "\n";
    }
    for (const auto & rel : removed) {
        out += "- " + rel + "\n";
    }
    for (const auto & rel : modified) {
        out += "~ " + rel + "\n";
    }
    if (out.empty()) {
        out = "(no changes: KEEP_BASE)\n";
    }
    out += "\n";
    for (const auto & rel : added) {
        out += "### " + rel + "\n" + tools::truncate_middle(after.at(rel), 3000) + "\n";
    }
    for (const auto & rel : modified) {
        out += "### " + rel + " (new content)\n" + tools::truncate_middle(after.at(rel), 3000) + "\n";
    }
    return out;
}

PoolEntry entry_of(const Rollout & r, const Tree & baseline) {
    PoolEntry e;
    e.label = r.label;
    e.tree = r.harness;
    e.diff = render_tree_diff(baseline, r.harness);
    e.trajectory = r.trajectory;
    e.deliverable = r.deliverable.text;
    return e;
}

} // namespace detail
} // namespace h2

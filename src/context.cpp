#include "context.h"

#include "tools.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>

namespace context {

const char * compression_kind_name(CompressionKind kind) {
    switch (kind) {
    case CompressionKind::Summary: return "summary";
    case CompressionKind::Window: return "window";
    case CompressionKind::Structured: return "structured";
    case CompressionKind::Custom: return "custom";
    }
    return "custom";
}

CompressionKind compression_kind_from_name(const std::string & name) {
    if (name == "summary") return CompressionKind::Summary;
    if (name == "window") return CompressionKind::Window;
    if (name == "structured") return CompressionKind::Structured;
    return CompressionKind::Custom;
}

namespace {

std::string get_str(const nlohmann::json & j, const char * key,
                    const std::string & fallback = {}) {
    if (!j.is_object()) {
        return fallback;
    }
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : fallback;
}

std::string clip_utf8(const std::string & text, size_t max_chars) {
    std::string out;
    size_t chars = 0;
    size_t i = 0;
    while (i < text.size() && chars < max_chars) {
        const unsigned char c = (unsigned char) text[i];
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > text.size()) {
            break;
        }
        if (c == '\r' || c == '\n' || c == '\t') {
            out.push_back(' ');
        } else {
            out.append(text, i, len);
        }
        i += len;
        ++chars;
    }
    if (i < text.size()) {
        out += "...";
    }
    return out;
}

std::string now_iso() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
    return buf;
}

std::string make_id() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char stamp[32]{};
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    std::random_device rd;
    char suffix[8]{};
    std::snprintf(suffix, sizeof(suffix), "%04x", (unsigned) (rd() & 0xffff));
    return std::string(stamp) + "-" + suffix;
}

std::string message_text(const nlohmann::json & m) {
    if (!m.contains("content")) {
        return {};
    }
    const auto & c = m["content"];
    if (c.is_string()) {
        return c.get<std::string>();
    }
    if (c.is_array()) {
        for (const auto & item : c) {
            if (get_str(item, "type") == "text") {
                return get_str(item, "text");
            }
        }
    }
    return {};
}

int msg_tokens(const nlohmann::json & m) {
    int tokens = 4;
    if (m.contains("content")) {
        const auto & c = m["content"];
        if (c.is_string()) {
            tokens += (int) (c.get_ref<const std::string &>().size() / 3);
        } else if (c.is_array()) {
            for (const auto & item : c) {
                const std::string type = get_str(item, "type");
                if (type == "text") {
                    tokens += (int) (get_str(item, "text").size() / 3);
                } else if (type == "image_url") {
                    tokens += 1024;
                } else {
                    tokens += (int) (item.dump().size() / 3);
                }
            }
        } else if (!c.is_null()) {
            tokens += (int) (c.dump().size() / 3);
        }
    }
    if (m.contains("tool_calls")) {
        tokens += (int) (m["tool_calls"].dump().size() / 3);
    }
    return tokens;
}

int messages_tokens(const std::vector<nlohmann::json> & messages) {
    int t = 0;
    for (const auto & m : messages) {
        t += msg_tokens(m);
    }
    return t;
}

std::string make_compression_id() {
    return "cmp-" + make_id();
}

std::string brief(const std::string & s, size_t n) {
    return s.size() <= n ? s : s.substr(0, n) + "...";
}

std::string tool_call_summary(const nlohmann::json & msg) {
    if (!msg.contains("tool_calls") || !msg["tool_calls"].is_array()) {
        return {};
    }
    std::string out;
    for (const auto & tc : msg["tool_calls"]) {
        const auto fn = tc.contains("function") ? tc["function"] : nlohmann::json::object();
        out += get_str(fn, "name", "?") + "(" + brief(get_str(fn, "arguments"), 80) + ") ";
    }
    return out;
}

// Raw history remains untouched. Once a task has produced an answer and a new
// user input arrives, large source reads from that completed task need not keep
// consuming prefill: retain the tool/source reference and let the model re-read
// or refetch if the prior answer is insufficient.
std::vector<nlohmann::json> prune_stale_source_results(
    const std::vector<nlohmann::json> & input) {
    std::vector<nlohmann::json> out = input;
    for (size_t i = 0; i < input.size(); ++i) {
        const auto & msg = input[i];
        if (get_str(msg, "role") != "tool" || !msg.contains("content") ||
            !msg["content"].is_string()) {
            continue;
        }
        const std::string content = msg["content"].get<std::string>();
        if (content.size() <= 4096) {
            continue;
        }
        const std::string id = get_str(msg, "tool_call_id");
        std::string name;
        std::string source;
        for (size_t j = i; j-- > 0;) {
            const auto & prev = input[j];
            if (!prev.contains("tool_calls") || !prev["tool_calls"].is_array()) {
                continue;
            }
            for (const auto & tc : prev["tool_calls"]) {
                if (get_str(tc, "id") != id) {
                    continue;
                }
                const auto fn = tc.contains("function")
                    ? tc["function"] : nlohmann::json::object();
                name = get_str(fn, "name");
                const auto args = nlohmann::json::parse(
                    get_str(fn, "arguments"), nullptr, false);
                if (!args.is_discarded()) {
                    source = get_str(args, name == "web_fetch" ? "url" : "path");
                }
            }
        }
        if (name != "web_fetch" && name != "read_file") {
            continue;
        }
        bool answered = false;
        bool stale = false;
        for (size_t j = i + 1; j < input.size(); ++j) {
            const std::string role = get_str(input[j], "role");
            if (role == "assistant" &&
                (!input[j].contains("tool_calls") || input[j]["tool_calls"].empty()) &&
                !message_text(input[j]).empty()) {
                answered = true;
            } else if (role == "user" && answered) {
                stale = true;
                break;
            }
        }
        if (!stale) {
            continue;
        }
        if (source.empty()) {
            source = "unknown";
        }
        out[i]["content"] = "[stale " + name + " output elided after task answer; " +
            "original_bytes=" + std::to_string(content.size()) + "; source=" +
            clip_utf8(source, 300) + ". Re-read/refetch if the prior answer lacks detail.]";
    }
    return out;
}

std::string first_user_title(const std::vector<nlohmann::json> & history) {
    for (const auto & m : history) {
        if (get_str(m, "role") == "user") {
            const std::string t = clip_utf8(message_text(m), 48);
            if (!t.empty()) {
                return t;
            }
        }
    }
    return {};
}

std::string read_file(const std::string & path, std::string & err) {
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in) {
        err = "cannot open " + path;
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

bool parse_history(const nlohmann::json & j, std::vector<nlohmann::json> & out,
                   std::string & err) {
    if (!j.is_object() || !j.contains("history") || !j["history"].is_array()) {
        err = "bad session file";
        return false;
    }
    out.clear();
    for (const auto & m : j["history"]) {
        out.push_back(m);
    }
    return true;
}

} // namespace

Manager::Manager(std::string session_dir) : dir_(std::move(session_dir)) {
    if (dir_.empty()) {
        dir_ = (std::filesystem::path(tools::cwd) / ".turbo-agent" / "sessions").u8string();
    }
    std::error_code ec;
    const auto abs = std::filesystem::absolute(std::filesystem::u8path(dir_), ec);
    if (!ec) {
        dir_ = abs.u8string();
    }
    reset();
}

std::vector<nlohmann::json> & Manager::history() { return history_; }
const std::vector<nlohmann::json> & Manager::history() const { return history_; }
nlohmann::json & Manager::todos() { return todos_; }
const nlohmann::json & Manager::todos() const { return todos_; }

void Manager::reset(const std::string & title) {
    current_ = SessionInfo{};
    current_.id = make_id();
    current_.title = title.empty() ? "新对话" : clip_utf8(title, 80);
    current_.created = now_iso();
    current_.updated = current_.created;
    current_.path = (std::filesystem::u8path(dir_) / (current_.id + ".json")).u8string();
    history_.clear();
    todos_ = nlohmann::json::array();
    compressions_.clear();
}

bool Manager::begin_session(const std::string & title, const std::string & extra_text,
                            std::string & err) {
    err.clear();
    if (!history_.empty() && !save(extra_text, err)) {
        return false;
    }
    reset(title);
    return true;
}

bool Manager::save(const std::string & extra_text, std::string & err) {
    err.clear();
    if (current_.id.empty()) {
        reset();
    }
    current_.updated = now_iso();
    current_.messages = (int) history_.size();
    current_.tokens = estimate_tokens(extra_text);
    if (current_.path.empty()) {
        current_.path = (std::filesystem::u8path(dir_) / (current_.id + ".json")).u8string();
    }
    nlohmann::json j = {
        {"version", 2},
        {"id", current_.id},
        {"title", current_.title},
        {"created", current_.created},
        {"updated", current_.updated},
        {"tokens", current_.tokens},
        {"todos", todos_},
        {"history", history_},
    };
    j["compressions"] = nlohmann::json::array();
    for (const auto & c : compressions_) {
        j["compressions"].push_back({
            {"id", c.id},
            {"method", c.method.empty() ? compression_kind_name(c.kind) : c.method},
            {"max_tokens", c.max_tokens},
            {"source_end", c.source_end},
            {"tokens", c.tokens},
            {"created", c.created},
            {"history", c.history},
        });
    }
    return tools::write_file(
        current_.path,
        j.dump(1, ' ', false, nlohmann::json::error_handler_t::replace), err);
}

bool Manager::save_as(const std::string & path, const std::string & extra_text,
                      std::string & err) const {
    err.clear();
    nlohmann::json j = {
        {"version", 2},
        {"id", current_.id},
        {"title", current_.title},
        {"created", current_.created},
        {"updated", current_.updated},
        {"tokens", estimate_tokens(extra_text)},
        {"todos", todos_},
        {"history", history_},
    };
    j["compressions"] = nlohmann::json::array();
    for (const auto & c : compressions_) {
        j["compressions"].push_back({
            {"id", c.id},
            {"method", c.method.empty() ? compression_kind_name(c.kind) : c.method},
            {"max_tokens", c.max_tokens},
            {"source_end", c.source_end},
            {"tokens", c.tokens},
            {"created", c.created},
            {"history", c.history},
        });
    }
    return tools::write_file(
        path, j.dump(1, ' ', false, nlohmann::json::error_handler_t::replace), err);
}

bool Manager::load_file(const std::string & path, std::string & err) {
    err.clear();
    const std::string data = read_file(path, err);
    if (!err.empty()) {
        return false;
    }
    nlohmann::json j = nlohmann::json::parse(data, nullptr, false);
    if (!parse_history(j, history_, err)) {
        return false;
    }
    std::error_code ec;
    current_.path = std::filesystem::absolute(std::filesystem::u8path(path), ec).u8string();
    if (ec) {
        current_.path = path;
    }
    current_.id = get_str(j, "id", std::filesystem::u8path(path).stem().u8string());
    current_.title = get_str(j, "title");
    if (current_.title.empty()) {
        current_.title = first_user_title(history_);
    }
    if (current_.title.empty()) {
        current_.title = "未命名会话";
    }
    current_.created = get_str(j, "created");
    current_.updated = get_str(j, "updated");
    current_.messages = (int) history_.size();
    current_.tokens = j.contains("tokens") && j["tokens"].is_number()
                          ? (int) j["tokens"].get<int64_t>()
                          : 0;
    todos_ = j.contains("todos") && j["todos"].is_array()
                 ? j["todos"]
                 : nlohmann::json::array();
    compressions_.clear();
    if (j.contains("compressions") && j["compressions"].is_array()) {
        for (const auto & item : j["compressions"]) {
            Compression c;
            c.id = get_str(item, "id", make_compression_id());
            c.method = get_str(item, "method", "summary");
            c.kind = compression_kind_from_name(c.method);
            c.max_tokens = item.contains("max_tokens") && item["max_tokens"].is_number()
                               ? (int) item["max_tokens"].get<int64_t>()
                               : 0;
            c.source_end = item.contains("source_end") && item["source_end"].is_number()
                               ? (int) item["source_end"].get<int64_t>()
                               : 0;
            if (c.source_end < 0) c.source_end = 0;
            if (c.source_end > (int) history_.size()) c.source_end = (int) history_.size();
            c.created = get_str(item, "created");
            if (item.contains("history") && item["history"].is_array()) {
                for (const auto & m : item["history"]) {
                    c.history.push_back(m);
                }
            }
            c.tokens = item.contains("tokens") && item["tokens"].is_number()
                           ? (int) item["tokens"].get<int64_t>()
                           : messages_tokens(c.history);
            compressions_.push_back(std::move(c));
        }
    }
    return true;
}

std::vector<SessionInfo> Manager::list(std::string & err) const {
    err.clear();
    std::vector<SessionInfo> out;
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::u8path(dir_), ec)) {
        return out;
    }
    for (const auto & entry : std::filesystem::directory_iterator(
             std::filesystem::u8path(dir_), ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file() || entry.path().extension() != ".json") {
            continue;
        }
        std::string read_err;
        const std::string data = read_file(entry.path().u8string(), read_err);
        if (!read_err.empty()) {
            continue;
        }
        nlohmann::json j = nlohmann::json::parse(data, nullptr, false);
        if (j.is_discarded() || !j.is_object() || !j.contains("history") ||
            !j["history"].is_array()) {
            continue;
        }
        SessionInfo info;
        info.path = std::filesystem::absolute(entry.path(), ec).u8string();
        if (ec) {
            info.path = entry.path().u8string();
        }
        info.id = get_str(j, "id", entry.path().stem().u8string());
        info.title = get_str(j, "title");
        info.created = get_str(j, "created");
        info.updated = get_str(j, "updated");
        info.messages = (int) j["history"].size();
        info.tokens = j.contains("tokens") && j["tokens"].is_number()
                          ? (int) j["tokens"].get<int64_t>()
                          : 0;
        if (info.tokens <= 0) {
            for (const auto & m : j["history"]) {
                info.tokens += msg_tokens(m);
            }
        }
        if (info.title.empty()) {
            for (const auto & m : j["history"]) {
                if (get_str(m, "role") == "user") {
                    info.title = clip_utf8(message_text(m), 48);
                    break;
                }
            }
        }
        if (info.title.empty()) {
            info.title = "未命名会话";
        }
        out.push_back(std::move(info));
    }
    std::sort(out.begin(), out.end(), [](const SessionInfo & a, const SessionInfo & b) {
        if (a.updated != b.updated) {
            return a.updated > b.updated;
        }
        return a.id > b.id;
    });
    return out;
}

bool Manager::resolve(const std::string & selector, std::string & path,
                     std::string & err) const {
    err.clear();
    path.clear();
    if (selector.empty()) {
        err = "missing session selector";
        return false;
    }
    const std::vector<SessionInfo> all = list(err);
    if (!err.empty()) {
        return false;
    }
    if (all.empty()) {
        err = "no saved sessions";
        return false;
    }
    bool numeric = true;
    for (char c : selector) {
        if (!std::isdigit((unsigned char) c)) {
            numeric = false;
            break;
        }
    }
    if (numeric) {
        const size_t idx = (size_t) std::strtoull(selector.c_str(), nullptr, 10);
        if (idx == 0 || idx > all.size()) {
            err = "session index out of range";
            return false;
        }
        path = all[idx - 1].path;
        return true;
    }
    std::vector<size_t> matches;
    for (size_t i = 0; i < all.size(); ++i) {
        if (all[i].id == selector ||
            all[i].id.rfind(selector, 0) == 0 ||
            all[i].title.find(selector) != std::string::npos) {
            matches.push_back(i);
        }
    }
    if (matches.empty()) {
        err = "no session matches '" + selector + "'";
        return false;
    }
    if (matches.size() > 1) {
        err = "ambiguous session '" + selector + "' (" +
              std::to_string(matches.size()) + " matches)";
        return false;
    }
    path = all[matches[0]].path;
    return true;
}

bool Manager::resume_index(size_t index, std::string & err) {
    std::string path;
    if (!resolve(std::to_string(index), path, err)) {
        return false;
    }
    return load_file(path, err);
}

bool Manager::resume(const std::string & selector, std::string & err) {
    std::string path;
    if (!resolve(selector, path, err)) {
        return false;
    }
    return load_file(path, err);
}

void Manager::set_title(const std::string & title) {
    const std::string t = clip_utf8(title, 80);
    current_.title = t.empty() ? "新对话" : t;
}

void Manager::note_user_message(const std::string & text) {
    if (current_.title.empty() || current_.title == "新对话") {
        const std::string t = clip_utf8(text, 48);
        if (!t.empty()) {
            current_.title = t;
        }
    }
}

int Manager::estimate_tokens(const std::string & extra_text) const {
    int t = (int) (extra_text.size() / 3);
    for (const auto & m : history_) {
        t += msg_tokens(m);
    }
    return t;
}

bool Manager::should_compact(int budget, int keep_recent,
                             const std::string & extra_text) const {
    if ((int) history_.size() <= keep_recent + 1) {
        return false;
    }
    // /compact intentionally sets budget 0 to force one compression pass.
    return budget <= 0 || estimate_tokens(extra_text) > budget;
}

CompactionPlan Manager::plan_compaction(int budget, int keep_recent,
                                        const std::string & extra_text) const {
    CompactionPlan plan;
    if (!should_compact(budget, keep_recent, extra_text)) {
        return plan;
    }
    const int n = (int) history_.size();
    int cut = n - keep_recent;
    while (cut < n && get_str(history_[(size_t) cut], "role") != "user") {
        ++cut;
    }
    if (cut <= 0) {
        return plan;
    }
    plan.cut = (size_t) cut;
    plan.before_messages = n;
    plan.before_tokens = estimate_tokens(extra_text);
    // The transcript digest scales with the token budget, while each message
    // slice also grows with the budget so large-context servers retain more
    // evidence than a 16k-budget client.
    const int effective_budget = budget > 0 ? budget : 16000;
    const size_t budget_bytes = (size_t) std::max(1024, effective_budget) * 3;
    const size_t tool_clip = std::max<size_t>(
        500, std::min<size_t>(4000, budget_bytes / 100));
    const size_t text_clip = std::max<size_t>(
        1200, std::min<size_t>(8000, budget_bytes / 50));
    std::vector<std::string> rendered;
    rendered.reserve((size_t) cut);
    size_t total = 0;
    for (int i = 0; i < cut; ++i) {
        const auto & m = history_[(size_t) i];
        const std::string role = get_str(m, "role");
        std::string line = "[" + role + "] " +
            clip_utf8(message_text(m), role == "tool" ? tool_clip : text_clip);
        if (role != "tool") {
            const std::string calls = tool_call_summary(m);
            if (!calls.empty()) {
                line += " tools: " + calls;
            }
        }
        line += "\n";
        total += line.size();
        rendered.push_back(std::move(line));
    }

    // Use the available history budget rather than a fixed 12KB prefix. When
    // the rendered evidence still exceeds it, retain whole messages from both
    // ends so the original goal and latest pre-tail state survive explicitly.
    const size_t max_transcript = std::min<size_t>(160000,
        std::max<size_t>(12000, budget_bytes));
    if (total <= max_transcript) {
        for (const auto & line : rendered) plan.transcript += line;
    } else {
        const size_t marker_reserve = 160;
        const size_t head_budget = (max_transcript - marker_reserve) / 3;
        const size_t tail_budget = max_transcript - marker_reserve - head_budget;
        size_t head_end = 0;
        size_t head_bytes = 0;
        while (head_end < rendered.size()) {
            const size_t bytes = rendered[head_end].size();
            if (head_end > 0 && head_bytes + bytes > head_budget) break;
            plan.transcript += rendered[head_end];
            head_bytes += bytes;
            ++head_end;
            if (head_bytes >= head_budget) break;
        }
        size_t tail_begin = rendered.size();
        size_t tail_bytes = 0;
        while (tail_begin > head_end) {
            const size_t next = tail_begin - 1;
            const size_t bytes = rendered[next].size();
            if (tail_begin < rendered.size() && tail_bytes + bytes > tail_budget) break;
            tail_bytes += bytes;
            tail_begin = next;
            if (tail_bytes >= tail_budget) break;
        }
        plan.transcript += "[... " + std::to_string(tail_begin - head_end) +
                           " middle messages omitted ...]\n";
        for (size_t i = tail_begin; i < rendered.size(); ++i) {
            plan.transcript += rendered[i];
        }
    }
    plan.valid = true;
    return plan;
}

ContextView Manager::view(const std::string & extra_text, int budget) const {
    ContextView v;
    v.raw_tokens = estimate_tokens(extra_text);
    std::vector<nlohmann::json> raw_view = prune_stale_source_results(history_);
    const int raw_view_tokens = (int) (extra_text.size() / 3) + messages_tokens(raw_view);
    if (budget <= 0 || raw_view_tokens <= budget) {
        v.messages = std::move(raw_view);
        v.tokens = raw_view_tokens;
        v.fitted = true;
        return v;
    }
    // Newest derived context first. If it fits, append raw messages produced
    // after the compression source_end so the conversation continues coherently.
    for (auto it = compressions_.rbegin(); it != compressions_.rend(); ++it) {
        std::vector<nlohmann::json> messages = it->history;
        const int begin = std::max(0, std::min(it->source_end, (int) history_.size()));
        for (int i = begin; i < (int) history_.size(); ++i) {
            messages.push_back(history_[(size_t) i]);
        }
        messages = prune_stale_source_results(messages);
        const int tokens = (int) (extra_text.size() / 3) + messages_tokens(messages);
        if (tokens <= budget) {
            v.messages = std::move(messages);
            v.tokens = tokens;
            v.fitted = true;
            v.compressed = true;
            v.compression_id = it->id;
            return v;
        }
    }
    // No stored compression fits the budget. Never send the unbounded raw
    // history: retain a bounded tail (newest messages first) so a large
    // server context still cannot turn into an over-limit prompt. Keep
    // fitted=false so compact() still attempts to summarize on the next pass.
    std::vector<nlohmann::json> tail;
    const int extra_tokens = (int) (extra_text.size() / 3);
    int available = budget - extra_tokens;
    if (available < 0) available = 0;
    int used = 0;
    for (int i = (int) raw_view.size() - 1; i >= 0; --i) {
        nlohmann::json m = raw_view[(size_t) i];
        int mt = msg_tokens(m);
        if (used + mt > available) {
            if (tail.empty() && available > 0) {
                const size_t max_bytes =
                    (size_t) std::max(64, available * 3);
                m["content"] = clip_utf8(message_text(m), max_bytes);
                if (m.contains("tool_calls")) m.erase("tool_calls");
                mt = msg_tokens(m);
                if (mt <= available || tail.empty()) {
                    tail.push_back(std::move(m));
                    used += mt;
                }
            }
            break;
        }
        tail.push_back(std::move(m));
        used += mt;
    }
    std::reverse(tail.begin(), tail.end());
    v.messages = std::move(tail);
    v.tokens = extra_tokens + used;
    v.fitted = false;
    v.truncated = true;
    return v;
}

void Manager::add_compression(CompressionKind kind, int max_tokens, int source_end,
                              std::vector<nlohmann::json> compressed_history,
                              const std::string & method) {
    Compression c;
    c.id = make_compression_id();
    c.kind = kind;
    c.method = method.empty() ? compression_kind_name(kind) : method;
    c.max_tokens = max_tokens;
    c.source_end = std::max(0, std::min(source_end, (int) history_.size()));
    c.tokens = messages_tokens(compressed_history);
    c.created = now_iso();
    c.history = std::move(compressed_history);
    compressions_.push_back(std::move(c));
}

void Manager::apply_compaction(const CompactionPlan & plan,
                               const std::string & summary, int max_tokens) {
    if (!plan.valid || plan.cut > history_.size()) {
        return;
    }
    std::vector<nlohmann::json> compressed;
    if (!summary.empty()) {
        compressed.push_back({
            {"role", "system"},
            {"content", "[Earlier conversation summary]\n" + summary},
        });
    }
    for (size_t i = plan.cut; i < history_.size(); ++i) {
        compressed.push_back(history_[i]);
    }
    add_compression(CompressionKind::Summary, max_tokens, (int) history_.size(),
                    std::move(compressed));
}

} // namespace context

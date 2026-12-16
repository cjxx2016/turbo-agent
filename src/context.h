#pragma once

// Conversation context and session store.
//
// This module owns the message history, todo state, token accounting,
// compaction planning and on-disk session persistence. It has no dependency
// on the agent loop, the UI or the HTTP client, so it can be tested and
// replaced independently.
//
// Sessions live in <workspace>/.turbo-agent/sessions/<id>.json. Each file is
// self-contained: metadata + todos + history. /new archives the current
// session and starts a fresh one; /resume lists and reloads an earlier file.

#include "json.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace context {

struct SessionInfo {
    std::string id;
    std::string title;
    std::string created;
    std::string updated;
    std::string path;
    int messages = 0;
    int tokens = 0;
};

// How a compressed context was produced. The enum is deliberately open for
// future strategies; unknown serialized names load as Custom and keep their
// original method string.
enum class CompressionKind {
    Summary = 0,   // LLM summary + recent tail (current default)
    Window,        // deterministic sliding window
    Structured,    // reorganized task/decision/tool-result structure
    Custom,        // extension supplied by a slot/plugin
};

const char * compression_kind_name(CompressionKind kind);
CompressionKind compression_kind_from_name(const std::string & name);

// One derived, budget-bounded view of the raw conversation. The raw history
// is never modified when a compression is added.
struct Compression {
    std::string id;
    CompressionKind kind = CompressionKind::Summary;
    std::string method;       // serialized kind, or a future custom name
    int max_tokens = 0;       // hard cap this compression was built under
    int source_end = 0;       // raw history index covered by this view
    int tokens = 0;           // approximate tokens in history
    std::string created;
    std::vector<nlohmann::json> history;
};

// The exact message list selected for one model request.
struct ContextView {
    std::vector<nlohmann::json> messages;
    bool fitted = false;      // true when messages fit the requested budget
    bool compressed = false;
    bool truncated = false;   // bounded tail fallback when no stored compression fits
    std::string compression_id;
    int tokens = 0;
    int raw_tokens = 0;
};

struct CompactionPlan {
    bool valid = false;
    size_t cut = 0;              // first history index kept intact
    int before_messages = 0;
    int before_tokens = 0;
    std::string transcript;      // source text for the summarizer
};

class Manager {
public:
    explicit Manager(std::string session_dir);

    // Owned conversation state. References stay valid across reset/load.
    std::vector<nlohmann::json> & history();
    const std::vector<nlohmann::json> & history() const;
    nlohmann::json & todos();
    const nlohmann::json & todos() const;
    bool empty() const { return history_.empty(); }

    const SessionInfo & current() const { return current_; }
    const std::string & session_dir() const { return dir_; }

    // Start a fresh in-memory conversation, assigning a new id/title/path.
    void reset(const std::string & title = {});
    // Archive the current conversation (when non-empty), then reset.
    bool begin_session(const std::string & title, const std::string & extra_text,
                       std::string & err);

    // Save the current session under its id/path. extra_text is the stable
    // system prompt used only for the stored token estimate.
    bool save(const std::string & extra_text, std::string & err);
    // Save a copy to an explicit path without changing the current session.
    bool save_as(const std::string & path, const std::string & extra_text,
                 std::string & err) const;
    // Load a session file into the current conversation.
    bool load_file(const std::string & path, std::string & err);

    // Persisted sessions, newest first.
    std::vector<SessionInfo> list(std::string & err) const;
    // selector: 1-based list index, exact id, id prefix, or title substring.
    bool resume(const std::string & selector, std::string & err);
    bool resume_index(size_t index, std::string & err);
    // Resolve a selector to a session file without loading or saving.
    bool resolve(const std::string & selector, std::string & path,
                 std::string & err) const;

    // If the title is still the default, derive it from the first user text.
    void note_user_message(const std::string & text);
    void set_title(const std::string & title);

    // Rough byte-based estimate; extra_text covers the stable system prompt.
    int estimate_tokens(const std::string & extra_text) const;
    bool should_compact(int budget, int keep_recent,
                        const std::string & extra_text) const;
    CompactionPlan plan_compaction(int budget, int keep_recent,
                                   const std::string & extra_text) const;

    const std::vector<Compression> & compressions() const { return compressions_; }
    // Select a source-pruned raw view when it fits; otherwise the newest
    // compression plus later raw messages. Large completed web/file reads are
    // elided only in the derived view; raw history remains unchanged.
    ContextView view(const std::string & extra_text, int budget) const;
    // Append a derived compression; raw history is left untouched.
    void add_compression(CompressionKind kind, int max_tokens, int source_end,
                         std::vector<nlohmann::json> compressed_history,
                         const std::string & method = {});
    // Compatibility helper: build a Summary compression from a plan without
    // deleting the raw history.
    void apply_compaction(const CompactionPlan & plan, const std::string & summary,
                          int max_tokens = 0);

private:
    std::string dir_;
    SessionInfo current_;
    std::vector<nlohmann::json> history_;
    nlohmann::json todos_ = nlohmann::json::array();
    std::vector<Compression> compressions_;
};

} // namespace context

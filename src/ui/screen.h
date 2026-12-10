#pragma once

// Screen model and renderer.
//
// Layout (top to bottom):
//   committed transcript (append-only scrollback)
//   live tail:
//     partial assistant line (current streamed line)
//     thinking preview panel (only while reasoning is streaming)
//     status line
//     slash-command menu
//     input box
//
// The tail is redrawn in place; committed lines are written to normal console
// scrollback. All methods run on the TUI render thread.

#include "../diff.h"
#include "line_editor.h"
#include "theme.h"

#include <string>
#include <vector>

namespace ui {

class Terminal;

struct StatusModel {
    enum class Phase { Idle, Waiting, Thinking, Answering, Tool, Error };
    Phase phase = Phase::Idle;
    std::string model;
    int n_ctx = 0;
    int iteration = 0;
    int tool_count = 0;
    int last_completion_tokens = 0;
    double last_tps = 0.0;
    double phase_seconds = 0.0;
    double task_seconds = 0.0;
    int server = 0; // 0 unknown, 1 down, 2 loading, 3 ready
    std::string tool_name;
    int queued = 0;
};

struct InputModel {
    std::vector<std::wstring> lines;
    int caret_line = 0;
    int caret_col = 0;
    std::string placeholder;
    bool busy = false;
};

struct MenuModel {
    bool visible = false;
    bool horizontal = false; // Claude-Code-style chip row
    std::vector<std::string> labels;
    std::vector<std::string> descriptions;
    int selected = 0;
};

struct ApprovalModel {
    bool visible = false;
    int risk = 0; // core::ApprovalRisk (0 safe, 1 confirm, 2 severe)
    std::string summary;
    std::string reason;
};

class Screen {
public:
    void attach(Terminal * term, bool color) {
        term_ = term;
        theme_ = Theme(color);
        resize();
    }

    void set_status(const StatusModel & s);
    void set_input(const InputModel & i);
    void set_menu(const MenuModel & m);
    void set_approval(const ApprovalModel & a);
    void clear_approval();

    // streaming content (UTF-8); completed lines are committed to scrollback
    void append_content(const std::string & utf8);
    void append_reasoning(const std::string & utf8);
    // ephemeral fast-reply text, displayed before it is committed
    void append_fast_reply(const std::string & utf8);
    void finish_fast_reply(const std::string & final_text);
    bool thinking_active() const { return thinking_active_; }
    void finalize_thinking(double seconds);
    void commit_partial();
    void clear_turn();

    void set_thinking_expanded(bool expanded);
    bool thinking_expanded() const { return thinking_expanded_; }
    bool last_line_blank() const {
        return transcript_.empty() || transcript_.back().text.empty();
    }
    bool has_last_reasoning() const { return !thinking_blocks_.empty(); }
    bool expand_last_reasoning(); // append the next unexpanded reasoning block

    void clear_transcript();
    void commit_line(const std::string & utf8, Style style);
    void commit_text(const std::string & utf8, Style style);
    void commit_diff(const diff::FileDiff & diff);
    void show_system(const std::string & utf8, bool error);
    std::string export_text() const;

    // Scroll the committed transcript inside the fixed viewport. Positive
    // lines go back in history; 0 returns to the live tail.
    void scroll_by(int lines);
    void scroll_to_bottom();
    bool scrolled() const { return view_offset_ > 0; }

    // Mouse support for the app-drawn scrollbar (1-based screen cells).
    bool scrollbar_hit(int x, int y) const;
    void scrollbar_drag_to(int y);

    void mark_dirty() { dirty_ = true; }
    void resize();
    void redraw();
    void finish();

    int columns() const { return cols_; }
    int rows() const { return rows_; }

private:
    struct Line {
        std::string text;
        Style style;
    };

    std::vector<std::string> build_tail() const;
    std::string build_status_line() const;
    std::vector<std::string> build_input_box() const;
    std::vector<std::string> build_menu_lines() const;
    std::vector<std::string> build_approval_lines() const;
    std::vector<std::string> build_thinking_lines() const;
    std::vector<std::string> build_partial_lines() const;
    std::vector<std::string> build_fast_lines() const;
    void commit_fast_reply();

    void render_line(std::string & out, const Line & line) const;
    void render_tail(std::string & out, const std::vector<std::string> & tail);
    void erase_tail(std::string & out);
    void full_render(std::string & out);
    int wrapped_row_count(const std::string & text) const;
    void append_scrollbar(std::string & out) const;

    Terminal * term_ = nullptr;
    Theme theme_{ false };

    std::vector<Line> transcript_;
    size_t pending_from_ = 0;
    static constexpr size_t kMaxTranscript = 5000;

    int cols_ = 80;
    int rows_ = 25;
    int display_rows_ = 0; // wrapped transcript height, kept in sync with cols_
    int view_offset_ = 0; // display rows above the live tail
    int tail_height_ = 0;
    bool dirty_ = true;
    bool full_ = true;

    StatusModel status_;
    InputModel input_;
    MenuModel menu_;
    ApprovalModel approval_;

    std::string partial_;
    std::string fast_reply_;
    bool fast_reply_active_ = false;
    bool in_code_ = false;

    struct ThinkingBlock {
        std::string text;
        double seconds = 0.0;
        bool expanded = false;
    };

    std::string reasoning_;
    bool thinking_active_ = false;
    bool thinking_expanded_ = true;
    std::vector<ThinkingBlock> thinking_blocks_;
    static constexpr size_t kMaxThinkingBlocks = 64;
};

} // namespace ui

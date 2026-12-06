#pragma once

// Pure editing model (no console, no rendering). The TUI feeds it key events
// and renders its buffer; the same class is unit-testable without a terminal.

#include <string>
#include <vector>

namespace ui {

class LineEditor {
public:
    void clear();

    void insert(wchar_t ch);
    void insert_text(const std::wstring & text);
    void set_text(const std::wstring & text);

    void backspace();
    void delete_forward();
    void move_left();
    void move_right();
    void move_home();
    void move_end();
    bool move_up();
    bool move_down();
    void kill_to_start();
    void kill_to_end();
    void delete_word_back();

    const std::wstring & text() const { return text_; }
    size_t caret() const { return caret_; }
    bool empty() const { return text_.empty(); }

    // caret position in display cells and logical line index
    int caret_column() const;
    int caret_line() const;

    void add_history(const std::wstring & line);
    bool history_prev();
    bool history_next();
    void reset_history_nav();
    const std::vector<std::wstring> & history() const { return history_; }

private:
    std::wstring text_;
    size_t caret_ = 0;
    std::vector<std::wstring> history_;
    int hist_index_ = -1;
    std::wstring draft_;
};

} // namespace ui

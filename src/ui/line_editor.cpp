#include "line_editor.h"

#include "text.h"

namespace {

bool high_surrogate(wchar_t c) {
    return c >= 0xD800 && c <= 0xDBFF;
}

bool low_surrogate(wchar_t c) {
    return c >= 0xDC00 && c <= 0xDFFF;
}

size_t offset_at_column(const std::wstring & line, int wanted) {
    size_t i = 0;
    int cells = 0;
    while (i < line.size() && cells < wanted) {
        const int width = ui::codepoint_width(ui::next_codepoint(line, i));
        if (cells + width > wanted) {
            break;
        }
        cells += width;
    }
    return i;
}

} // namespace

namespace ui {

void LineEditor::clear() {
    text_.clear();
    caret_ = 0;
    reset_history_nav();
}

void LineEditor::insert(wchar_t ch) {
    if (ch == L'\r') {
        return;
    }
    text_.insert(text_.begin() + (std::ptrdiff_t) caret_, ch);
    ++caret_;
    reset_history_nav();
}

void LineEditor::insert_text(const std::wstring & text) {
    if (text.empty()) {
        return;
    }
    std::wstring normalized;
    normalized.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\r') {
            if (i + 1 < text.size() && text[i + 1] == L'\n') {
                ++i;
            }
            normalized.push_back(L'\n');
        } else {
            normalized.push_back(text[i]);
        }
    }
    text_.insert(caret_, normalized);
    caret_ += normalized.size();
    reset_history_nav();
}

void LineEditor::set_text(const std::wstring & text) {
    text_ = text;
    caret_ = text_.size();
    reset_history_nav();
}

void LineEditor::backspace() {
    if (caret_ == 0) {
        return;
    }
    size_t n = 1;
    if (caret_ >= 2 && low_surrogate(text_[caret_ - 1]) && high_surrogate(text_[caret_ - 2])) {
        n = 2;
    }
    text_.erase(text_.begin() + (std::ptrdiff_t) (caret_ - n),
                text_.begin() + (std::ptrdiff_t) caret_);
    caret_ -= n;
    reset_history_nav();
}

void LineEditor::delete_forward() {
    if (caret_ >= text_.size()) {
        return;
    }
    size_t n = 1;
    if (caret_ + 1 < text_.size() && high_surrogate(text_[caret_]) && low_surrogate(text_[caret_ + 1])) {
        n = 2;
    }
    text_.erase(caret_, n);
    reset_history_nav();
}

void LineEditor::move_left() {
    if (caret_ == 0) {
        return;
    }
    --caret_;
    if (caret_ > 0 && low_surrogate(text_[caret_]) && high_surrogate(text_[caret_ - 1])) {
        --caret_;
    }
}

void LineEditor::move_right() {
    if (caret_ >= text_.size()) {
        return;
    }
    if (caret_ + 1 < text_.size() && high_surrogate(text_[caret_]) && low_surrogate(text_[caret_ + 1])) {
        caret_ += 2;
    } else {
        ++caret_;
    }
}

void LineEditor::move_home() {
    const size_t nl = caret_ == 0 ? std::wstring::npos : text_.rfind(L'\n', caret_ - 1);
    caret_ = nl == std::wstring::npos ? 0 : nl + 1;
}

void LineEditor::move_end() {
    const size_t nl = text_.find(L'\n', caret_);
    caret_ = nl == std::wstring::npos ? text_.size() : nl;
}

bool LineEditor::move_up() {
    if (caret_ == 0) {
        return false;
    }
    const size_t current_nl = text_.rfind(L'\n', caret_ - 1);
    const size_t current_start = current_nl == std::wstring::npos ? 0 : current_nl + 1;
    if (current_start == 0) {
        return false;
    }
    const size_t previous_end = current_start - 1;
    const size_t previous_nl = previous_end == 0
        ? std::wstring::npos : text_.rfind(L'\n', previous_end - 1);
    const size_t previous_start = previous_nl == std::wstring::npos ? 0 : previous_nl + 1;
    const std::wstring previous = text_.substr(previous_start, previous_end - previous_start);
    caret_ = previous_start + offset_at_column(previous, caret_column());
    return true;
}

bool LineEditor::move_down() {
    const size_t current_end = text_.find(L'\n', caret_);
    if (current_end == std::wstring::npos) {
        return false;
    }
    const size_t next_start = current_end + 1;
    const size_t next_end = text_.find(L'\n', next_start);
    const size_t end = next_end == std::wstring::npos ? text_.size() : next_end;
    const std::wstring next = text_.substr(next_start, end - next_start);
    caret_ = next_start + offset_at_column(next, caret_column());
    return true;
}

void LineEditor::kill_to_start() {
    const size_t nl = caret_ == 0 ? std::wstring::npos : text_.rfind(L'\n', caret_ - 1);
    const size_t start = nl == std::wstring::npos ? 0 : nl + 1;
    text_.erase(start, caret_ - start);
    caret_ = start;
    reset_history_nav();
}

void LineEditor::kill_to_end() {
    const size_t nl = text_.find(L'\n', caret_);
    const size_t end = nl == std::wstring::npos ? text_.size() : nl;
    text_.erase(caret_, end - caret_);
    reset_history_nav();
}

void LineEditor::delete_word_back() {
    size_t pos = caret_;
    while (pos > 0 && (text_[pos - 1] == L' ' || text_[pos - 1] == L'\t' || text_[pos - 1] == L'\n')) {
        --pos;
    }
    while (pos > 0 && text_[pos - 1] != L' ' && text_[pos - 1] != L'\t' && text_[pos - 1] != L'\n') {
        --pos;
    }
    text_.erase(pos, caret_ - pos);
    caret_ = pos;
    reset_history_nav();
}

int LineEditor::caret_column() const {
    const size_t nl = caret_ == 0 ? std::wstring::npos : text_.rfind(L'\n', caret_ - 1);
    const size_t start = nl == std::wstring::npos ? 0 : nl + 1;
    return text_width(text_.substr(start, caret_ - start));
}

int LineEditor::caret_line() const {
    int line = 0;
    for (size_t i = 0; i < caret_ && i < text_.size(); ++i) {
        if (text_[i] == L'\n') {
            ++line;
        }
    }
    return line;
}

void LineEditor::add_history(const std::wstring & line) {
    if (line.empty()) {
        return;
    }
    if (!history_.empty() && history_.back() == line) {
        reset_history_nav();
        return;
    }
    history_.push_back(line);
    if (history_.size() > 500) {
        history_.erase(history_.begin());
    }
    reset_history_nav();
}

void LineEditor::reset_history_nav() {
    hist_index_ = -1;
    draft_.clear();
}

bool LineEditor::history_prev() {
    if (history_.empty()) {
        return false;
    }
    if (hist_index_ == -1) {
        draft_ = text_;
        hist_index_ = (int) history_.size() - 1;
    } else if (hist_index_ > 0) {
        --hist_index_;
    } else {
        return false;
    }
    text_ = history_[(size_t) hist_index_];
    caret_ = text_.size();
    return true;
}

bool LineEditor::history_next() {
    if (hist_index_ == -1) {
        return false;
    }
    ++hist_index_;
    if (hist_index_ >= (int) history_.size()) {
        hist_index_ = -1;
        text_ = draft_;
        caret_ = text_.size();
    } else {
        text_ = history_[(size_t) hist_index_];
        caret_ = text_.size();
    }
    return true;
}

} // namespace ui

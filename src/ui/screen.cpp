#include "screen.h"

#include "terminal.h"
#include "text.h"

#include <algorithm>
#include <cstdio>
#include <deque>

namespace ui {

namespace {

std::string spaces(int n) {
    return n > 0 ? std::string((size_t) n, ' ') : std::string();
}

std::string dashes(int n) {
    std::string s;
    for (int i = 0; i < n; ++i) {
        s += "\xE2\x94\x80"; // ─
    }
    return s;
}

std::string fmt_seconds(double s) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%.1fs", s < 0 ? 0.0 : s);
    return buf;
}

std::string fmt_tps(double tps) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%.1f tok/s", tps);
    return buf;
}

bool starts_with(const std::string & s, const char * prefix) {
    const size_t n = std::char_traits<char>::length(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

std::string trim_ascii(const std::string & s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

// split a string at a display-cell offset; returns false when pos is at/past
// the end (caret sits after the last character)
bool split_at_cells(const std::wstring & s, int pos,
                    std::wstring & before, std::wstring & cell, std::wstring & after) {
    if (pos < 0) {
        pos = 0;
    }
    size_t i = 0;
    int col = 0;
    while (i < s.size()) {
        const size_t start = i;
        const uint32_t cp = next_codepoint(s, i);
        const int w = codepoint_width(cp);
        if (col >= pos) {
            before = s.substr(0, start);
            cell = s.substr(start, i - start);
            after = s.substr(i);
            return true;
        }
        col += w;
    }
    return false;
}

} // namespace

void Screen::set_status(const StatusModel & s) {
    status_ = s;
    dirty_ = true;
}

void Screen::set_input(const InputModel & i) {
    if (i.lines.size() != input_.lines.size()) {
        full_ = true; // the transcript viewport height changed
    }
    input_ = i;
    dirty_ = true;
}

void Screen::set_menu(const MenuModel & m) {
    if (m.visible != menu_.visible || m.horizontal != menu_.horizontal ||
        m.labels.size() != menu_.labels.size()) {
        full_ = true;
    }
    menu_ = m;
    dirty_ = true;
}

void Screen::set_approval(const ApprovalModel & a) {
    if (!approval_.visible) {
        full_ = true;
    }
    approval_ = a;
    approval_.visible = true;
    dirty_ = true;
}

void Screen::clear_approval() {
    if (approval_.visible) {
        full_ = true;
    }
    approval_ = ApprovalModel{};
    dirty_ = true;
}

void Screen::append_content(const std::string & utf8) {
    if (utf8.empty()) {
        return;
    }
    if (fast_reply_active_) {
        commit_fast_reply();
    }
    partial_ += sanitize_utf8(utf8);
    if (partial_.size() > 512 * 1024) {
        partial_.erase(0, partial_.size() - 256 * 1024);
    }
    size_t nl;
    while ((nl = partial_.find('\n')) != std::string::npos) {
        const std::string line = partial_.substr(0, nl);
        partial_.erase(0, nl + 1);
        const std::string t = trim_ascii(line);
        const bool fence = starts_with(t, "```");
        const Style st = (in_code_ || fence) ? Style::Code : Style::Assistant;
        commit_line(line, st);
        if (fence) {
            in_code_ = !in_code_;
        }
    }
    dirty_ = true;
}

void Screen::append_reasoning(const std::string & utf8) {
    if (utf8.empty()) {
        return;
    }
    if (fast_reply_active_) {
        commit_fast_reply();
    }
    reasoning_ += sanitize_utf8(utf8);
    if (reasoning_.size() > 512 * 1024) {
        reasoning_.erase(0, reasoning_.size() - 256 * 1024);
    }
    if (!thinking_active_) {
        full_ = true; // the thinking panel changes the transcript viewport
    }
    thinking_active_ = true;
    dirty_ = true;
}

void Screen::finalize_thinking(double seconds) {
    if (!thinking_active_) {
        return;
    }
    ThinkingBlock block;
    block.text = reasoning_;
    block.seconds = seconds;
    thinking_blocks_.push_back(std::move(block));
    if (thinking_blocks_.size() > kMaxThinkingBlocks) {
        thinking_blocks_.erase(thinking_blocks_.begin());
    }
    commit_line("▸ 思考 " + fmt_seconds(seconds) + " | Ctrl+O 展开", Style::Dim);
    reasoning_.clear();
    thinking_active_ = false;
    full_ = true;
    dirty_ = true;
}

void Screen::commit_partial() {
    if (fast_reply_active_) {
        commit_fast_reply();
    }
    if (partial_.empty()) {
        return;
    }
    const std::string t = trim_ascii(partial_);
    const bool fence = starts_with(t, "```");
    const Style st = (in_code_ || fence) ? Style::Code : Style::Assistant;
    commit_line(partial_, st);
    if (fence) {
        in_code_ = !in_code_;
    }
    partial_.clear();
    full_ = true;
    dirty_ = true;
}

void Screen::clear_turn() {
    partial_.clear();
    fast_reply_.clear();
    fast_reply_active_ = false;
    in_code_ = false;
    reasoning_.clear();
    thinking_active_ = false;
    thinking_expanded_ = true;
    thinking_blocks_.clear();
    full_ = true;
    dirty_ = true;
}

void Screen::set_thinking_expanded(bool expanded) {
    if (thinking_expanded_ != expanded) {
        full_ = true;
    }
    thinking_expanded_ = expanded;
    dirty_ = true;
}

bool Screen::expand_last_reasoning() {
    for (auto it = thinking_blocks_.rbegin(); it != thinking_blocks_.rend(); ++it) {
        if (it->expanded) {
            continue;
        }
        commit_line("── 思考内容（完整）" + fmt_seconds(it->seconds) + " ──", Style::Dim);
        commit_text(it->text, Style::Thinking);
        commit_line("── 思考内容结束 ──", Style::Dim);
        it->expanded = true;
        return true;
    }
    if (!thinking_blocks_.empty()) {
        commit_line("（所有思考内容均已展开在上方）", Style::Dim);
        return true;
    }
    return false;
}

void Screen::clear_transcript() {
    transcript_.clear();
    partial_.clear();
    fast_reply_.clear();
    fast_reply_active_ = false;
    reasoning_.clear();
    thinking_blocks_.clear();
    thinking_active_ = false;
    thinking_expanded_ = true;
    in_code_ = false;
    view_offset_ = 0;
    display_rows_ = 0;
    pending_from_ = 0;
    tail_height_ = 0;
    full_ = true;
    dirty_ = true;
}

void Screen::commit_line(const std::string & utf8, Style style) {
    Line line;
    line.text = sanitize_utf8(utf8);
    line.style = style;
    display_rows_ += wrapped_row_count(line.text);
    transcript_.push_back(std::move(line));
    if (transcript_.size() > kMaxTranscript) {
        const size_t drop = transcript_.size() - kMaxTranscript;
        for (size_t i = 0; i < drop; ++i) {
            display_rows_ -= wrapped_row_count(transcript_[i].text);
        }
        if (display_rows_ < 0) {
            display_rows_ = 0;
        }
        transcript_.erase(transcript_.begin(), transcript_.begin() + (std::ptrdiff_t) drop);
        pending_from_ = pending_from_ > drop ? pending_from_ - drop : 0;
    }
    if (view_offset_ > 0) {
        full_ = true; // keep the scrolled viewport stable as new lines arrive
    }
    dirty_ = true;
}

void Screen::commit_diff(const diff::FileDiff & d) {
    if (d.lines.empty()) {
        return;
    }
    commit_line("  ── " + d.path + " (+" + std::to_string(d.added) +
                    " -" + std::to_string(d.removed) + ")",
                Style::Title);
    for (const auto & line : d.lines) {
        char nums[64];
        Style style = Style::Dim;
        if (line.kind == diff::Kind::Add) {
            snprintf(nums, sizeof(nums), "%6s %6d + ", "", line.new_no);
            style = Style::DiffAdd;
        } else if (line.kind == diff::Kind::Del) {
            snprintf(nums, sizeof(nums), "%6d %6s - ", line.old_no, "");
            style = Style::DiffDel;
        } else if (line.kind == diff::Kind::Skip) {
            snprintf(nums, sizeof(nums), "%6s %6s   ", "", "");
        } else {
            snprintf(nums, sizeof(nums), "%6d %6d   ", line.old_no, line.new_no);
        }
        commit_line(std::string(nums) + line.text, style);
    }
}

void Screen::commit_text(const std::string & utf8, Style style) {
    const std::string s = sanitize_utf8(utf8);
    size_t start = 0;
    while (start <= s.size()) {
        const size_t nl = s.find('\n', start);
        const size_t end = nl == std::string::npos ? s.size() : nl;
        if (end > start || nl != std::string::npos) {
            commit_line(s.substr(start, end - start), style);
        }
        if (nl == std::string::npos) {
            break;
        }
        start = nl + 1;
    }
}

std::string Screen::export_text() const {
    std::string out;
    for (const auto & line : transcript_) {
        out += line.text;
        out += "\r\n";
    }
    if (!partial_.empty()) {
        out += partial_;
        out += "\r\n";
    }
    return out;
}

void Screen::show_system(const std::string & utf8, bool error) {
    const std::string s = sanitize_utf8(utf8);
    size_t start = 0;
    while (start <= s.size()) {
        const size_t nl = s.find('\n', start);
        const size_t end = nl == std::string::npos ? s.size() : nl;
        const std::string line = s.substr(start, end - start);
        if (!line.empty()) {
            const std::string t = trim_ascii(line);
            Style style = error ? Style::Error : Style::System;
            if (!error && starts_with(t, "/")) {
                style = Style::Command;
            }
            commit_line(line, style);
        } else {
            commit_line("", Style::Default);
        }
        if (nl == std::string::npos) {
            break;
        }
        start = nl + 1;
    }
}

void Screen::resize() {
    if (!term_) {
        return;
    }
    const Terminal::Size s = term_->size();
    cols_ = s.cols;
    rows_ = s.rows;
    display_rows_ = 0;
    for (const auto & line : transcript_) {
        display_rows_ += wrapped_row_count(line.text);
    }
    full_ = true;
    dirty_ = true;
}

void Screen::redraw() {
    if (!term_ || !dirty_) {
        return;
    }
    std::string out;
    if (full_) {
        full_render(out);
        full_ = false;
    } else {
        erase_tail(out);
        pending_from_ = std::min(pending_from_, transcript_.size());
        for (size_t i = pending_from_; i < transcript_.size(); ++i) {
            render_line(out, transcript_[i]);
        }
        pending_from_ = transcript_.size();
        const auto tail = build_tail();
        render_tail(out, tail);
    }
    append_scrollbar(out);
    term_->write(out);
    dirty_ = false;
}

void Screen::finish() {
    if (!term_) {
        return;
    }
    std::string out;
    erase_tail(out);
    term_->write(out);
}

void Screen::render_line(std::string & out, const Line & line) const {
    const std::wstring w = utf8_to_wstring(line.text);
    const int width = std::max(1, cols_ - 2);
    const auto rows = wrap_text(w, width);
    for (const auto & r : rows) {
        out += theme_.paint(line.style, wstring_to_utf8(r));
        out += "\r\n";
    }
}

void Screen::erase_tail(std::string & out) {
    const int limit = std::max(0, rows_ - 1);
    const int n = std::min(tail_height_, limit);
    if (n > 0) {
        out += "\x1b[";
        out += std::to_string(n);
        out += "A\r\x1b[J";
    }
    tail_height_ = 0;
}

void Screen::render_tail(std::string & out, const std::vector<std::string> & tail) {
    const int limit = std::max(0, rows_ - 1);
    const int n = std::min((int) tail.size(), limit);
    for (int i = 0; i < n; ++i) {
        out += tail[(size_t) i];
        out += "\r\n";
    }
    tail_height_ = n;
}

void Screen::scroll_by(int lines) {
    if (lines == 0) {
        return;
    }
    view_offset_ = std::max(0, view_offset_ + lines);
    full_ = true;
    dirty_ = true;
}

void Screen::scroll_to_bottom() {
    if (view_offset_ != 0) {
        view_offset_ = 0;
        full_ = true;
        dirty_ = true;
    }
}

bool Screen::scrollbar_hit(int x, int y) const {
    if (cols_ < 8 || rows_ < 4) {
        return false;
    }
    const int available = std::max(0, rows_ - 1 - tail_height_);
    if (available <= 0 || display_rows_ <= available || y < 1 || y > available) {
        return false;
    }
    const int bar_col = cols_ - 1;
    // Accept the last two cells: the glyph may be one or two cells wide.
    return x == bar_col || x == cols_;
}

void Screen::scrollbar_drag_to(int y) {
    if (cols_ < 8 || rows_ < 4) {
        return;
    }
    const int available = std::max(0, rows_ - 1 - tail_height_);
    const int total = display_rows_;
    if (available <= 0 || total <= available) {
        return;
    }
    const int range = total - available;
    int thumb_h = (int) ((long long) available * available / total);
    thumb_h = std::max(1, std::min(available, thumb_h));
    const int travel = available - thumb_h;
    if (travel <= 0 || range <= 0) {
        return;
    }
    const int pos = std::max(0, std::min(available - 1, y - 1));
    const int thumb_top = std::max(0, std::min(travel, pos - thumb_h / 2));
    const int start = (int) ((long long) thumb_top * range / travel);
    view_offset_ = std::max(0, std::min(range, range - start));
    full_ = true;
    dirty_ = true;
}

void Screen::full_render(std::string & out) {
    auto tail = build_tail();
    const int available = std::max(0, rows_ - (int) tail.size() - 1);

    // Flatten the committed transcript into display rows so the wheel can
    // scroll by visual lines, not by source lines (CJK wrapping included).
    struct DisplayRow {
        std::string text;
        Style style;
    };
    std::vector<DisplayRow> all;
    for (const auto & line : transcript_) {
        const auto rows = wrap_text(utf8_to_wstring(line.text), std::max(1, cols_ - 2));
        for (const auto & row : rows) {
            all.push_back({wstring_to_utf8(row), line.style});
        }
    }
    display_rows_ = (int) all.size();
    const int max_offset = std::max(0, (int) all.size() - available);
    view_offset_ = std::min(view_offset_, max_offset);
    const int start = std::max(0, (int) all.size() - available - view_offset_);
    const int end = std::min((int) all.size(), start + available);

    out += "\x1b[2J\x1b[H";
    for (int i = start; i < end; ++i) {
        out += theme_.paint(all[(size_t) i].style, all[(size_t) i].text);
        out += "\r\n";
    }
    tail_height_ = 0;
    render_tail(out, tail);
    pending_from_ = transcript_.size();
}

void Screen::append_fast_reply(const std::string & utf8) {
    if (utf8.empty()) {
        return;
    }
    fast_reply_ += sanitize_utf8(utf8);
    if (!fast_reply_active_) {
        full_ = true;
    }
    fast_reply_active_ = true;
    dirty_ = true;
}

void Screen::commit_fast_reply() {
    if (!fast_reply_active_) {
        return;
    }
    if (!fast_reply_.empty()) {
        commit_line("⚡ " + fast_reply_, Style::Accent);
    }
    fast_reply_.clear();
    fast_reply_active_ = false;
    full_ = true;
    dirty_ = true;
}

void Screen::finish_fast_reply(const std::string & final_text) {
    if (!fast_reply_active_) {
        if (!final_text.empty()) {
            commit_text("⚡ " + final_text, Style::Accent);
            full_ = true;
            dirty_ = true;
        }
        return;
    }
    if (!final_text.empty()) {
        fast_reply_ = sanitize_utf8(final_text);
    }
    commit_fast_reply();
}

std::vector<std::string> Screen::build_fast_lines() const {
    std::vector<std::string> out;
    if (!fast_reply_active_ || fast_reply_.empty()) {
        return out;
    }
    const int width = std::max(8, cols_ - 8);
    std::wstring text = sanitize(utf8_to_wstring(fast_reply_));
    const size_t nl = text.rfind(L'\n');
    if (nl != std::wstring::npos) {
        text = text.substr(nl + 1);
    }
    const int total = text_width(text);
    std::wstring shown = text;
    if (total > width) {
        const int tail_width = std::max(4, width - 3);
        shown = L".. " + slice_cells(text, total - tail_width, tail_width);
    }
    out.push_back(theme_.paint(Style::Accent, "⚡ " + wstring_to_utf8(shown)));
    return out;
}

std::vector<std::string> Screen::build_partial_lines() const {
    std::vector<std::string> out;
    if (partial_.empty()) {
        return out;
    }
    // One clipped line only: arbitrary model text must never change the
    // measured height of the live tail (a CJK-ambiguous cell would otherwise
    // break the cursor-up bookkeeping).
    const int width = std::max(8, cols_ - 8);
    std::wstring text = sanitize(utf8_to_wstring(partial_));
    const size_t nl = text.rfind(L'\n');
    if (nl != std::wstring::npos) {
        text = text.substr(nl + 1);
    }
    const int total = text_width(text);
    const Style st = in_code_ ? Style::Code : Style::Assistant;
    if (total <= width) {
        out.push_back(theme_.paint(st, wstring_to_utf8(text)));
    } else {
        const int tail_width = std::max(4, width - 3);
        const std::wstring vis = slice_cells(text, total - tail_width, tail_width);
        out.push_back(theme_.paint(st, ".. " + wstring_to_utf8(vis)));
    }
    return out;
}

std::vector<std::string> Screen::build_thinking_lines() const {
    std::vector<std::string> out;
    if (!thinking_active_) {
        return out;
    }
    const int width = std::max(8, cols_ - 8);
    auto rows = wrap_text(utf8_to_wstring(sanitize_utf8(reasoning_)), width);
    const int limit = thinking_expanded_
        ? std::min(12, std::max(3, rows_ / 3))
        : 1;
    if ((int) rows.size() > limit) {
        rows.erase(rows.begin(), rows.end() - limit);
    }
    std::string header = "  ✻ 思考中 | " + fmt_seconds(status_.phase_seconds);
    header += thinking_expanded_ ? " | Ctrl+O 收起" : " | Ctrl+O 展开";
    out.push_back(theme_.paint(Style::Accent,
        wstring_to_utf8(ellipsize(utf8_to_wstring(header), std::max(8, cols_ - 2)))));
    for (const auto & r : rows) {
        out.push_back("  " + theme_.paint(Style::Thinking,
            wstring_to_utf8(ellipsize(r, width))));
    }
    return out;
}

std::vector<std::string> Screen::build_menu_lines() const {
    std::vector<std::string> out;
    if (!menu_.visible || menu_.labels.empty()) {
        return out;
    }
    if (menu_.horizontal) {
        const int W = std::max(16, cols_ - 2);
        const int max_rows = std::min(3, std::max(1, rows_ / 4));
        struct ChipRow {
            std::vector<int> idx;
            int width = 0;
        };
        std::vector<ChipRow> rows;
        ChipRow cur;
        for (int i = 0; i < (int) menu_.labels.size(); ++i) {
            const std::string chip = " " + menu_.labels[(size_t) i] + " ";
            const int cw = (int) text_width(utf8_to_wstring(chip));
            if (!cur.idx.empty() && cur.width + 1 + cw > W) {
                rows.push_back(cur);
                cur = ChipRow{};
            }
            if (!cur.idx.empty()) {
                cur.width += 1;
            }
            cur.idx.push_back(i);
            cur.width += cw;
        }
        if (!cur.idx.empty()) {
            rows.push_back(cur);
        }

        int selected_row = 0;
        for (int r = 0; r < (int) rows.size(); ++r) {
            for (int idx : rows[(size_t) r].idx) {
                if (idx == menu_.selected) {
                    selected_row = r;
                }
            }
        }
        int first = 0;
        if (selected_row >= max_rows) {
            first = selected_row - max_rows + 1;
        }
        for (int r = first; r < (int) rows.size() && r < first + max_rows; ++r) {
            std::string line;
            for (size_t k = 0; k < rows[(size_t) r].idx.size(); ++k) {
                const int idx = rows[(size_t) r].idx[k];
                if (k) {
                    line += " ";
                }
                const std::string chip = " " + menu_.labels[(size_t) idx] + " ";
                line += theme_.paint(idx == menu_.selected ? Style::MenuSel : Style::Command, chip);
            }
            out.push_back(line);
        }
        if (menu_.selected >= 0 && menu_.selected < (int) menu_.descriptions.size()) {
            const std::string & d = menu_.descriptions[(size_t) menu_.selected];
            if (!d.empty()) {
                out.push_back("  " + theme_.paint(Style::MenuDesc,
                    wstring_to_utf8(ellipsize(utf8_to_wstring(d), std::max(4, W - 2)))));
            }
        }
        out.push_back(theme_.paint(Style::Dim,
            wstring_to_utf8(ellipsize(utf8_to_wstring(
                "  ↑/↓ 或 ←/→ 选择 · Enter 确认 · Esc 取消"), W))));
        return out;
    }
    const int max_rows = std::min(8, std::max(1, rows_ / 3));
    int first = 0;
    if (menu_.selected >= max_rows) {
        first = menu_.selected - max_rows + 1;
    }
    const int W = std::max(16, cols_ - 2);
    const int label_w = std::min(28, std::max(12, W / 2));
    for (int i = first; i < (int) menu_.labels.size() && i < first + max_rows; ++i) {
        const std::string & label = menu_.labels[(size_t) i];
        const std::string & desc = i < (int) menu_.descriptions.size()
            ? menu_.descriptions[(size_t) i] : std::string();
        std::wstring lw = utf8_to_wstring(label);
        lw = ellipsize(lw, label_w);
        std::string l = wstring_to_utf8(lw);
        std::string plain = "  " + l;
        if ((int) text_width(lw) < label_w) {
            plain += spaces(label_w - text_width(lw));
        }
        plain += "  ";
        const int desc_w = std::max(0, W - (int) text_width(utf8_to_wstring(plain)));
        plain += wstring_to_utf8(ellipsize(utf8_to_wstring(desc), desc_w));
        if (i == menu_.selected) {
            plain += spaces(W - (int) text_width(utf8_to_wstring(plain)));
            out.push_back(theme_.paint(Style::MenuSel, plain));
        } else {
            std::string styled = "  " + theme_.paint(Style::Command, l);
            const int pad = label_w - (int) text_width(lw);
            styled += spaces(pad);
            styled += "  " + theme_.paint(Style::MenuDesc,
                wstring_to_utf8(ellipsize(utf8_to_wstring(desc), std::max(0, desc_w))));
            out.push_back(styled);
        }
    }
    return out;
}

std::vector<std::string> Screen::build_approval_lines() const {
    std::vector<std::string> out;
    if (!approval_.visible) {
        return out;
    }
    const int W = std::max(16, cols_ - 2);
    const std::string risk = approval_.risk >= 2 ? "严重风险" : "敏感操作";
    out.push_back(theme_.paint(Style::Warning,
        wstring_to_utf8(ellipsize(utf8_to_wstring("  [!] 需要确认 · " + risk), W))));

    auto add_wrapped = [&](const std::string & text, int max_rows, Style style) {
        if (text.empty()) {
            return;
        }
        auto rows = wrap_text(utf8_to_wstring(sanitize_utf8(text)), std::max(8, W - 4));
        for (int i = 0; i < (int) rows.size() && i < max_rows; ++i) {
            out.push_back(theme_.paint(style,
                wstring_to_utf8(ellipsize(utf8_to_wstring("  " + wstring_to_utf8(rows[(size_t) i])),
                                          W))));
        }
    };
    add_wrapped(approval_.reason, 1, Style::Default);
    add_wrapped(approval_.summary, 1, Style::MenuDesc);
    out.push_back(theme_.paint(Style::MenuDesc,
        wstring_to_utf8(ellipsize(utf8_to_wstring(
            "  [y] 允许一次  [a] 本次会话  [r] 本轮全自动  [n] 拒绝"), W))));
    return out;
}

std::string Screen::build_status_line() const {
    // Keep this line ASCII/CJK only. In CJK locales conhost renders "ambiguous"
    // symbols such as · ● … as two cells, which used to make the status line
    // overflow and break the in-place redraw bookkeeping.
    const int W = std::max(16, cols_ - 2);
    static const char * frames[] = {"⠋","⠙","⠹","⠸","⠼","⠴","⠦","⠧","⠇","⠏"};

    const bool busy = status_.phase != StatusModel::Phase::Idle;
    const std::string spinner = busy ? frames[((int) (status_.phase_seconds * 10)) % 10] : "";

    std::string plain;
    std::string styled;
    auto add = [&](Style s, const std::string & text) {
        plain += text;
        styled += theme_.paint(s, text);
    };

    add(Style::Status, "  ");
    if (status_.phase == StatusModel::Phase::Idle) {
        add(Style::StatusOk, "ready");
        if (!status_.model.empty()) {
            add(Style::Status, " | " + status_.model);
        }
        if (status_.n_ctx > 0) {
            add(Style::Status, " | ctx " + std::to_string(status_.n_ctx / 1024) + "K");
        }
    } else if (status_.phase == StatusModel::Phase::Waiting) {
        add(Style::StatusBusy, spinner + " 酝酿中");
        add(Style::Status, " | " + fmt_seconds(status_.phase_seconds));
        if (status_.iteration > 0) {
            add(Style::Status, " | iter " + std::to_string(status_.iteration));
        }
    } else if (status_.phase == StatusModel::Phase::Thinking) {
        add(Style::StatusBusy, spinner + " 思考中");
        add(Style::Status, " | " + fmt_seconds(status_.phase_seconds));
    } else if (status_.phase == StatusModel::Phase::Answering) {
        add(Style::StatusBusy, spinner + " 生成中");
        if (status_.last_completion_tokens > 0) {
            add(Style::Status, " | " + std::to_string(status_.last_completion_tokens) + " tok");
        }
        if (status_.last_tps > 0) {
            add(Style::Status, " | " + fmt_tps(status_.last_tps));
        }
    } else if (status_.phase == StatusModel::Phase::Tool) {
        add(Style::StatusBusy, spinner + " 工具 " + status_.tool_name);
        add(Style::Status, " | " + fmt_seconds(status_.phase_seconds));
    } else {
        add(Style::StatusErr, "错误");
    }

    if (status_.tool_count > 0) {
        add(Style::Status, " | tools " + std::to_string(status_.tool_count));
    }
    if (status_.queued > 0) {
        add(Style::Status, " | queue " + std::to_string(status_.queued));
    }
    if (view_offset_ > 0) {
        add(Style::StatusWarn, " | 上滚 " + std::to_string(view_offset_) + " 行");
    }

    std::string right_plain;
    std::string right_styled;
    Style health_style = Style::Status;
    std::string label = "未知";
    if (status_.server == 1) {
        health_style = Style::StatusErr;
        label = "离线";
    } else if (status_.server == 2) {
        health_style = Style::StatusWarn;
        label = "加载中";
    } else if (status_.server == 3) {
        health_style = Style::StatusOk;
        label = "就绪";
    }
    right_plain = "server " + label;
    right_styled = theme_.paint(Style::Status, "server ") + theme_.paint(health_style, label);

    const int lw = (int) text_width(utf8_to_wstring(plain));
    const int rw = (int) text_width(utf8_to_wstring(right_plain));
    if (lw + rw + 3 <= W) {
        return styled + spaces(W - lw - rw) + right_styled;
    }
    if (lw <= W) {
        return styled + spaces(W - lw);
    }
    return theme_.paint(Style::Status, wstring_to_utf8(
        ellipsize(utf8_to_wstring(plain), W)));
}

std::vector<std::string> Screen::build_input_box() const {
    const int W = std::max(16, cols_ - 2);
    const int cw = std::max(4, W - 6);
    const int tw = std::max(1, cw - 2); // two spare cells absorb width quirks
    const int max_rows = std::min(4, std::max(1, rows_ - 8));
    const int n_lines = std::max(1, (int) input_.lines.size());
    const int visible = std::min(max_rows, n_lines);
    int first = 0;
    if (input_.caret_line >= visible) {
        first = input_.caret_line - visible + 1;
    }

    std::vector<std::string> out;

    // top border: "╭─ turbo-agent ────── model ─╮"
    {
        const int title_w = 11; // "turbo-agent"
        std::wstring right = ellipsize(utf8_to_wstring(status_.model), 24);
        int R = (int) text_width(right);
        int T = title_w;
        if (R > 0 && W - 8 - T - R < 1) {
            R = 0;
            right.clear();
        }
        if (T > 0 && W - 7 - T < 1) {
            T = 0;
        }
        int middle;
        if (T > 0 && R > 0) {
            middle = W - 8 - T - R;
        } else if (T > 0) {
            middle = W - 7 - T;
        } else if (R > 0) {
            middle = W - 7 - R;
        } else {
            middle = W - 6;
        }
        if (middle < 1) {
            middle = 1;
        }
        std::string line = theme_.paint(Style::Border, "╭─ ");
        if (T > 0) {
            line += theme_.paint(Style::Title, "turbo-agent");
            line += theme_.paint(Style::Border, " ");
        }
        line += theme_.paint(Style::Border, dashes(middle));
        if (R > 0) {
            line += theme_.paint(Style::Border, " ");
            line += theme_.paint(Style::Dim, wstring_to_utf8(right));
        }
        line += theme_.paint(Style::Border, " ─╮");
        out.push_back(line);
    }

    // content rows
    for (int row = 0; row < visible; ++row) {
        const int idx = first + row;
        const std::wstring text = idx < (int) input_.lines.size()
            ? sanitize(input_.lines[(size_t) idx]) : std::wstring();
        const std::string prompt = idx == 0 ? "› " : "  ";
        const bool caret_here = idx == input_.caret_line;

        std::string line = theme_.paint(Style::Border, "│ ");
        line += theme_.paint(idx == 0 ? Style::Accent : Style::Dim, prompt);
        int consumed = 0;

        if (text.empty() && idx == 0 && !input_.placeholder.empty()) {
            line += theme_.paint(Style::Caret, " ");
            const std::wstring ph = ellipsize(utf8_to_wstring(input_.placeholder), tw - 1);
            line += theme_.paint(Style::Dim, wstring_to_utf8(ph));
            consumed = 1 + (int) text_width(ph);
        } else {
            const int caret_pos = caret_here ? input_.caret_col : -1;
            const int scroll = caret_here ? std::max(0, caret_pos - std::max(1, tw - 2)) : 0;
            const std::wstring vis = slice_cells(text, scroll, tw);
            const int used = (int) text_width(vis);
            if (caret_here) {
                std::wstring before, cell, after;
                const int rel = caret_pos - scroll;
                if (rel >= 0 && rel < used && split_at_cells(vis, rel, before, cell, after)) {
                    line += theme_.paint(Style::Assistant, wstring_to_utf8(before));
                    line += theme_.paint(Style::Caret, wstring_to_utf8(cell));
                    line += theme_.paint(Style::Assistant, wstring_to_utf8(after));
                    consumed = used;
                } else {
                    line += theme_.paint(Style::Assistant, wstring_to_utf8(vis));
                    line += theme_.paint(Style::Caret, " ");
                    consumed = used + 1;
                }
            } else {
                line += theme_.paint(Style::Assistant, wstring_to_utf8(vis));
                consumed = used;
            }
        }
        const int pad = cw - consumed;
        line += spaces(pad > 0 ? pad : 0);
        line += theme_.paint(Style::Border, " │");
        out.push_back(line);
    }

    // bottom border
    out.push_back(theme_.paint(Style::Border,
        "╰" + dashes(std::max(1, W - 2)) + "╯"));
    return out;
}

std::vector<std::string> Screen::build_tail() const {
    std::vector<std::string> tail;
    if (!term_) {
        return tail;
    }
    const int W = std::max(16, cols_ - 2);

    // very small terminals: keep only a one-line input
    if (rows_ < 8) {
        std::wstring text;
        if (!input_.lines.empty()) {
            text = input_.lines[0];
        }
        std::string s = theme_.paint(Style::Accent, "› ") +
                        theme_.paint(Style::Assistant,
                            wstring_to_utf8(ellipsize(text, std::max(1, W - 3))));
        tail.push_back(s);
        return tail;
    }

    auto input_box = build_input_box();
    auto status = build_status_line();
    auto menu = build_menu_lines();
    auto approval = build_approval_lines();
    auto thinking = build_thinking_lines();
    auto fast = build_fast_lines();
    auto partial = build_partial_lines();

    // Keep the thinking status visually separated from the latest output.
    // A single blank line is part of the live tail and is included in the
    // height accounting below.
    if (!thinking.empty() || status_.phase == StatusModel::Phase::Thinking) {
        thinking.insert(thinking.begin(), "");
    }

    const int limit = rows_ - 1;
    auto total = [&]() {
        // status line + one blank line above and below it
        return (int) (fast.size() + partial.size() + thinking.size() + 3 + menu.size() +
                      approval.size() + input_box.size());
    };
    // trim by priority: thinking body -> thinking header -> menu -> old partial
    while (total() > limit) {
        if (thinking.size() > 1) {
            thinking.pop_back();
        } else if (!thinking.empty()) {
            thinking.clear();
        } else if (!menu.empty()) {
            menu.pop_back();
        } else if (!fast.empty()) {
            fast.clear();
        } else if (!partial.empty()) {
            partial.erase(partial.begin());
        } else {
            break;
        }
    }

    tail.insert(tail.end(), fast.begin(), fast.end());
    tail.insert(tail.end(), partial.begin(), partial.end());
    tail.insert(tail.end(), thinking.begin(), thinking.end());
    tail.push_back("");
    tail.push_back(status);
    tail.push_back("");
    tail.insert(tail.end(), menu.begin(), menu.end());
    tail.insert(tail.end(), approval.begin(), approval.end());
    tail.insert(tail.end(), input_box.begin(), input_box.end());
    if ((int) tail.size() > limit) {
        tail.resize((size_t) std::max(0, limit));
    }
    return tail;
}

int Screen::wrapped_row_count(const std::string & text) const {
    const int width = std::max(1, cols_ - 2);
    return (int) wrap_text(utf8_to_wstring(text), width).size();
}

void Screen::append_scrollbar(std::string & out) const {
    if (cols_ < 8 || rows_ < 4) {
        return;
    }
    // The transcript occupies the rows above the live tail. Content is wrapped
    // to cols_-2, so the second-to-last cell is free for a one-column bar.
    const int available = std::max(0, rows_ - 1 - tail_height_);
    const int total = display_rows_;
    if (available <= 0 || total <= available) {
        return;
    }
    const int range = total - available;
    const int offset = std::min(std::max(0, view_offset_), range);
    const int start = range - offset; // 0 = top of history
    int thumb_h = (int) ((long long) available * available / total);
    thumb_h = std::max(1, std::min(available, thumb_h));
    int thumb_top = 0;
    if (range > 0) {
        thumb_top = (int) ((long long) (available - thumb_h) * start / range);
    }
    thumb_top = std::max(0, std::min(available - thumb_h, thumb_top));

    const int bar_col = cols_ - 1;
    int origin_x = 0;
    int origin_y = 0;
    if (term_) {
        const Terminal::Origin o = term_->origin();
        origin_x = o.left;
        origin_y = o.top;
    }
    out += "\x1b" "7"; // save cursor: absolute bar positioning must not disturb
    for (int i = 0; i < available; ++i) { // the renderer's relative cursor math
        const bool thumb = i >= thumb_top && i < thumb_top + thumb_h;
        out += "\x1b[";
        out += std::to_string(i + 1 + origin_y);
        out += ";";
        out += std::to_string(bar_col + origin_x);
        out += "H";
        out += theme_.paint(thumb ? Style::Accent : Style::Border,
                            thumb ? "\xE2\x96\x88" : "\xE2\x94\x82");
    }
    out += "\x1b" "8"; // restore cursor
}

} // namespace ui

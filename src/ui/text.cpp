#include "text.h"

#include <windows.h>

#include <algorithm>

namespace ui {

std::wstring utf8_to_wstring(const std::string & s) {
    if (s.empty()) {
        return {};
    }
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int) s.size(), nullptr, 0);
    if (n <= 0) {
        // invalid input: decode leniently, replacing bad bytes
        n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
        if (n <= 0) {
            return {};
        }
    }
    std::wstring w((size_t) n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), &w[0], n);
    return w;
}

std::string wstring_to_utf8(const std::wstring & s) {
    if (s.empty()) {
        return {};
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return {};
    }
    std::string out((size_t) n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int) s.size(), &out[0], n, nullptr, nullptr);
    return out;
}

uint32_t next_codepoint(const std::wstring & s, size_t & i) {
    if (i >= s.size()) {
        return 0;
    }
    const uint32_t c = (uint32_t) (uint16_t) s[i++];
    if (c >= 0xD800 && c <= 0xDBFF && i < s.size()) {
        const uint32_t low = (uint32_t) (uint16_t) s[i];
        if (low >= 0xDC00 && low <= 0xDFFF) {
            ++i;
            return 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
        }
    }
    return c;
}

int codepoint_width(uint32_t cp) {
    if (cp == 0) {
        return 0;
    }
    // combining marks and zero-width controls
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xFE20 && cp <= 0xFE2F) ||
        (cp >= 0xE0100 && cp <= 0xE01EF) || cp == 0xFEFF ||
        (cp >= 0x200B && cp <= 0x200F)) {
        return 0;
    }
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) {
        return 0;
    }
    // Characters the Windows console renders double-width in CJK locales even
    // though they are only "ambiguous" in Unicode. Measured on conhost with
    // the default Chinese font: · … — – “ ” ‘ ’ ± × ÷ → ← ↑ ↓ ● ○ ◆ ◇ ■ □
    // ▲ △ ▼ ▽ ◎ ※ ★ ☆ ▶ ◀ ⏺ are 2 cells; ─ │ ╭ ╮ ╰ ╯ › ❯ ✻ ☰ ⇥ ↳ ▸ ✓ ✗ are 1.
    if (cp == 0x00B7 || cp == 0x2026 || cp == 0x2013 || cp == 0x2014 ||
        cp == 0x2018 || cp == 0x2019 || cp == 0x201C || cp == 0x201D ||
        cp == 0x00B1 || cp == 0x00D7 || cp == 0x00F7 ||
        (cp >= 0x2190 && cp <= 0x2193) ||
        cp == 0x25CF || cp == 0x25CB || cp == 0x25A0 || cp == 0x25A1 ||
        cp == 0x25B2 || cp == 0x25B3 || cp == 0x25BC || cp == 0x25BD ||
        cp == 0x25C0 || cp == 0x25B6 || cp == 0x25C6 || cp == 0x25C7 ||
        cp == 0x25CE || cp == 0x2605 || cp == 0x2606 || cp == 0x203B ||
        cp == 0x23FA) {
        return 2;
    }
    // East Asian wide / fullwidth
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2329 && cp <= 0x232A) ||
        (cp >= 0x2E80 && cp <= 0x303E) ||
        (cp >= 0x3041 && cp <= 0x33FF) ||
        (cp >= 0x3400 && cp <= 0x4DBF) ||
        (cp >= 0x4E00 && cp <= 0x9FFF) ||
        (cp >= 0xA000 && cp <= 0xA4CF) ||
        (cp >= 0xA960 && cp <= 0xA97F) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1B000 && cp <= 0x1B001) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) {
        return 2;
    }
    return 1;
}

int text_width(const std::wstring & s) {
    int w = 0;
    size_t i = 0;
    while (i < s.size()) {
        w += codepoint_width(next_codepoint(s, i));
    }
    return w;
}

std::wstring sanitize(const std::wstring & s) {
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        const size_t before = i;
        const uint32_t cp = next_codepoint(s, i);
        if (cp == '\r') {
            // normalise CRLF / CR to LF
            if (i < s.size() && s[i] == L'\n') {
                ++i;
            }
            out += L'\n';
        } else if (cp == '\n') {
            out += L'\n';
        } else if (cp == '\t') {
            out += L"    ";
        } else if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0) ||
                   (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069)) {
            // drop control and bidi-override characters
        } else if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out += L'?';
        } else if (i - before == 2) {
            out += s[before];
            out += s[before + 1];
        } else {
            out += s[before];
        }
    }
    return out;
}

std::string sanitize_utf8(const std::string & s) {
    return wstring_to_utf8(sanitize(utf8_to_wstring(s)));
}

std::string strip_ansi(const std::string & s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        const unsigned char c = (unsigned char) s[i];
        if (c != 0x1B) {
            out += (char) c;
            ++i;
            continue;
        }
        ++i;
        if (i < s.size() && s[i] == '[') {
            ++i;
            while (i < s.size()) {
                const unsigned char b = (unsigned char) s[i++];
                if (b >= 0x40 && b <= 0x7E) {
                    break;
                }
            }
        } else if (i < s.size() && s[i] == ']') {
            ++i;
            while (i < s.size() && (unsigned char) s[i] != 0x07 && (unsigned char) s[i] != 0x1B) {
                ++i;
            }
            if (i < s.size() && (unsigned char) s[i] == 0x1B) {
                ++i;
            } else if (i < s.size() && (unsigned char) s[i] == 0x07) {
                ++i;
            }
        } else if (i < s.size()) {
            ++i; // two-byte escape such as ESC c
        }
    }
    return out;
}

std::vector<std::wstring> wrap_text(const std::wstring & s, int width) {
    if (width < 1) {
        width = 1;
    }
    std::vector<std::wstring> lines;
    std::wstring para;
    auto flush_para = [&]() {
        if (para.empty()) {
            lines.push_back(std::wstring());
            return;
        }
        std::wstring line;
        int line_w = 0;
        size_t last_space = std::wstring::npos;
        for (size_t i = 0; i < para.size(); ) {
            const size_t before = i;
            const uint32_t cp = next_codepoint(para, i);
            const int w = codepoint_width(cp);
            if (cp == ' ' && line.empty()) {
                continue; // do not start a visual line with a space
            }
            if (line_w + w > width && !line.empty()) {
                if (last_space != std::wstring::npos && last_space > 0) {
                    lines.push_back(line.substr(0, last_space));
                    line = line.substr(last_space + 1);
                    line_w = text_width(line);
                    last_space = std::wstring::npos;
                    if (cp == ' ' && line.empty()) {
                        continue;
                    }
                } else {
                    lines.push_back(line);
                    line.clear();
                    line_w = 0;
                    if (cp == ' ') {
                        continue;
                    }
                }
            }
            if (cp == ' ') {
                last_space = line.size();
            }
            line.append(para, before, i - before);
            line_w += w;
        }
        lines.push_back(line);
    };
    for (size_t i = 0; i < s.size(); ) {
        const size_t before = i;
        const uint32_t cp = next_codepoint(s, i);
        if (cp == '\n') {
            flush_para();
            para.clear();
        } else {
            para.append(s, before, i - before);
        }
    }
    flush_para();
    if (lines.empty()) {
        lines.push_back(std::wstring());
    }
    return lines;
}

std::wstring ellipsize(const std::wstring & s, int width) {
    if (width <= 0) {
        return {};
    }
    if (text_width(s) <= width) {
        return s;
    }
    // "…" is rendered two cells wide by the Windows console in CJK locales.
    if (width <= 2) {
        return std::wstring((size_t) width, L'.');
    }
    std::wstring out;
    int used = 0;
    for (size_t i = 0; i < s.size(); ) {
        const size_t before = i;
        const uint32_t cp = next_codepoint(s, i);
        const int w = codepoint_width(cp);
        if (used + w > width - 2) {
            break;
        }
        out.append(s, before, i - before);
        used += w;
    }
    out += L'…';
    return out;
}

std::wstring repeat_w(wchar_t c, int count) {
    if (count <= 0) {
        return {};
    }
    return std::wstring((size_t) count, c);
}

std::wstring slice_cells(const std::wstring & s, int start, int cells) {
    if (cells <= 0) {
        return {};
    }
    std::wstring out;
    int col = 0;
    int used = 0;
    for (size_t i = 0; i < s.size(); ) {
        const size_t before = i;
        const uint32_t cp = next_codepoint(s, i);
        const int w = codepoint_width(cp);
        const int next = col + w;
        if (next <= start) {
            col = next;
            continue;
        }
        if (used + w > cells) {
            break;
        }
        out.append(s, before, i - before);
        used += w;
        col = next;
    }
    return out;
}

} // namespace ui

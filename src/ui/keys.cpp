#include "keys.h"

#include <algorithm>

namespace ui {

namespace {

bool is_control_probe(const std::wstring & text) {
    if (text.size() < 2 || text[0] != L'\x1b') {
        return false;
    }
    const wchar_t kind = text[1];
    return kind == L'[' || kind == L']' || kind == L'P' ||
           kind == L'X' || kind == L'^' || kind == L'_';
}

// SGR mouse report: ESC [ < button ; x ; y M/m
// X10/normal report: ESC [ M followed by three raw bytes (button+32, x+32, y+32)
bool parse_mouse_report(const std::wstring & probe, KeyEvent & out) {
    int code = -1;
    int x = 0;
    int y = 0;
    bool release = false;
    if (probe.size() >= 6 && probe[0] == L'\x1b' && probe[1] == L'[' &&
        probe[2] == L'M') {
        code = (int) (unsigned char) probe[3] - 32;
        x = (int) (unsigned char) probe[4] - 32;
        y = (int) (unsigned char) probe[5] - 32;
        release = (code & ~(4 | 8 | 16 | 32)) == 3;
    } else if (probe.size() >= 6 && probe.compare(0, 3, L"\x1b[<") == 0) {
        const wchar_t last = probe.back();
        if (last != L'M' && last != L'm') {
            return false;
        }
        release = last == L'm';
        int vals[3]{};
        int n = 0;
        int cur = 0;
        bool digits = false;
        for (size_t i = 3; i + 1 < probe.size(); ++i) {
            const wchar_t c = probe[i];
            if (c >= L'0' && c <= L'9') {
                cur = cur * 10 + (c - L'0');
                digits = true;
            } else if (c == L';') {
                if (!digits || n >= 2) {
                    return false;
                }
                vals[n++] = cur;
                cur = 0;
                digits = false;
            } else {
                return false;
            }
        }
        if (!digits || n != 2) {
            return false;
        }
        vals[2] = cur;
        code = vals[0];
        x = vals[1];
        y = vals[2];
    } else {
        return false;
    }
    const bool motion = (code & 32) != 0;
    const int base = code & ~(4 | 8 | 16 | 32); // drop modifiers and motion bit
    out = KeyEvent{};
    out.mouse_x = x;
    out.mouse_y = y;
    if (base == 64 || base == 65) {
        out.key = base == 64 ? Key::WheelUp : Key::WheelDown;
        out.wheel = base == 64 ? 1 : -1;
        return true;
    }
    if (base != 0) {
        return false; // middle/right/horizontal wheel: not used by the TUI
    }
    if (release) {
        out.key = Key::MouseUp;
    } else if (motion) {
        out.key = Key::MouseMove;
    } else {
        out.key = Key::MouseDown;
    }
    out.mouse_button = 0;
    return true;
}

// Standard VT cursor/editing sequences (CSI and SS3). Windows Terminal
// delivers these as character streams when VT input is enabled.
bool parse_special_key(const std::wstring & probe, KeyEvent & out) {
    if (probe.size() < 3 || probe[0] != L'\x1b') {
        return false;
    }
    if (probe[1] != L'[' && probe[1] != L'O') {
        return false;
    }
    const wchar_t last = probe.back();
    Key key = Key::Unknown;
    switch (last) {
    case L'A': key = Key::Up; break;
    case L'B': key = Key::Down; break;
    case L'C': key = Key::Right; break;
    case L'D': key = Key::Left; break;
    case L'H': key = Key::Home; break;
    case L'F': key = Key::End; break;
    case L'Z': key = Key::ShiftTab; break;
    case L'~': {
        int n = 0;
        bool digits = false;
        for (size_t i = 2; i + 1 < probe.size(); ++i) {
            const wchar_t c = probe[i];
            if (c >= L'0' && c <= L'9') {
                n = n * 10 + (c - L'0');
                digits = true;
            } else {
                break; // parameters/modifiers after the first field
            }
        }
        if (!digits) {
            return false;
        }
        if (n == 1 || n == 7) {
            key = Key::Home;
        } else if (n == 3) {
            key = Key::Delete;
        } else if (n == 4 || n == 8) {
            key = Key::End;
        } else if (n == 5) {
            key = Key::PageUp;
        } else if (n == 6) {
            key = Key::PageDown;
        }
        break;
    }
    default:
        return false;
    }
    if (key == Key::Unknown) {
        return false;
    }
    out = KeyEvent{};
    out.key = key;
    return true;
}

} // namespace

bool translate_record(const INPUT_RECORD & rec, KeyEvent & out) {
    if (rec.EventType == WINDOW_BUFFER_SIZE_EVENT) {
        out.key = Key::Resize;
        return true;
    }
    if (rec.EventType == MOUSE_EVENT) {
        const MOUSE_EVENT_RECORD & m = rec.Event.MouseEvent;
        int origin_x = 0;
        int origin_y = 0;
        CONSOLE_SCREEN_BUFFER_INFO info{};
        if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) {
            origin_x = info.srWindow.Left;
            origin_y = info.srWindow.Top;
        }
        out = KeyEvent{};
        out.mouse_x = (int) m.dwMousePosition.X - origin_x + 1;
        out.mouse_y = (int) m.dwMousePosition.Y - origin_y + 1;
        if (m.dwEventFlags & MOUSE_WHEELED) {
            const SHORT delta = (SHORT) HIWORD(m.dwButtonState);
            if (delta == 0) {
                return false;
            }
            out.key = delta > 0 ? Key::WheelUp : Key::WheelDown;
            out.wheel = delta > 0 ? 1 : -1;
            return true;
        }
        if (m.dwEventFlags & MOUSE_HWHEELED) {
            return false;
        }
        const bool left =
            (m.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) != 0;
        if (m.dwEventFlags & MOUSE_MOVED) {
            if (!left) {
                return false;
            }
            out.key = Key::MouseMove;
        } else if (m.dwEventFlags & DOUBLE_CLICK) {
            out.key = Key::MouseDown;
        } else if (left) {
            out.key = Key::MouseDown;
        } else {
            out.key = Key::MouseUp;
        }
        out.mouse_button = 0;
        return true;
    }
    if (rec.EventType != KEY_EVENT || !rec.Event.KeyEvent.bKeyDown) {
        return false;
    }
    const KEY_EVENT_RECORD & k = rec.Event.KeyEvent;
    const DWORD st = k.dwControlKeyState;
    const bool ctrl = (st & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
    const bool alt = (st & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0;
    const bool shift = (st & SHIFT_PRESSED) != 0;

    out = KeyEvent{};

    switch (k.wVirtualKeyCode) {
    case VK_RETURN:
        out.key = (shift || alt) ? Key::Newline : Key::Enter;
        return true;
    case VK_BACK:
        out.key = Key::Backspace;
        return true;
    case VK_DELETE:
        out.key = Key::Delete;
        return true;
    case VK_LEFT:
        out.key = Key::Left;
        return true;
    case VK_RIGHT:
        out.key = Key::Right;
        return true;
    case VK_UP:
        out.key = Key::Up;
        return true;
    case VK_DOWN:
        out.key = Key::Down;
        return true;
    case VK_HOME:
        out.key = Key::Home;
        return true;
    case VK_END:
        out.key = Key::End;
        return true;
    case VK_PRIOR:
        out.key = Key::PageUp;
        return true;
    case VK_NEXT:
        out.key = Key::PageDown;
        return true;
    case VK_TAB:
        out.key = shift ? Key::ShiftTab : Key::Tab;
        return true;
    case VK_ESCAPE:
        out.key = Key::Esc;
        return true;
    case VK_F2:
        out.key = Key::F2;
        return true;
    default:
        break;
    }

    // Ctrl+letter commands (Ctrl+Alt is AltGr when it produces a printable
    // character, so only map plain Ctrl).
    if (ctrl && !alt) {
        switch (k.wVirtualKeyCode) {
        case 'C': out.key = Key::CtrlC; return true;
        case 'D': out.key = Key::CtrlD; return true;
        case 'G': out.key = Key::CtrlG; return true;
        case 'O': out.key = Key::CtrlO; return true;
        case 'Y': out.key = Key::CtrlY; return true;
        case 'L': out.key = Key::CtrlL; return true;
        case 'U': out.key = Key::CtrlU; return true;
        case 'W': out.key = Key::CtrlW; return true;
        case 'K': out.key = Key::CtrlK; return true;
        case 'A': out.key = Key::CtrlA; return true;
        case 'E': out.key = Key::CtrlE; return true;
        case 'J': out.key = Key::Newline; return true;
        default: break;
        }
    }

    const wchar_t ch = k.uChar.UnicodeChar;
    // With VT input enabled, Enter may arrive as a Unicode CR with no
    // VK_RETURN. Do not drop it as an untyped control character.
    if (ch == L'\r') {
        out.key = (shift || alt) ? Key::Newline : Key::Enter;
        return true;
    }
    if (ch == L'\n') {
        out.key = Key::Newline;
        return true;
    }
    // VT paths may encode Backspace as DEL or BS without VK_BACK.
    if (ch == 0x7F || ch == L'\b') {
        out.key = Key::Backspace;
        return true;
    }
    // With ENABLE_VIRTUAL_TERMINAL_INPUT some terminals deliver Ctrl+letter
    // only as the control character without a usable virtual key code (notably
    // Ctrl+G = 0x07). Map the remaining control characters explicitly so the
    // shortcuts keep working in every console host.
    if (ch > 0 && ch < 0x20) {
        switch (ch) {
        case 0x01: out.key = Key::CtrlA; return true;
        case 0x03: out.key = Key::CtrlC; return true;
        case 0x04: out.key = Key::CtrlD; return true;
        case 0x05: out.key = Key::CtrlE; return true;
        case 0x07: out.key = Key::CtrlG; return true;
        case 0x09: out.key = Key::Tab; return true;
        case 0x0B: out.key = Key::CtrlK; return true;
        case 0x0C: out.key = Key::CtrlL; return true;
        case 0x0F: out.key = Key::CtrlO; return true;
        case 0x15: out.key = Key::CtrlU; return true;
        case 0x17: out.key = Key::CtrlW; return true;
        case 0x19: out.key = Key::CtrlY; return true;
        default: break;
        }
    }
    if (ch >= 0x20 && ch != 0x7F) {
        out.key = Key::Char;
        out.ch = ch;
        return true;
    }
    return false;
}

void InputDecoder::flush_probe(std::vector<KeyEvent> & out) {
    // An unrecognised terminal report is not user text. Only a bare Escape or
    // a non-control sequence is translated into ordinary input.
    if (!is_control_probe(probe_text_)) {
        for (const auto & key : probe_keys_) {
            INPUT_RECORD rec{};
            rec.EventType = KEY_EVENT;
            rec.Event.KeyEvent = key;
            KeyEvent ev;
            if (translate_record(rec, ev)) {
                out.push_back(std::move(ev));
            }
        }
    }
    probe_keys_.clear();
    probe_text_.clear();
}

void InputDecoder::flush(std::vector<KeyEvent> & out) {
    flush_probe(out);
}

void InputDecoder::emit_wheel(KeyEvent ev, bool from_vt,
                              std::vector<KeyEvent> & out) {
    // A terminal that exposes both Win32 MOUSE_EVENT records and VT mouse
    // reports may deliver the same notch twice, in either order. Once VT
    // reports are active the Win32 channel is ignored; for the transition,
    // suppress a VT report that immediately follows a Win32 one.
    const unsigned long long now = GetTickCount64();
    if (from_vt && last_mouse_wheel_ms_ != 0 &&
        now - last_mouse_wheel_ms_ < 10) {
        return;
    }
    if (!from_vt) {
        last_mouse_wheel_ms_ = now;
    }
    out.push_back(std::move(ev));
}

void InputDecoder::feed(const INPUT_RECORD & rec, std::vector<KeyEvent> & out) {
    static const std::wstring start = L"\x1b[200~";
    static const std::wstring finish = L"\x1b[201~";
    if (rec.EventType != KEY_EVENT) {
        if (!probe_keys_.empty()) {
            flush_probe(out);
        }
        // Once VT mouse reports are flowing, ignore the Win32 mouse channel so
        // a terminal that exposes both does not double-scroll the transcript.
        if (rec.EventType == MOUSE_EVENT && vt_mouse_ && vt_mouse_seen_) {
            return;
        }
        KeyEvent ev;
        if (translate_record(rec, ev)) {
            if (ev.key == Key::WheelUp || ev.key == Key::WheelDown) {
                emit_wheel(std::move(ev), false, out);
            } else {
                out.push_back(std::move(ev));
            }
        }
        return;
    }
    const KEY_EVENT_RECORD & key = rec.Event.KeyEvent;
    if (!key.bKeyDown) {
        return;
    }
    const wchar_t ch = key.uChar.UnicodeChar;

    // Enter must remain actionable even after an incomplete terminal report.
    // Paste mode is excluded because its CR/LF characters belong to the payload.
    if (!paste_active_ && !probe_keys_.empty() &&
        (key.wVirtualKeyCode == VK_RETURN || ch == L'\r' || ch == L'\n')) {
        flush_probe(out);
    }

    if (paste_active_) {
        if (ch == 0) {
            return;
        }
        paste_raw_.push_back(ch);
        if (paste_raw_.size() >= finish.size() &&
            paste_raw_.compare(paste_raw_.size() - finish.size(), finish.size(), finish) == 0) {
            paste_raw_.resize(paste_raw_.size() - finish.size());
            std::wstring normalized;
            normalized.reserve(paste_raw_.size());
            for (size_t i = 0; i < paste_raw_.size(); ++i) {
                if (paste_raw_[i] == L'\r') {
                    if (i + 1 < paste_raw_.size() && paste_raw_[i + 1] == L'\n') {
                        ++i;
                    }
                    normalized.push_back(L'\n');
                } else {
                    normalized.push_back(paste_raw_[i]);
                }
            }
            KeyEvent ev;
            ev.key = Key::Paste;
            ev.text = std::move(normalized);
            out.push_back(std::move(ev));
            paste_raw_.clear();
            paste_active_ = false;
        }
        return;
    }

    if (ch == 0x1b || !probe_text_.empty()) {
        if (ch != 0) {
            probe_text_.push_back(ch);
            probe_keys_.push_back(key);
        }
        const bool prefix = probe_text_.size() <= start.size() &&
            std::equal(probe_text_.begin(), probe_text_.end(), start.begin());
        if (prefix) {
            if (probe_text_ == start) {
                probe_text_.clear();
                probe_keys_.clear();
                paste_raw_.clear();
                paste_active_ = true;
            }
            return;
        }
        if (is_control_probe(probe_text_)) {
            const wchar_t kind = probe_text_[1];
            const wchar_t last = probe_text_.back();
            bool complete = false;
            if (kind == L'[') {
                if (probe_text_.size() >= 3 && probe_text_[2] == L'M') {
                    // X10 report: ESC [ M plus three payload bytes.
                    complete = probe_text_.size() >= 6;
                } else {
                    complete = last >= 0x40 && last <= 0x7e;
                }
            } else {
                complete = last == 0x07 ||
                    (last == L'\\' && probe_text_.size() >= 2 &&
                     probe_text_[probe_text_.size() - 2] == 0x1b);
            }
            if (complete) {
                KeyEvent ev;
                if (parse_mouse_report(probe_text_, ev)) {
                    vt_mouse_seen_ = true;
                    if (ev.key == Key::WheelUp || ev.key == Key::WheelDown) {
                        emit_wheel(std::move(ev), true, out);
                    } else {
                        out.push_back(std::move(ev));
                    }
                } else if (parse_special_key(probe_text_, ev)) {
                    out.push_back(std::move(ev));
                }
                probe_text_.clear();
                probe_keys_.clear();
            }
            return;
        }
        flush_probe(out);
        return;
    }

    KeyEvent ev;
    if (translate_record(rec, ev)) {
        out.push_back(std::move(ev));
    }
}

} // namespace ui

#include "keys.h"

#include <algorithm>

namespace ui {

bool translate_record(const INPUT_RECORD & rec, KeyEvent & out) {
    if (rec.EventType == WINDOW_BUFFER_SIZE_EVENT) {
        out.key = Key::Resize;
        return true;
    }
    if (rec.EventType == MOUSE_EVENT) {
        const MOUSE_EVENT_RECORD & m = rec.Event.MouseEvent;
        if ((m.dwEventFlags & MOUSE_WHEELED) == 0) {
            return false; // clicks/drags belong to Windows Terminal selection
        }
        const SHORT delta = (SHORT) HIWORD(m.dwButtonState);
        if (delta == 0) {
            return false;
        }
        out = KeyEvent{};
        out.key = delta > 0 ? Key::WheelUp : Key::WheelDown;
        out.wheel = delta > 0 ? 1 : -1;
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
    if (ch >= 0x20 && ch != 0x7F) {
        out.key = Key::Char;
        out.ch = ch;
        return true;
    }
    return false;
}

void InputDecoder::flush_probe(std::vector<KeyEvent> & out) {
    for (const auto & key : probe_keys_) {
        INPUT_RECORD rec{};
        rec.EventType = KEY_EVENT;
        rec.Event.KeyEvent = key;
        KeyEvent ev;
        if (translate_record(rec, ev)) {
            out.push_back(std::move(ev));
        }
    }
    probe_keys_.clear();
    probe_text_.clear();
}

void InputDecoder::flush(std::vector<KeyEvent> & out) {
    flush_probe(out);
}

void InputDecoder::feed(const INPUT_RECORD & rec, std::vector<KeyEvent> & out) {
    static const std::wstring start = L"\x1b[200~";
    static const std::wstring finish = L"\x1b[201~";
    if (rec.EventType != KEY_EVENT) {
        if (!probe_keys_.empty()) {
            flush_probe(out);
        }
        KeyEvent ev;
        if (translate_record(rec, ev)) {
            out.push_back(std::move(ev));
        }
        return;
    }
    const KEY_EVENT_RECORD & key = rec.Event.KeyEvent;
    if (!key.bKeyDown) {
        return;
    }
    const wchar_t ch = key.uChar.UnicodeChar;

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
        flush_probe(out);
        return;
    }

    KeyEvent ev;
    if (translate_record(rec, ev)) {
        out.push_back(std::move(ev));
    }
}

} // namespace ui

#include "keys.h"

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

} // namespace ui

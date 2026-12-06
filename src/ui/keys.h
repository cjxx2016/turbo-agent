#pragma once

// Console key translation, isolated from both the input thread and the editor.

#include <windows.h>

namespace ui {

enum class Key {
    Unknown,
    Char,
    Enter,
    Newline,   // Shift+Enter / Alt+Enter
    Backspace,
    Delete,
    Left,
    Right,
    Up,
    Down,
    Home,
    End,
    PageUp,
    PageDown,
    WheelUp,
    WheelDown,
    F2,
    Tab,
    ShiftTab,
    Esc,
    CtrlC,
    CtrlD,
    CtrlO,
    CtrlY,
    CtrlL,
    CtrlU,
    CtrlW,
    CtrlK,
    CtrlA,
    CtrlE,
    Resize,
};

struct KeyEvent {
    Key key = Key::Unknown;
    wchar_t ch = 0;
    int wheel = 0; // signed wheel notches for WheelUp/WheelDown
};

// returns false when the record carries no useful input
bool translate_record(const INPUT_RECORD & rec, KeyEvent & out);

} // namespace ui

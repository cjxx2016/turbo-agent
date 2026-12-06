#pragma once

// Console key translation, isolated from both the input thread and the editor.

#include <windows.h>

#include <string>
#include <vector>

namespace ui {

enum class Key {
    Unknown,
    Char,
    Enter,
    Newline,   // Ctrl+J / Shift+Enter / Alt+Enter
    Paste,     // one complete bracketed-paste payload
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
    std::wstring text; // complete normalized text for Paste
};

// returns false when the record carries no useful input
bool translate_record(const INPUT_RECORD & rec, KeyEvent & out);

// Stateful VT/bracketed-paste decoder used by the console input thread.
class InputDecoder {
public:
    void feed(const INPUT_RECORD & rec, std::vector<KeyEvent> & out);
    void flush(std::vector<KeyEvent> & out); // flush an incomplete escape probe

private:
    void flush_probe(std::vector<KeyEvent> & out);

    std::wstring probe_text_;
    std::vector<KEY_EVENT_RECORD> probe_keys_;
    bool paste_active_ = false;
    std::wstring paste_raw_;
};

} // namespace ui

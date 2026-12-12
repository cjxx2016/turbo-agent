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
    MouseDown,
    MouseMove,
    MouseUp,
    F2,
    Tab,
    ShiftTab,
    Esc,
    CtrlC,
    CtrlD,
    CtrlG,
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
    int mouse_x = 0; // 1-based screen cell for mouse events
    int mouse_y = 0;
    int mouse_button = 0; // 0 left, 1 middle, 2 right
    std::wstring text; // complete normalized text for Paste
};

// returns false when the record carries no useful input
bool translate_record(const INPUT_RECORD & rec, KeyEvent & out);

// Stateful VT/bracketed-paste decoder used by the console input thread.
class InputDecoder {
public:
    explicit InputDecoder(bool vt_mouse = false) : vt_mouse_(vt_mouse) {}

    void feed(const INPUT_RECORD & rec, std::vector<KeyEvent> & out);
    void flush(std::vector<KeyEvent> & out); // flush an incomplete escape probe

private:
    void flush_probe(std::vector<KeyEvent> & out);
    void emit_wheel(KeyEvent ev, bool from_vt, std::vector<KeyEvent> & out);

    std::wstring probe_text_;
    std::vector<KEY_EVENT_RECORD> probe_keys_;
    bool paste_active_ = false;
    std::wstring paste_raw_;
    bool vt_mouse_ = false;
    bool vt_mouse_seen_ = false;
    unsigned long long last_mouse_wheel_ms_ = 0;
};

} // namespace ui

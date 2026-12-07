#pragma once

// Thin Win32 console wrapper: VT output, raw key input, cursor handling and
// UTF-8 -> UTF-16 writes. Only this file touches the console API directly.

#include <windows.h>

#include <string>

namespace ui {

class Terminal {
public:
    struct Size {
        int cols = 80;
        int rows = 25;
    };
    struct Origin {
        int left = 0; // screen-buffer cell at the visible window's top-left
        int top = 0;
    };

    Terminal() = default;
    ~Terminal();
    Terminal(const Terminal &) = delete;
    Terminal & operator=(const Terminal &) = delete;

    // enter VT/raw mode; returns false with a reason when not a real console
    bool init(std::string & err);
    void shutdown();

    bool ready() const { return ready_; }
    HANDLE input() const { return hin_; }
    // true when the terminal was asked for VT (SGR) mouse reports
    bool vt_mouse() const { return vt_mouse_; }

    Size size() const;
    Origin origin() const;

    // write UTF-8 text; ANSI escape sequences pass through unchanged
    void write(const std::string & utf8);
    void flush();

    static bool is_console();

private:
    HANDLE hin_ = INVALID_HANDLE_VALUE;
    HANDLE hout_ = INVALID_HANDLE_VALUE;
    DWORD in_mode_ = 0;
    DWORD out_mode_ = 0;
    bool in_mode_saved_ = false;
    bool out_mode_saved_ = false;
    bool cursor_hidden_ = false;
    bool vt_mouse_ = false;
    bool ready_ = false;
};

} // namespace ui

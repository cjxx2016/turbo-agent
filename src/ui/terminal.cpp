#include "terminal.h"

#include "text.h"

#include <cstdio>

namespace ui {

Terminal::~Terminal() {
    shutdown();
}

bool Terminal::is_console() {
    DWORD im = 0;
    DWORD om = 0;
    const HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    const HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    return hin != INVALID_HANDLE_VALUE && hout != INVALID_HANDLE_VALUE &&
           GetConsoleMode(hin, &im) && GetConsoleMode(hout, &om);
}

bool Terminal::init(std::string & err) {
    if (ready_) {
        return true;
    }
    hin_ = GetStdHandle(STD_INPUT_HANDLE);
    hout_ = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hin_ == INVALID_HANDLE_VALUE || hout_ == INVALID_HANDLE_VALUE ||
        !GetConsoleMode(hin_, &in_mode_) || !GetConsoleMode(hout_, &out_mode_)) {
        err = "stdin/stdout is not a Windows console";
        return false;
    }
    in_mode_saved_ = true;
    out_mode_saved_ = true;

    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    DWORD om = out_mode_ | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    // the renderer wraps every line itself; auto-wrap would desynchronise the
    // cursor bookkeeping used to redraw the live tail in place
    om &= ~ENABLE_WRAP_AT_EOL_OUTPUT;
    if (!SetConsoleMode(hout_, om)) {
        err = "cannot enable virtual terminal output";
        return false;
    }

    DWORD im = in_mode_;
    im &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT | ENABLE_QUICK_EDIT_MODE);
    // Capture the wheel for the TUI transcript. Left-drag selection is still
    // available with Shift in Windows Terminal, and F2 /copy always works.
    im |= ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT | ENABLE_MOUSE_INPUT |
          ENABLE_VIRTUAL_TERMINAL_INPUT;
    if (!SetConsoleMode(hin_, im)) {
        err = "cannot switch the console to raw input";
        return false;
    }

    CONSOLE_CURSOR_INFO ci{};
    ci.dwSize = 25;
    ci.bVisible = FALSE;
    if (GetConsoleCursorInfo(hout_, &ci)) {
        ci.bVisible = FALSE;
        SetConsoleCursorInfo(hout_, &ci);
        cursor_hidden_ = true;
    }
    ready_ = true;
    // Use the conventional alternate screen for the TUI. The application owns
    // its scrolling viewport; dragging the host's native scrollbar must not
    // invalidate the cursor-up bookkeeping used by the in-place renderer.
    write("\x1b[?1049h\x1b[2J\x1b[H");
    // In the alternate screen Windows Terminal otherwise translates the wheel
    // into Up/Down arrow keys ("alternate scroll"). Ask for SGR mouse reports
    // instead so the wheel keeps driving the transcript viewport.
    write("\x1b[?1007l"); // no synthetic arrow keys for the wheel
    write("\x1b[?1002h\x1b[?1006h"); // button/drag/wheel reports, SGR encoding
    vt_mouse_ = true;
    write("\x1b[?2004h"); // ask supporting terminals to bracket pasted text
    flush();
    return true;
}

void Terminal::shutdown() {
    if (ready_) {
        write("\x1b[?2004l");
        if (vt_mouse_) {
            write("\x1b[?1006l\x1b[?1002l");
            write("\x1b[?1007h"); // restore alternate-scroll default
            vt_mouse_ = false;
        }
        write("\x1b[?1049l");
        flush();
    }
    if (cursor_hidden_) {
        CONSOLE_CURSOR_INFO ci{};
        ci.dwSize = 25;
        ci.bVisible = TRUE;
        SetConsoleCursorInfo(hout_, &ci);
        cursor_hidden_ = false;
    }
    if (in_mode_saved_) {
        SetConsoleMode(hin_, in_mode_);
        in_mode_saved_ = false;
    }
    if (out_mode_saved_) {
        SetConsoleMode(hout_, out_mode_);
        out_mode_saved_ = false;
    }
    ready_ = false;
}

Terminal::Size Terminal::size() const {
    Size s;
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (hout_ != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(hout_, &info)) {
        s.cols = info.srWindow.Right - info.srWindow.Left + 1;
        s.rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    }
    if (s.cols < 20) {
        s.cols = 20;
    }
    if (s.rows < 6) {
        s.rows = 6;
    }
    return s;
}

Terminal::Origin Terminal::origin() const {
    Origin o;
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (hout_ != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(hout_, &info)) {
        o.left = info.srWindow.Left;
        o.top = info.srWindow.Top;
    }
    return o;
}

void Terminal::write(const std::string & utf8) {
    if (utf8.empty()) {
        return;
    }
    if (!ready_) {
        fwrite(utf8.data(), 1, utf8.size(), stdout);
        fflush(stdout);
        return;
    }
    const std::wstring w = ui::utf8_to_wstring(utf8);
    if (w.empty()) {
        return;
    }
    size_t off = 0;
    while (off < w.size()) {
        const DWORD chunk = (DWORD) (w.size() - off > 16384 ? 16384 : w.size() - off);
        DWORD written = 0;
        if (!WriteConsoleW(hout_, w.data() + off, chunk, &written, nullptr) || written == 0) {
            // fall back to raw bytes so output is not silently lost
            fwrite(utf8.data(), 1, utf8.size(), stdout);
            fflush(stdout);
            return;
        }
        off += written;
    }
}

void Terminal::flush() {
    fflush(stdout);
}

} // namespace ui

#pragma once

#include "Base/Inc/NLBaseInc.h"

// NLSay only uses the console class for optional debug/print coloring. The
// embedded runtime routes output through its own event/UI system, so these
// helpers are intentionally no-ops.
class MSConsole {
public:
    enum class Color {
        Green, Red, White, Blue, Yellow, Purple, Cyan,
        BrightRed, BrightGreen, BrightBlue, BrightYellow,
        BrightWhite, BrightPurple, BrightCyan, Gray
    };

    static void SetColor(Color) {}
    static void Green() {}
    static void Red() {}
    static void White() {}
    static void Blue() {}
    static void Yellow() {}
    static void Purple() {}
    static void Cyan() {}
    static void BrightRed() {}
    static void BrightGreen() {}
    static void BrightBlue() {}
    static void BrightYellow() {}
    static void BrightWhite() {}
    static void BrightPurple() {}
    static void BrightCyan() {}
    static void Gray() {}
    static void EnableConsoleGBKCode() {}
    static void EnableConsoleUTF8Code(bool = true) {}
    static void DisableConsoleDragResize() {}
    static void start_console() {}
    static void close_console() {}
};

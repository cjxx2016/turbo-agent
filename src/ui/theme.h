#pragma once

// ANSI styling palette. Screens ask for a Style; the theme owns the escape
// sequences so colour support can be switched off in one place.

#include <string>

namespace ui {

enum class Style {
    Default,
    Bold,
    Dim,
    User,
    Assistant,
    Thinking,
    Tool,
    ToolArg,
    Success,
    Warning,
    Error,
    Code,
    Border,
    Title,
    Command,
    MenuSel,
    MenuDesc,
    Caret,
    Status,
    StatusBusy,
    StatusOk,
    StatusWarn,
    StatusErr,
    System,
    Accent,
    DiffAdd,
    DiffDel,
};

class Theme {
public:
    explicit Theme(bool color) : color_(color) {}

    bool color() const { return color_; }

    // ANSI prefix for a style; empty when colours are disabled
    std::string code(Style s) const;
    std::string reset() const { return color_ ? "\x1b[0m" : ""; }

    // convenience: style a UTF-8 string
    std::string paint(Style s, const std::string & utf8) const;

private:
    bool color_;
};

} // namespace ui

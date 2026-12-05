#include "theme.h"

namespace ui {

std::string Theme::code(Style s) const {
    if (!color_) {
        return {};
    }
    switch (s) {
    case Style::Default:    return "\x1b[38;2;229;229;229m";
    case Style::Bold:       return "\x1b[1m\x1b[38;2;235;235;235m";
    case Style::Dim:        return "\x1b[38;2;125;130;140m";
    case Style::User:       return "\x1b[1m\x1b[38;2;86;156;214m";
    case Style::Assistant:  return "\x1b[38;2;220;220;220m";
    case Style::Thinking:   return "\x1b[38;2;118;124;136m";
    case Style::Tool:       return "\x1b[1m\x1b[38;2;245;158;66m";
    case Style::ToolArg:    return "\x1b[38;2;140;140;148m";
    case Style::Success:    return "\x1b[38;2;152;195;121m";
    case Style::Warning:    return "\x1b[38;2;229;192;123m";
    case Style::Error:      return "\x1b[38;2;224;108;117m";
    case Style::Code:       return "\x1b[38;2;152;195;121m";
    case Style::Border:     return "\x1b[38;2;90;94;104m";
    case Style::Title:      return "\x1b[1m\x1b[38;2;235;235;235m";
    case Style::Command:    return "\x1b[38;2;198;160;246m";
    case Style::MenuSel:    return "\x1b[48;2;245;158;66m\x1b[38;2;25;25;25m\x1b[1m";
    case Style::MenuDesc:   return "\x1b[38;2;128;132;140m";
    case Style::Caret:      return "\x1b[7m";
    case Style::Status:     return "\x1b[38;2;128;132;140m";
    case Style::StatusBusy: return "\x1b[38;2;245;158;66m";
    case Style::StatusOk:   return "\x1b[38;2;152;195;121m";
    case Style::StatusWarn: return "\x1b[38;2;229;192;123m";
    case Style::StatusErr:  return "\x1b[38;2;224;108;117m";
    case Style::System:     return "\x1b[38;2;175;180;190m";
    case Style::Accent:     return "\x1b[38;2;198;120;221m";
    case Style::DiffAdd:    return "\x1b[48;2;22;58;35m\x1b[38;2;190;255;205m";
    case Style::DiffDel:    return "\x1b[48;2;70;24;30m\x1b[38;2;255;190;190m";
    }
    return {};
}

std::string Theme::paint(Style s, const std::string & utf8) const {
    const std::string c = code(s);
    if (c.empty()) {
        return utf8;
    }
    return c + utf8 + reset();
}

} // namespace ui

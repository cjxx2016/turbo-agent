#pragma once

// UTF-8 / console-cell helpers. All widths are terminal cells, not bytes or
// UTF-16 code units. CJK and emoji are treated as width 2.

#include <cstdint>
#include <string>
#include <vector>

namespace ui {

std::wstring utf8_to_wstring(const std::string & s);
std::string wstring_to_utf8(const std::wstring & s);

// terminal width of one Unicode code point (0 for combining, 2 for wide)
int codepoint_width(uint32_t cp);
int text_width(const std::wstring & s);

// remove control characters (except newline), expand tabs, normalise CRLF
std::wstring sanitize(const std::wstring & s);
std::string sanitize_utf8(const std::string & s);

// remove ANSI CSI/OSC escape sequences (e.g. coloured server logs)
std::string strip_ansi(const std::string & s);

// hard/word wrapping on display width; explicit '\n' starts a new line
std::vector<std::wstring> wrap_text(const std::wstring & s, int width);

std::wstring ellipsize(const std::wstring & s, int width);
std::wstring repeat_w(wchar_t c, int count);

// take up to `cells` display cells starting at display column `start`
std::wstring slice_cells(const std::wstring & s, int start, int cells);

// decode one UTF-16 unit/pair starting at index; advances index
uint32_t next_codepoint(const std::wstring & s, size_t & i);

} // namespace ui

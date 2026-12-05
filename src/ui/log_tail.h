#pragma once

#include <string>

namespace ui {

// Return the last `max_lines` lines of a UTF-8 text file. Missing or empty
// files produce a human-readable placeholder, never an exception.
std::string tail_file(const std::string & path, int max_lines);

} // namespace ui

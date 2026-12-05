#pragma once

// Small, dependency-free line diff used for the console edit preview.
// This is display-only: it never participates in tool execution.

#include <string>
#include <vector>

namespace diff {

enum class Kind {
    Context,
    Add,
    Del,
    Skip, // collapsed unchanged region
};

struct Line {
    Kind kind = Kind::Context;
    int old_no = 0; // 0 when the line is added
    int new_no = 0; // 0 when the line is deleted
    std::string text;
};

struct FileDiff {
    std::string path;
    std::vector<Line> lines;
    int added = 0;
    int removed = 0;
    bool truncated = false;
};

// before/after are UTF-8 file contents. At most max_lines preview lines are
// returned; added/removed always count the whole change.
FileDiff make(const std::string & path, const std::string & before,
              const std::string & after, int max_lines = 80);

} // namespace diff

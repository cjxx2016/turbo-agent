#include "diff.h"

#include <algorithm>
#include <cstdio>
#include <vector>

namespace diff {
namespace {

std::vector<std::string> split_lines(const std::string & text) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < text.size()) {
        size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            std::string line = text.substr(start);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (!line.empty()) {
                out.push_back(std::move(line));
            }
            break;
        }
        std::string line = text.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        out.push_back(std::move(line));
        start = nl + 1;
    }
    return out;
}

struct Op {
    Kind kind;
    std::string text;
};

std::string display_text(const std::string & s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '\t') {
            out += "    ";
        } else if (c < 0x20 || c == 0x7f) {
            out += ' '; // never let file content inject terminal control codes
        } else {
            out += (char) c;
        }
    }
    return out;
}

void append_op(std::vector<Op> & ops, Kind kind, const std::string & text) {
    ops.push_back({kind, display_text(text)});
}

} // namespace

FileDiff make(const std::string & path, const std::string & before,
              const std::string & after, int max_lines) {
    FileDiff result;
    result.path = path;
    max_lines = std::max(8, max_lines);

    const std::vector<std::string> a = split_lines(before);
    const std::vector<std::string> b = split_lines(after);
    size_t pre = 0;
    while (pre < a.size() && pre < b.size() && a[pre] == b[pre]) {
        ++pre;
    }
    size_t suf = 0;
    while (suf + pre < a.size() && suf + pre < b.size() &&
           a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) {
        ++suf;
    }

    std::vector<Op> ops;
    for (size_t i = 0; i < pre; ++i) {
        append_op(ops, Kind::Context, a[i]);
    }

    const size_t an = a.size() - pre - suf;
    const size_t bn = b.size() - pre - suf;
    const size_t cap = 4 * 1000 * 1000;
    if (an > 0 && bn > 0 && an * bn <= cap) {
        // LCS DP over the changed middle. This is deliberately capped: a
        // 2000x2000 middle is 16 MB and fast enough; larger rewrites use a
        // coarse delete-then-add block, which is what the model needs to see
        // anyway.
        const size_t w = bn + 1;
        std::vector<int> dp((an + 1) * (bn + 1), 0);
        for (size_t i = an; i-- > 0; ) {
            for (size_t j = bn; j-- > 0; ) {
                if (a[pre + i] == b[pre + j]) {
                    dp[i * w + j] = dp[(i + 1) * w + j + 1] + 1;
                } else {
                    dp[i * w + j] = std::max(dp[(i + 1) * w + j],
                                             dp[i * w + j + 1]);
                }
            }
        }
        size_t i = 0, j = 0;
        while (i < an || j < bn) {
            if (i < an && j < bn && a[pre + i] == b[pre + j]) {
                append_op(ops, Kind::Context, a[pre + i]);
                ++i;
                ++j;
            } else if (j >= bn || (i < an &&
                                   dp[(i + 1) * w + j] >= dp[i * w + j + 1])) {
                append_op(ops, Kind::Del, a[pre + i]);
                ++i;
            } else {
                append_op(ops, Kind::Add, b[pre + j]);
                ++j;
            }
        }
    } else {
        for (size_t i = 0; i < an; ++i) {
            append_op(ops, Kind::Del, a[pre + i]);
        }
        for (size_t j = 0; j < bn; ++j) {
            append_op(ops, Kind::Add, b[pre + j]);
        }
    }

    for (size_t i = a.size() - suf; i < a.size(); ++i) {
        append_op(ops, Kind::Context, a[i]);
    }

    int added = 0, removed = 0;
    for (const Op & op : ops) {
        if (op.kind == Kind::Add) {
            ++added;
        } else if (op.kind == Kind::Del) {
            ++removed;
        }
    }
    result.added = added;
    result.removed = removed;

    // Select changed lines plus three lines of context, collapsing gaps.
    std::vector<size_t> changed;
    for (size_t i = 0; i < ops.size(); ++i) {
        if (ops[i].kind != Kind::Context) {
            changed.push_back(i);
        }
    }
    if (changed.empty()) {
        return result;
    }
    std::vector<std::pair<size_t, size_t>> spans;
    for (size_t idx : changed) {
        const size_t lo = idx > 3 ? idx - 3 : 0;
        const size_t hi = std::min(ops.size(), idx + 4);
        if (!spans.empty() && lo <= spans.back().second) {
            spans.back().second = std::max(spans.back().second, hi);
        } else {
            spans.push_back({lo, hi});
        }
    }

    int old_no = 1;
    int new_no = 1;
    std::vector<Line> numbered;
    numbered.reserve(ops.size());
    for (const Op & op : ops) {
        Line line;
        line.kind = op.kind;
        line.text = op.text;
        if (op.kind == Kind::Context) {
            line.old_no = old_no++;
            line.new_no = new_no++;
        } else if (op.kind == Kind::Del) {
            line.old_no = old_no++;
        } else if (op.kind == Kind::Add) {
            line.new_no = new_no++;
        }
        numbered.push_back(std::move(line));
    }

    size_t last = 0;
    for (const auto & span : spans) {
        if (span.first > last) {
            Line skip;
            skip.kind = Kind::Skip;
            skip.text = "...";
            result.lines.push_back(std::move(skip));
        }
        for (size_t i = span.first; i < span.second && i < numbered.size(); ++i) {
            result.lines.push_back(numbered[i]);
        }
        last = span.second;
    }
    if ((int) result.lines.size() > max_lines) {
        result.lines.resize((size_t) max_lines);
        result.lines.back().kind = Kind::Skip;
        result.lines.back().text = "... (diff truncated)";
        result.truncated = true;
    }
    return result;
}

} // namespace diff

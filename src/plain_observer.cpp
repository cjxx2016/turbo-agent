#include "plain_observer.h"

#include <cstdlib>

namespace {

const char * C_RESET  = "\x1b[0m";
const char * C_CYAN   = "\x1b[36m";
const char * C_DIM    = "\x1b[2m";
const char * C_YELLOW = "\x1b[33m";

} // namespace

void PlainObserver::on_fast_reply_delta(const std::string & text) {
    if (text.empty()) {
        return;
    }
    if (!fast_active_) {
        fputs("\n\x1b[38;2;198;120;221m⚡ 快速回应:\x1b[0m ", stdout);
        fast_active_ = true;
        fast_text_.clear();
    }
    fputs(text.c_str(), stdout);
    fast_text_ += text;
    fflush(stdout);
}

void PlainObserver::on_fast_reply(const std::string & text) {
    if (text.empty()) {
        return;
    }
    if (fast_active_) {
        if (text.size() > fast_text_.size() &&
            text.compare(0, fast_text_.size(), fast_text_) == 0) {
            fputs(text.c_str() + fast_text_.size(), stdout);
        }
        fputs("\n", stdout);
        fast_active_ = false;
        fast_text_.clear();
        fflush(stdout);
        return;
    }
    fprintf(stdout, "\n\x1b[38;2;198;120;221m⚡ 快速回应:\x1b[0m %s\n", text.c_str());
    fflush(stdout);
}

void PlainObserver::on_reasoning_delta(const std::string & text) {
    if (text.empty()) {
        return;
    }
    if (fast_active_) {
        fputs("\n", stdout);
        fast_active_ = false;
        fast_text_.clear();
    }
    if (!in_reasoning_) {
        fputs(C_DIM, stdout);
        in_reasoning_ = true;
    }
    fputs(text.c_str(), stdout);
    fflush(stdout);
}

void PlainObserver::on_content_delta(const std::string & text) {
    if (text.empty()) {
        return;
    }
    if (fast_active_) {
        fputs("\n", stdout);
        fast_active_ = false;
        fast_text_.clear();
    }
    if (in_reasoning_) {
        fputs(C_RESET, stdout);
        in_reasoning_ = false;
    }
    fputs(text.c_str(), stdout);
    fflush(stdout);
}

void PlainObserver::on_chat_end(const std::string &, int, int) {
    if (in_reasoning_) {
        fputs(C_RESET, stdout);
        in_reasoning_ = false;
    }
}

void PlainObserver::on_tool_round_start() {
    fputs("\n", stdout);
    fflush(stdout);
}

void PlainObserver::on_tool_call(const std::string & name, const std::string & args_brief) {
    fprintf(stderr, "%s-> %s%s %s%s\n", C_CYAN, name.c_str(), C_RESET,
            C_DIM, args_brief.c_str(), C_RESET);
}

void PlainObserver::on_tool_result(const std::string &, size_t bytes, int64_t, bool) {
    fprintf(stderr, "%s   (%zu bytes)%s\n", C_DIM, bytes, C_RESET);
}

void PlainObserver::on_file_diff(const diff::FileDiff & d) {
    if (d.lines.empty()) {
        return;
    }
    const bool color = getenv("NO_COLOR") == nullptr;
    const char * add_color = "\x1b[48;2;22;58;35m\x1b[38;2;190;255;205m";
    const char * del_color = "\x1b[48;2;70;24;30m\x1b[38;2;255;190;190m";
    const char * dim_color = "\x1b[2m";
    const char * reset = "\x1b[0m";
    if (!color) {
        add_color = del_color = dim_color = reset = "";
    }
    fputs("\n", stdout);
    if (color) {
        fputs("\x1b[1m", stdout);
    }
    fprintf(stdout, "-- %s (+%d -%d)\n", d.path.c_str(), d.added, d.removed);
    if (color) {
        fputs(reset, stdout);
    }
    for (const auto & line : d.lines) {
        char nums[64];
        const char * color_code = dim_color;
        if (line.kind == diff::Kind::Add) {
            snprintf(nums, sizeof(nums), "%6s %6d + ", "", line.new_no);
            color_code = add_color;
        } else if (line.kind == diff::Kind::Del) {
            snprintf(nums, sizeof(nums), "%6d %6s - ", line.old_no, "");
            color_code = del_color;
        } else if (line.kind == diff::Kind::Skip) {
            snprintf(nums, sizeof(nums), "%6s %6s   ", "", "");
        } else {
            snprintf(nums, sizeof(nums), "%6d %6d   ", line.old_no, line.new_no);
        }
        fputs(color_code, stdout);
        fputs(nums, stdout);
        fputs(line.text.c_str(), stdout);
        fputs(reset, stdout);
        fputc('\n', stdout);
    }
    fflush(stdout);
}

void PlainObserver::on_notice(NoticeLevel level, const std::string & text) {
    const char * color = C_DIM;
    if (level == NoticeLevel::Warn) {
        color = C_YELLOW;
    } else if (level == NoticeLevel::Error) {
        color = "";
    }
    fprintf(stderr, "%s%s%s%s\n", color, text.c_str(), color[0] ? C_RESET : "", "");
}

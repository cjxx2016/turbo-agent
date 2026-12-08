#pragma once

// Shell-independent text view. It consumes only ViewModel snapshots; it has no
// dependency on Agent, HTTP, tools or the terminal. This is the first concrete
// "UI is just a consumer" view and is also useful for tests/headless runs.

#include "view_model.h"

#include <map>
#include <ostream>
#include <string>
#include <vector>

namespace presentation {

class PlainViewModelView {
public:
    explicit PlainViewModelView(std::ostream & out, bool show_state = false);

    // Apply a full snapshot and print only the delta since the last snapshot.
    void consume(const ViewModel & model);

private:
    struct LaneState {
        size_t messages = 0;
        size_t last_size = 0;
        std::string last_kind;
        size_t tools = 0;
        std::vector<bool> tools_done;
        size_t artifacts = 0;
        std::string state;
    };

    std::ostream & out_;
    bool show_state_ = false;
    bool line_start_ = true;
    bool live_preview_ = false;
    std::string preview_text_;
    std::map<std::string, LaneState> lanes_;
};

} // namespace presentation

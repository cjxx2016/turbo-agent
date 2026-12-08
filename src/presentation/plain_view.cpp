#include "plain_view.h"

#include <algorithm>

namespace presentation {

PlainViewModelView::PlainViewModelView(std::ostream & out, bool show_state)
    : out_(out), show_state_(show_state) {}

void PlainViewModelView::consume(const ViewModel & model) {
    // Stream the fast reply while its structured decision is still arriving.
    if (model.live_preview.size() > preview_text_.size() &&
        model.live_preview.compare(0, preview_text_.size(), preview_text_) == 0) {
        if (!live_preview_) {
            if (!line_start_) {
                out_ << "\n";
            }
            out_ << "⚡ 快速回应: ";
            live_preview_ = true;
        }
        out_ << model.live_preview.substr(preview_text_.size());
        preview_text_ = model.live_preview;
        line_start_ = preview_text_.empty() ? line_start_ : preview_text_.back() == '\n';
        out_.flush();
    } else if (model.live_preview.empty() && live_preview_) {
        // Keep preview_text_ for the final preview message in this snapshot;
        // it is used to print only the remaining suffix (or nothing).
    }

    for (const auto & lane : model.lanes) {
        LaneState & st = lanes_[lane.agent_id];
        if (st.state != lane.state && !lane.state.empty()) {
            st.state = lane.state;
            if (show_state_ && (lane.state == "completed" || lane.state == "failed" ||
                                lane.state == "cancelled")) {
                if (!line_start_) {
                    out_ << "\n";
                }
                out_ << "[" << lane.agent_id << " " << lane.state << "]\n";
                line_start_ = true;
            }
        }

        for (size_t i = st.messages; i < lane.messages.size(); ++i) {
            const MessageView & msg = lane.messages[i];
            if (msg.kind == "preview") {
                if (live_preview_) {
                    if (msg.text.size() > preview_text_.size() &&
                        msg.text.compare(0, preview_text_.size(), preview_text_) == 0) {
                        out_ << msg.text.substr(preview_text_.size());
                    }
                    out_ << "\n";
                    live_preview_ = false;
                    preview_text_.clear();
                    line_start_ = true;
                } else {
                    if (!line_start_) {
                        out_ << "\n";
                    }
                    out_ << "⚡ 快速回应: " << msg.text << "\n";
                    line_start_ = true;
                }
                st.last_size = msg.text.size();
                st.last_kind = msg.kind;
                continue;
            }
            if (msg.kind == "content" || msg.kind == "diagnostic") {
                out_ << msg.text;
                line_start_ = msg.text.empty() ? line_start_ : msg.text.back() == '\n';
                if (msg.kind != "content" && !msg.text.empty() &&
                    msg.text.back() != '\n') {
                    out_ << "\n";
                    line_start_ = true;
                }
            }
            st.last_size = msg.text.size();
            st.last_kind = msg.kind;
        }
        st.messages = lane.messages.size();
        if (!lane.messages.empty()) {
            const MessageView & last = lane.messages.back();
            if (last.kind == st.last_kind && last.kind != "preview" &&
                last.text.size() > st.last_size) {
                const std::string delta = last.text.substr(st.last_size);
                out_ << delta;
                line_start_ = delta.empty() ? line_start_ : delta.back() == '\n';
                st.last_size = last.text.size();
            }
        }

        if (st.tools_done.size() < lane.tools.size()) {
            st.tools_done.resize(lane.tools.size(), false);
        }
        for (size_t i = st.tools; i < lane.tools.size(); ++i) {
            const ToolView & tool = lane.tools[i];
            if (!line_start_) {
                out_ << "\n";
                line_start_ = true;
            }
            out_ << "-> " << tool.name;
            if (!tool.args_brief.empty()) {
                out_ << " " << tool.args_brief;
            }
            out_ << "\n";
        }
        st.tools = lane.tools.size();
        for (size_t i = 0; i < lane.tools.size(); ++i) {
            const ToolView & tool = lane.tools[i];
            if (tool.done && !st.tools_done[i]) {
                out_ << "   (" << tool.bytes << " bytes, " << tool.elapsed_ms
                     << " ms, " << (tool.ok ? "ok" : "failed") << ")\n";
                st.tools_done[i] = true;
            }
        }

        for (size_t i = st.artifacts; i < lane.artifacts.size(); ++i) {
            const ArtifactView & artifact = lane.artifacts[i];
            if (!line_start_) {
                out_ << "\n";
                line_start_ = true;
            }
            out_ << "[artifact] " << artifact.kind;
            if (!artifact.uri.empty()) {
                out_ << " " << artifact.uri;
            }
            out_ << "\n";
        }
        st.artifacts = lane.artifacts.size();
    }
    out_.flush();
}

} // namespace presentation

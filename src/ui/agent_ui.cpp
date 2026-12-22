#include "agent_ui.h"

#include "../repl.h"
#include "health.h"
#include "log_tail.h"
#include "text.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace ui {

namespace {

using Clock = std::chrono::steady_clock;

Clock::time_point now_tp() {
    return Clock::now();
}

double secs_since(Clock::time_point t) {
    if (t.time_since_epoch().count() == 0) {
        return 0.0;
    }
    return std::chrono::duration<double>(Clock::now() - t).count();
}

std::string fmt_seconds(double s) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%.1fs", s < 0 ? 0.0 : s);
    return buf;
}

std::string fmt_rate(double tps) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%.1f tok/s", tps);
    return buf;
}

std::string fmt_bytes(size_t n) {
    char buf[64];
    if (n < 1024) {
        snprintf(buf, sizeof(buf), "%zu B", n);
    } else if (n < 1024 * 1024) {
        snprintf(buf, sizeof(buf), "%.1f KB", n / 1024.0);
    } else {
        snprintf(buf, sizeof(buf), "%.1f MB", n / (1024.0 * 1024.0));
    }
    return buf;
}

std::string fmt_ms(int64_t ms) {
    char buf[64];
    if (ms < 1000) {
        snprintf(buf, sizeof(buf), "%lld ms", (long long) ms);
    } else {
        snprintf(buf, sizeof(buf), "%.1fs", ms / 1000.0);
    }
    return buf;
}

std::string trim_ascii(const std::string & s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

std::string history_encode(const std::wstring & text) {
    std::wstring out;
    for (const wchar_t ch : text) {
        if (ch == L'\\') out += L"\\\\";
        else if (ch == L'\n') out += L"\\n";
        else if (ch == L'\r') out += L"\\r";
        else out.push_back(ch);
    }
    return wstring_to_utf8(out);
}

std::wstring history_decode(const std::string & text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
            const char next = text[++i];
            if (next == 'n') out.push_back('\n');
            else if (next == 'r') out.push_back('\r');
            else if (next == '\\') out.push_back('\\');
            else {
                out.push_back('\\');
                out.push_back(next);
            }
        } else {
            out.push_back(text[i]);
        }
    }
    return utf8_to_wstring(out);
}

std::vector<std::string> split_lines(const std::string & s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t nl = s.find('\n', start);
        if (nl == std::string::npos) {
            nl = s.size();
        }
        out.push_back(s.substr(start, nl - start));
        if (nl == s.size()) {
            break;
        }
        start = nl + 1;
    }
    return out;
}

bool starts_with(const std::string & s, const std::string & prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

const char * health_label(int h) {
    switch (h) {
    case 1: return "down";
    case 2: return "loading";
    case 3: return "ready";
    default: return "unknown";
    }
}

const char * phase_name(StatusModel::Phase p) {
    switch (p) {
    case StatusModel::Phase::Waiting: return "waiting";
    case StatusModel::Phase::Thinking: return "thinking";
    case StatusModel::Phase::Answering: return "answering";
    case StatusModel::Phase::Tool: return "tool";
    case StatusModel::Phase::Error: return "error";
    default: return "idle";
    }
}

std::wstring utf8_w(const std::string & s) {
    return utf8_to_wstring(s);
}

std::string copy_text_to_clipboard(const std::string & text) {
    if (text.empty()) {
        return "transcript is empty";
    }
    const std::wstring w = utf8_w(text);
    if (w.empty()) {
        return "transcript is empty";
    }
    // Another process may own the clipboard briefly (browser, editor).
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (!OpenClipboard(nullptr)) {
            Sleep(20);
            continue;
        }
        EmptyClipboard();
        const SIZE_T bytes = (w.size() + 1) * sizeof(wchar_t);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (!mem) {
            CloseClipboard();
            return "clipboard allocation failed";
        }
        void * dst = GlobalLock(mem);
        if (!dst) {
            GlobalFree(mem);
            CloseClipboard();
            return "clipboard lock failed";
        }
        memcpy(dst, w.c_str(), bytes);
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) {
            GlobalFree(mem);
            CloseClipboard();
            return "SetClipboardData failed";
        }
        CloseClipboard();
        return "已复制 " + std::to_string(text.size()) + " 字符到剪贴板（F2 可再次复制）";
    }
    return "cannot open clipboard";
}

} // namespace

AgentUi::AgentUi(AgentUiOptions options) : opt_(std::move(options)) {}

AgentUi::~AgentUi() {
    stop();
}

bool AgentUi::start(std::string & err) {
    if (started_.load()) {
        return true;
    }
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event_) {
        err = "cannot create console stop event";
        return false;
    }
    if (!term_.init(err)) {
        term_.shutdown();
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
        return false;
    }
    screen_.attach(&term_, opt_.color);
    effort_ = opt_.initial_effort;
    power_ = opt_.initial_power;
    approval_ = opt_.initial_approval;
    health_ = opt_.initial_server_health;
    last_health_ = -1;

    phase_ = StatusModel::Phase::Idle;
    phase_started_ = now_tp();
    busy_ = false;
    screen_.clear_turn();
    load_history();
    sync_input();
    refresh_menu();
    screen_.set_status(build_status());
    update_snapshot();
    screen_.mark_dirty();

    running_ = true;
    started_ = true;
    refresh_transcript_cache();
    input_thread_ = std::thread(&AgentUi::input_loop, this);
    render_thread_ = std::thread(&AgentUi::render_loop, this);
    health_thread_ = std::thread(&AgentUi::health_loop, this);
    return true;
}

void AgentUi::stop() {
    if (!started_.exchange(false)) {
        term_.shutdown();
        if (stop_event_) {
            CloseHandle(stop_event_);
            stop_event_ = nullptr;
        }
        return;
    }
    wait_drained(600);
    running_ = false;
    if (stop_event_) {
        SetEvent(stop_event_);
    }
    q_cv_.notify_all();
    sub_cv_.notify_all();
    health_cv_.notify_all();
    approval_cv_.notify_all();

    if (input_thread_.joinable()) {
        input_thread_.join();
    }
    if (health_thread_.joinable()) {
        health_thread_.join();
    }
    if (render_thread_.joinable()) {
        render_thread_.join();
    }
    term_.shutdown();
    if (stop_event_) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

void AgentUi::request_exit() {
    exit_ = true;
    sub_cv_.notify_all();
}

bool AgentUi::read_line(std::string & line) {
    std::unique_lock<std::mutex> lock(sub_mu_);
    sub_cv_.wait(lock, [&] { return !submitted_.empty() || exit_.load(); });
    if (exit_.load()) {
        return false;
    }
    if (submitted_.empty()) {
        return false;
    }
    line = std::move(submitted_.front());
    submitted_.pop_front();
    queued_ -= 1;
    return true;
}

void AgentUi::echo_user(const std::string & text) {
    Event ev;
    ev.type = Event::Type::EchoUser;
    ev.a = text;
    post(std::move(ev));
}

bool AgentUi::enqueue_input(const std::string & text) {
    if (!running_.load()) return false;
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
        return false;
    }
    Event ev;
    ev.type = Event::Type::EchoUser;
    ev.a = text;
    post(std::move(ev));
    {
        std::lock_guard<std::mutex> lock(sub_mu_);
        submitted_.push_back(text);
    }
    queued_ += 1;
    sub_cv_.notify_all();
    return true;
}

void AgentUi::show_system(const std::string & text, bool error) {
    Event ev;
    ev.type = Event::Type::System;
    ev.a = text;
    ev.flag = error;
    post(std::move(ev));
}

void AgentUi::consume_view_model(const presentation::ViewModel & model) {
    Event ev;
    ev.type = Event::Type::ViewModel;
    ev.view_model = std::make_shared<presentation::ViewModel>(model);
    post(std::move(ev));
}

void AgentUi::set_effort(const std::string & level) {
    Event ev;
    ev.type = Event::Type::EffortChanged;
    ev.a = level;
    post(std::move(ev));
}

void AgentUi::set_power(const std::string & mode) {
    Event ev;
    ev.type = Event::Type::PowerChanged;
    ev.a = mode;
    post(std::move(ev));
}

void AgentUi::set_approval_mode(const std::string & mode) {
    Event ev;
    ev.type = Event::Type::ApprovalModeChanged;
    ev.a = mode;
    post(std::move(ev));
}

void AgentUi::set_context(int n_ctx) {
    Event ev;
    ev.type = Event::Type::ContextChanged;
    ev.n = n_ctx;
    post(std::move(ev));
}

void AgentUi::clear_transcript() {
    Event ev;
    ev.type = Event::Type::ClearTranscript;
    post(std::move(ev));
}

std::string AgentUi::copy_transcript() {
    std::lock_guard<std::mutex> req_lock(copy_req_mu_);
    {
        std::lock_guard<std::mutex> lock(copy_mu_);
        copy_ready_ = false;
        copy_text_.clear();
    }
    Event ev;
    ev.type = Event::Type::Copy;
    post(std::move(ev));
    std::unique_lock<std::mutex> lock(copy_mu_);
    copy_cv_.wait_for(lock, std::chrono::seconds(2), [&] { return copy_ready_; });
    if (!copy_ready_) {
        return "copy timeout";
    }
    const std::string text = copy_text_;
    copy_ready_ = false;
    return copy_text_to_clipboard(text);
}

std::string AgentUi::transcript_text() {
    if (!running_.load()) return {};
    std::lock_guard<std::mutex> lock(transcript_mu_);
    return transcript_cache_;
}

void AgentUi::refresh_transcript_cache() {
    const unsigned long long gen = transcript_generation_.load();
    std::string text = screen_.export_text();
    {
        std::lock_guard<std::mutex> lock(transcript_mu_);
        transcript_cache_ = std::move(text);
    }
    transcript_rendered_generation_ = gen;
}

void AgentUi::set_console_meta(const nlohmann::json & meta) {
    std::lock_guard<std::mutex> lock(meta_mu_);
    console_meta_ = meta.is_object() ? meta : nlohmann::json::object();
}

nlohmann::json AgentUi::console_meta() const {
    std::lock_guard<std::mutex> lock(meta_mu_);
    return console_meta_;
}

std::string AgentUi::server_log_tail(const std::string & arg) const {
    int n = 40;
    if (!arg.empty()) {
        n = atoi(arg.c_str());
        if (n <= 0) {
            n = 40;
        }
    }
    return tail_file(opt_.server_log, n);
}

std::string AgentUi::status_text() const {
    std::lock_guard<std::mutex> lock(snap_mu_);
    if (!snapshot_.empty()) {
        return snapshot_;
    }
    return "server: " + opt_.host + ":" + std::to_string(opt_.port) +
           "\nmodel: " + opt_.model + "\nserver log: " + opt_.server_log;
}

std::string AgentUi::toggle_thinking() {
    Event ev;
    ev.type = Event::Type::ToggleThinking;
    post(std::move(ev));
    return "思考视图已切换（Ctrl+O 可随时切换）";
}

void AgentUi::wait_drained(int timeout_ms) {
    std::unique_lock<std::mutex> lock(drain_mu_);
    drain_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                       [&] { return pending_events_.load() == 0; });
}

core::ApprovalDecision AgentUi::request_approval(const core::ApprovalRequest & req) {
    if (exit_.load() || !running_.load()) {
        return core::ApprovalDecision::Deny;
    }
    {
        std::lock_guard<std::mutex> lock(approval_mu_);
        approval_req_ = req;
        approval_decision_ = core::ApprovalDecision::Deny;
        approval_pending_ = true;
    }
    Event ev;
    ev.type = Event::Type::Approval;
    ev.a = req.summary;
    ev.b = req.reason;
    ev.n = (int) req.risk;
    post(std::move(ev));

    std::unique_lock<std::mutex> lock(approval_mu_);
    approval_cv_.wait(lock, [&] {
        return !approval_pending_ || !running_.load() || exit_.load();
    });
    if (approval_pending_ && (exit_.load() || !running_.load())) {
        approval_pending_ = false;
        return core::ApprovalDecision::Deny;
    }
    return approval_decision_;
}

void AgentUi::set_cancel_handler(std::function<void()> handler) {
    cancel_handler_ = std::move(handler);
}

void AgentUi::set_web_console_handler(std::function<std::string()> handler) {
    web_console_handler_ = std::move(handler);
}

void AgentUi::resolve_approval(core::ApprovalDecision decision) {
    std::string summary;
    {
        std::lock_guard<std::mutex> lock(approval_mu_);
        if (!approval_pending_) {
            return;
        }
        approval_pending_ = false;
        approval_decision_ = decision;
        summary = approval_req_.summary;
    }
    approval_cv_.notify_all();
    Event ev;
    ev.type = Event::Type::ApprovalDone;
    post(std::move(ev));

    // Make the chosen option explicit in the transcript; otherwise the user
    // can lose track of which key was actually applied to which request.
    std::string label;
    switch (decision) {
    case core::ApprovalDecision::AllowOnce:  label = "允许一次"; break;
    case core::ApprovalDecision::Always:     label = "本次会话始终允许"; break;
    case core::ApprovalDecision::AllowRound: label = "本轮全自动（本任务后续确认自动通过）"; break;
    default:                           label = "拒绝"; break;
    }
    std::string text = "[已选择] " + label;
    if (!summary.empty()) {
        text += " · " + summary;
    }
    show_system(text, decision == core::ApprovalDecision::Deny);
}

void AgentUi::post(Event ev) {
    // display events are best-effort: never let an allocation failure in the
    // UI propagate into the agent loop
    try {
        pending_events_ += 1;
        {
            std::lock_guard<std::mutex> lock(q_mu_);
            queue_.push_back(std::move(ev));
        }
        q_cv_.notify_one();
    } catch (...) {
        pending_events_ -= 1;
    }
}

void AgentUi::input_loop() {
    HANDLE input = term_.input();
    HANDLE handles[2] = {input, stop_event_};
    InputDecoder decoder(term_.vt_mouse());
    auto post_events = [](AgentUi * self, std::vector<KeyEvent> & events) {
        for (const auto & ev : events) {
            Event out;
            out.type = Event::Type::Key;
            out.key = ev;
            self->post(std::move(out));
        }
        events.clear();
    };
    while (running_.load()) {
        try {
            const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, 200);
            if (wait == WAIT_OBJECT_0 + 1) {
                break;
            }
            if (wait == WAIT_TIMEOUT) {
                std::vector<KeyEvent> events;
                decoder.flush(events);
                post_events(this, events);
                continue;
            }
            if (wait != WAIT_OBJECT_0) {
                continue;
            }
            INPUT_RECORD rec{};
            DWORD got = 0;
            if (!ReadConsoleInputW(input, &rec, 1, &got)) {
                Event ev;
                ev.type = Event::Type::Exit;
                post(std::move(ev));
                break;
            }
            if (got == 0) {
                continue;
            }
            std::vector<KeyEvent> events;
            decoder.feed(rec, events);
            post_events(this, events);
        } catch (...) {
            break;
        }
    }
}

void AgentUi::health_loop() {
    while (running_.load()) {
        try {
            const ServerHealth h = probe_server(opt_.host, opt_.port, 900);
            health_ = (int) h;
            // /slots is a reliable "is the model actually working" signal;
            // the log file can be silent for many seconds during prefill.
            server_busy_ = (h == ServerHealth::Ready) &&
                           probe_slot_busy(opt_.host, opt_.port, 900);
        } catch (...) {
            health_ = (int) ServerHealth::Unknown;
            server_busy_ = false;
        }
        std::unique_lock<std::mutex> lock(health_mu_);
        health_cv_.wait_for(lock, std::chrono::seconds(2),
                            [&] { return !running_.load(); });
    }
}

void AgentUi::render_loop() {
    while (running_.load()) {
        std::deque<Event> batch;
        {
            std::unique_lock<std::mutex> lock(q_mu_);
            q_cv_.wait_for(lock, std::chrono::milliseconds(50),
                           [&] { return !queue_.empty() || !running_.load(); });
            batch.swap(queue_);
        }
        for (const auto & ev : batch) {
            try {
                handle_event(ev);
            } catch (const std::exception & e) {
                screen_.commit_line(std::string("[ui] ") + e.what(), Style::Error);
            } catch (...) {
                screen_.commit_line("[ui] unknown render error", Style::Error);
            }
        }
        if (!batch.empty()) {
            pending_events_ -= (int) batch.size();
            drain_cv_.notify_all();
        }
        if (!running_.load()) {
            break;
        }
        try {
            tick();
            if (transcript_generation_.load() !=
                transcript_rendered_generation_) {
                refresh_transcript_cache();
            }
            screen_.redraw();
        } catch (const std::exception & e) {
            try {
                screen_.commit_line(std::string("[ui] render error: ") + e.what(),
                                    Style::Error);
            } catch (...) {
            }
        } catch (...) {
            try {
                screen_.commit_line("[ui] render error", Style::Error);
            } catch (...) {
            }
        }
    }
    try {
        screen_.finish();
    } catch (...) {
    }
    drain_cv_.notify_all();
}

void AgentUi::render_view_model(const presentation::ViewModel & model) {
    if (model.live_preview.size() > vm_live_preview_size_) {
        screen_.append_fast_reply(model.live_preview.substr(vm_live_preview_size_));
        vm_live_preview_size_ = model.live_preview.size();
    } else if (model.live_preview.empty()) {
        vm_live_preview_size_ = 0;
    } else if (model.live_preview.size() < vm_live_preview_size_) {
        vm_live_preview_size_ = model.live_preview.size();
    }

    for (const auto & lane : model.lanes) {
        LaneRenderState & st = vm_lanes_[lane.agent_id];
        const std::string & state = lane.state;

        if (state == "running" && (!st.started || st.ended)) {
            Event start;
            start.type = Event::Type::TaskStart;
            handle_event(start);
            st.started = true;
            st.ended = false;
            // Do not replay the existing transcript when a new task starts on
            // the same lane; only future messages belong to this turn.
            st.msg_index = lane.messages.size();
            st.msg_size = 0;
            st.msg_kind.clear();
            st.tool_index = lane.tools.size();
            st.tool_done.assign(lane.tools.size(), false);
            st.artifact_index = lane.artifacts.size();
        }

        if (st.started) {
            for (size_t i = st.msg_index; i < lane.messages.size(); ++i) {
                const presentation::MessageView & msg = lane.messages[i];
                if (msg.kind == "content") {
                    Event ev;
                    ev.type = Event::Type::Content;
                    ev.a = msg.text;
                    handle_event(ev);
                } else if (msg.kind == "reasoning") {
                    Event ev;
                    ev.type = Event::Type::Reasoning;
                    ev.a = msg.text;
                    handle_event(ev);
                } else if (msg.kind == "preview") {
                    Event ev;
                    ev.type = Event::Type::FastReply;
                    ev.a = msg.text;
                    handle_event(ev);
                    vm_live_preview_size_ = 0;
                } else if (msg.kind == "diagnostic") {
                    Event ev;
                    ev.type = Event::Type::Notice;
                    ev.level = msg.text.rfind("[error]", 0) == 0
                        ? NoticeLevel::Error
                        : (msg.text.rfind("[warn]", 0) == 0 ? NoticeLevel::Warn
                                                            : NoticeLevel::Info);
                    ev.a = msg.text;
                    handle_event(ev);
                }
                st.msg_index = i + 1;
                st.msg_size = msg.text.size();
                st.msg_kind = msg.kind;
            }
            // Streamed messages grow in place. Emit only the new suffix.
            if (st.msg_index > 0 && st.msg_index <= lane.messages.size()) {
                const presentation::MessageView & last = lane.messages[st.msg_index - 1];
                if (last.kind == st.msg_kind && last.text.size() > st.msg_size) {
                    Event ev;
                    ev.type = last.kind == "reasoning" ? Event::Type::Reasoning
                                                       : Event::Type::Content;
                    ev.a = last.text.substr(st.msg_size);
                    handle_event(ev);
                    st.msg_size = last.text.size();
                }
            }

            if (st.tool_done.size() < lane.tools.size()) {
                st.tool_done.resize(lane.tools.size(), false);
            }
            for (size_t i = st.tool_index; i < lane.tools.size(); ++i) {
                const presentation::ToolView & tool = lane.tools[i];
                Event call;
                call.type = Event::Type::ToolCall;
                call.a = tool.name;
                call.b = tool.args_brief;
                handle_event(call);
            }
            st.tool_index = lane.tools.size();
            for (size_t i = 0; i < lane.tools.size(); ++i) {
                const presentation::ToolView & tool = lane.tools[i];
                if (tool.done && !st.tool_done[i]) {
                    Event result;
                    result.type = Event::Type::ToolResult;
                    result.a = tool.name;
                    result.t = (int64_t) tool.bytes;
                    result.n = (int) tool.elapsed_ms;
                    result.flag = tool.ok;
                    handle_event(result);
                    st.tool_done[i] = true;
                }
            }

            for (size_t i = st.artifact_index; i < lane.artifacts.size(); ++i) {
                const presentation::ArtifactView & artifact = lane.artifacts[i];
                if (artifact.kind == "todos") {
                    const auto it = artifact.meta.find("rendered");
                    if (it != artifact.meta.end() && it->is_string()) {
                        Event ev;
                        ev.type = Event::Type::Todos;
                        ev.a = it->get<std::string>();
                        handle_event(ev);
                    }
                } else if (artifact.kind == "diff") {
                    Event ev;
                    ev.type = Event::Type::FileDiff;
                    auto d = std::make_shared<diff::FileDiff>();
                    d->path = artifact.uri;
                    if (artifact.meta.contains("added") &&
                        artifact.meta["added"].is_number()) {
                        d->added = (int) artifact.meta["added"].get<double>();
                    }
                    if (artifact.meta.contains("removed") &&
                        artifact.meta["removed"].is_number()) {
                        d->removed = (int) artifact.meta["removed"].get<double>();
                    }
                    if (artifact.meta.contains("truncated") &&
                        artifact.meta["truncated"].is_boolean()) {
                        d->truncated = artifact.meta["truncated"].get<bool>();
                    }
                    if (artifact.meta.contains("lines") &&
                        artifact.meta["lines"].is_array()) {
                        for (const auto & l : artifact.meta["lines"]) {
                            if (!l.is_object()) continue;
                            diff::Line line;
                            line.kind = (diff::Kind) l.value("kind", 0);
                            line.old_no = l.value("old_no", 0);
                            line.new_no = l.value("new_no", 0);
                            line.text = l.value("text", "");
                            d->lines.push_back(std::move(line));
                        }
                    }
                    ev.diff = d;
                    handle_event(ev);
                }
            }
            st.artifact_index = lane.artifacts.size();
        }

        if ((state == "completed" || state == "failed" || state == "cancelled") &&
            st.started && !st.ended) {
            Event end;
            end.type = Event::Type::TaskEnd;
            handle_event(end);
            st.ended = true;
            st.started = false;
        }
    }
}

void AgentUi::handle_event(const Event & ev) {
    transcript_generation_.fetch_add(1);
    switch (ev.type) {
    case Event::Type::ViewModel:
        if (ev.view_model) {
            render_view_model(*ev.view_model);
        }
        break;
    case Event::Type::TaskStart: {
        busy_ = true;
        task_started_ = now_tp();
        phase_ = StatusModel::Phase::Waiting;
        phase_started_ = now_tp();
        iteration_ = 0;
        tool_count_ = 0;
        last_prompt_ = 0;
        last_completion_ = 0;
        last_tps_ = 0.0;
        total_completion_ = 0;
        total_gen_seconds_ = 0.0;
        first_token_seen_ = false;
        hint_waiting_shown_ = false;
        task_had_error_ = false;
        task_cancelled_ = false;
        tool_name_.clear();
        screen_.clear_turn();
        screen_.set_status(build_status());
        break;
    }
    case Event::Type::FastReplyDelta:
        if (!ev.a.empty()) {
            screen_.append_fast_reply(ev.a);
        }
        break;
    case Event::Type::FastReply:
        if (!ev.a.empty()) {
            screen_.finish_fast_reply(ev.a);
        }
        break;
    case Event::Type::TaskEnd: {
        if (screen_.thinking_active()) {
            screen_.finalize_thinking(secs_since(thinking_started_));
        }
        screen_.commit_partial();
        const double secs = secs_since(task_started_);
        busy_ = false;
        phase_ = StatusModel::Phase::Idle;
        std::string summary = task_cancelled_
            ? "■ 任务已取消"
            : (task_had_error_ ? "✗ 任务结束" : "✓ 任务完成");
        summary += " · " + fmt_seconds(secs);
        if (tool_count_ > 0) {
            summary += " · " + std::to_string(tool_count_) + " 次工具调用";
        }
        if (total_completion_ > 0) {
            summary += " · " + std::to_string(total_completion_) + " tok";
        }
        if (total_gen_seconds_ > 0.2) {
            summary += " · " + fmt_rate(total_completion_ / total_gen_seconds_);
        }
        const Style summary_style = task_had_error_
            ? Style::Error
            : (task_cancelled_ ? Style::Warning : Style::Success);
        screen_.commit_line(summary, summary_style);
        screen_.commit_line("", Style::Default);
        screen_.set_status(build_status());
        update_snapshot();
        break;
    }
    case Event::Type::ChatStart:
        iteration_ = ev.n + 1;
        phase_ = StatusModel::Phase::Waiting;
        phase_started_ = now_tp();
        first_token_seen_ = false;
        hint_waiting_shown_ = false;
        last_completion_ = 0;
        screen_.commit_partial();
        break;
    case Event::Type::FirstToken:
        if (!first_token_seen_) {
            first_token_seen_ = true;
            first_token_at_ = now_tp();
        }
        break;
    case Event::Type::Reasoning:
        if (ev.a.empty()) {
            break;
        }
        if (!screen_.thinking_active()) {
            thinking_started_ = now_tp();
            phase_ = StatusModel::Phase::Thinking;
            phase_started_ = now_tp();
        }
        screen_.append_reasoning(ev.a);
        break;
    case Event::Type::Content:
        if (ev.a.empty()) {
            break;
        }
        if (!first_token_seen_) {
            first_token_seen_ = true;
            first_token_at_ = now_tp();
        }
        if (screen_.thinking_active()) {
            screen_.finalize_thinking(secs_since(thinking_started_));
        }
        if (phase_ != StatusModel::Phase::Answering) {
            phase_ = StatusModel::Phase::Answering;
            phase_started_ = now_tp();
        }
        screen_.append_content(ev.a);
        break;
    case Event::Type::ChatEnd: {
        if (screen_.thinking_active()) {
            screen_.finalize_thinking(secs_since(thinking_started_));
        }
        screen_.commit_partial();
        last_prompt_ = ev.n;
        if (ev.m > 0) {
            last_completion_ = ev.m;
            total_completion_ += ev.m;
            if (first_token_seen_) {
                const double stream_secs = secs_since(first_token_at_);
                if (stream_secs > 0.05) {
                    last_tps_ = ev.m / stream_secs;
                    total_gen_seconds_ += stream_secs;
                }
            }
        }
        phase_ = StatusModel::Phase::Waiting;
        phase_started_ = now_tp();
        break;
    }
    case Event::Type::ToolCall: {
        screen_.commit_partial();
        if (screen_.thinking_active()) {
            screen_.finalize_thinking(secs_since(thinking_started_));
        }
        if (!screen_.last_line_blank()) {
            screen_.commit_line("", Style::Default);
        }
        ++tool_count_;
        tool_name_ = ev.a;
        phase_ = StatusModel::Phase::Tool;
        phase_started_ = now_tp();
        screen_.commit_line("  ● " + ev.a, Style::Tool);
        if (!ev.b.empty()) {
            const int width = std::max(10, screen_.columns() - 6);
            screen_.commit_line("    " + wstring_to_utf8(ellipsize(utf8_w(ev.b), width)),
                                Style::ToolArg);
        }
        break;
    }
    case Event::Type::ToolResult: {
        // Successful tool results are folded into the task-end summary. Only
        // failures get a line of their own, with the bytes/elapsed details.
        if (!ev.flag) {
            const std::string line = "    ↳ " + ev.a + " 失败 · " +
                fmt_bytes((size_t) ev.t) + " · " + fmt_ms(ev.n);
            screen_.commit_line(line, Style::Error);
        }
        phase_ = StatusModel::Phase::Waiting;
        phase_started_ = now_tp();
        tool_name_.clear();
        break;
    }
    case Event::Type::FileDiff:
        if (ev.diff) {
            if (!screen_.last_line_blank()) {
                screen_.commit_line("", Style::Default);
            }
            screen_.commit_diff(*ev.diff);
        }
        break;
    case Event::Type::Notice: {
        std::string text = ev.a;
        while (!text.empty() && text[0] == '\n') {
            text.erase(0, 1);
        }
        if (text.empty()) {
            break;
        }
        Style style = Style::Dim;
        if (ev.level == NoticeLevel::Warn) {
            style = Style::Warning;
        } else if (ev.level == NoticeLevel::Error) {
            style = Style::Error;
            task_had_error_ = true;
        }
        screen_.commit_text(text, style);
        break;
    }
    case Event::Type::Todos: {
        for (const auto & line : split_lines(ev.a)) {
            if (line.empty()) {
                continue;
            }
            const Style style = starts_with(trim_ascii(line), "[x]") ? Style::Success : Style::Dim;
            screen_.commit_line("  " + line, style);
        }
        break;
    }
    case Event::Type::System:
        screen_.show_system(ev.a, ev.flag);
        break;
    case Event::Type::EchoUser:
        echo_user_impl(ev.a);
        break;
    case Event::Type::ToggleThinking:
        toggle_thinking_impl();
        break;
    case Event::Type::PowerChanged:
        power_ = ev.a;
        refresh_menu();
        screen_.set_status(build_status());
        update_snapshot();
        break;
    case Event::Type::ApprovalModeChanged:
        approval_ = ev.a;
        refresh_menu();
        break;
    case Event::Type::ContextChanged:
        opt_.n_ctx = ev.n;
        screen_.set_status(build_status());
        update_snapshot();
        break;
    case Event::Type::ClearTranscript:
        screen_.clear_transcript();
        update_snapshot();
        break;
    case Event::Type::Copy: {
        std::string text = screen_.export_text();
        {
            std::lock_guard<std::mutex> lock(copy_mu_);
            copy_text_ = std::move(text);
            copy_ready_ = true;
        }
        copy_cv_.notify_all();
        break;
    }
    case Event::Type::Approval:
        screen_.set_approval({true, ev.n, ev.a, ev.b});
        break;
    case Event::Type::ApprovalDone:
        screen_.clear_approval();
        break;
    case Event::Type::Key:
        handle_key(ev.key);
        break;
    case Event::Type::Exit:
        exit_ = true;
        sub_cv_.notify_all();
        break;
    case Event::Type::Flush:
        break;
    }
}

void AgentUi::handle_key(const KeyEvent & key) {
    // Ctrl+G is always available: even while an approval modal is waiting
    // for input, the user can open the blueprint/console web page.
    if (key.key == Key::CtrlG) {
        screen_.commit_line(
            web_console_handler_ ? web_console_handler_()
                                 : std::string("网页控制台不可用"),
            Style::System);
        return;
    }
    {
        bool pending = false;
        {
            std::lock_guard<std::mutex> lock(approval_mu_);
            pending = approval_pending_;
        }
        if (pending) {
            if (key.key == Key::Char &&
                (key.ch == L'y' || key.ch == L'Y')) {
                resolve_approval(core::ApprovalDecision::AllowOnce);
            } else if (key.key == Key::Char &&
                       (key.ch == L'a' || key.ch == L'A')) {
                resolve_approval(core::ApprovalDecision::Always);
            } else if (key.key == Key::Char &&
                       (key.ch == L'r' || key.ch == L'R')) {
                resolve_approval(core::ApprovalDecision::AllowRound);
            } else if (key.key == Key::Char &&
                       (key.ch == L'n' || key.ch == L'N')) {
                resolve_approval(core::ApprovalDecision::Deny);
            } else if (key.key == Key::Esc || key.key == Key::CtrlC) {
                resolve_approval(core::ApprovalDecision::Deny);
            }
            return; // approval modal owns the keyboard
        }
    }
    if (key.key == Key::MouseDown || key.key == Key::MouseMove ||
        key.key == Key::MouseUp) {
        handle_mouse(key);
        return;
    }
    if (key.key != Key::PageUp && key.key != Key::PageDown &&
        key.key != Key::WheelUp && key.key != Key::WheelDown &&
        key.key != Key::CtrlL) {
        screen_.scroll_to_bottom();
    }
    switch (key.key) {
    case Key::Char:
        editor_.insert(key.ch);
        after_edit();
        break;
    case Key::Enter:
        submit();
        break;
    case Key::Newline:
        editor_.insert(L'\n');
        after_edit();
        break;
    case Key::Paste:
        editor_.insert_text(key.text);
        after_edit();
        break;
    case Key::Backspace:
        editor_.backspace();
        after_edit();
        break;
    case Key::Delete:
        editor_.delete_forward();
        after_edit();
        break;
    case Key::Left:
        if (menu_.visible && menu_.horizontal && !menu_.labels.empty()) {
            menu_.selected = std::max(0, menu_.selected - 1);
            screen_.set_menu(menu_);
        } else {
            editor_.move_left();
            sync_input();
        }
        break;
    case Key::Right:
        if (menu_.visible && menu_.horizontal && !menu_.labels.empty()) {
            menu_.selected = std::min((int) menu_.labels.size() - 1, menu_.selected + 1);
            screen_.set_menu(menu_);
        } else {
            editor_.move_right();
            sync_input();
        }
        break;
    case Key::Home:
        editor_.move_home();
        sync_input();
        break;
    case Key::End:
        editor_.move_end();
        sync_input();
        break;
    case Key::CtrlA:
        editor_.move_home();
        sync_input();
        break;
    case Key::CtrlE:
        editor_.move_end();
        sync_input();
        break;
    case Key::CtrlU:
        editor_.kill_to_start();
        after_edit();
        break;
    case Key::CtrlK:
        editor_.kill_to_end();
        after_edit();
        break;
    case Key::CtrlW:
        editor_.delete_word_back();
        after_edit();
        break;
    case Key::Up:
        if (menu_.visible && !menu_.labels.empty()) {
            menu_.selected = std::max(0, menu_.selected - 1);
            screen_.set_menu(menu_);
        } else if (editor_.move_up()) {
            sync_input();
        } else if (editor_.history_prev()) {
            on_text_changed();
        }
        break;
    case Key::Down:
        if (menu_.visible && !menu_.labels.empty()) {
            menu_.selected = std::min((int) menu_.labels.size() - 1, menu_.selected + 1);
            screen_.set_menu(menu_);
        } else if (editor_.move_down()) {
            sync_input();
        } else if (editor_.history_next()) {
            on_text_changed();
        }
        break;
    case Key::Tab:
        if (menu_.visible && !menu_.labels.empty()) {
            const std::string u8 = wstring_to_utf8(editor_.text());
            const bool effort_ctx = (u8 == "/effort" || u8.rfind("/effort ", 0) == 0);
            const bool power_ctx = (u8 == "/power" || u8.rfind("/power ", 0) == 0);
            const bool approval_ctx = (u8 == "/approval" || u8.rfind("/approval ", 0) == 0);
            if (effort_ctx) {
                editor_.set_text(utf8_w("/effort " + menu_.labels[(size_t) menu_.selected]));
                menu_suppressed_ = false;
            } else if (power_ctx) {
                editor_.set_text(utf8_w("/power " + menu_.labels[(size_t) menu_.selected]));
                menu_suppressed_ = false;
            } else if (approval_ctx) {
                editor_.set_text(utf8_w("/approval " + menu_.labels[(size_t) menu_.selected]));
                menu_suppressed_ = false;
            } else {
                const std::string sel = menu_.labels[(size_t) menu_.selected];
                editor_.set_text(utf8_w(sel) + L" ");
                menu_suppressed_ = sel != "/effort";
            }
            sync_input();
            refresh_menu();
        } else {
            editor_.insert_text(L"    ");
            after_edit();
        }
        break;
    case Key::Esc:
        if (busy_ && cancel_handler_) {
            task_cancelled_ = true;
            cancel_handler_();
            screen_.commit_line("已请求打断当前任务（Esc）；正在停止模型响应和工具进程。",
                                Style::Warning);
        } else if (menu_.visible) {
            menu_.visible = false;
            menu_suppressed_ = true;
            screen_.set_menu(menu_);
        } else if (!editor_.empty()) {
            editor_.clear();
            after_edit();
        }
        break;
    case Key::CtrlL:
        screen_.resize();
        sync_input();
        break;
    case Key::CtrlO:
        toggle_thinking_impl();
        break;
    case Key::CtrlY: {
        const std::string msg = copy_text_to_clipboard(screen_.export_text());
        screen_.commit_line(msg, Style::System);
        break;
    }
    case Key::CtrlC: {
        if (!editor_.empty()) {
            editor_.clear();
            ctrl_c_pending_ = false;
            after_edit();
            break;
        }
        const auto t = now_tp();
        if (ctrl_c_pending_ &&
            std::chrono::duration<double>(t - last_ctrl_c_).count() < 1.5) {
            if (busy_) {
                // a task is running and the main thread cannot be interrupted
                // through the REPL; restore the console and terminate
                screen_.finish();
                term_.shutdown();
                ExitProcess(130);
            }
            request_exit();
            break;
        }
        ctrl_c_pending_ = true;
        last_ctrl_c_ = t;
        if (busy_ && cancel_handler_) {
            task_cancelled_ = true;
            cancel_handler_();
            screen_.commit_line("已请求取消当前任务；再按一次 Ctrl+C 强制退出", Style::Warning);
        } else {
            screen_.commit_line(busy_
                ? "再按一次 Ctrl+C 强制退出（当前任务将被中断）"
                : "再按一次 Ctrl+C 退出", Style::Warning);
        }
        break;
    }
    case Key::CtrlD:
        if (editor_.empty()) {
            request_exit();
        } else {
            editor_.delete_forward();
            after_edit();
        }
        break;
    case Key::PageUp:
        screen_.scroll_by(std::max(1, screen_.rows() - 6));
        break;
    case Key::PageDown:
        screen_.scroll_by(-std::max(1, screen_.rows() - 6));
        break;
    case Key::WheelUp:
        screen_.scroll_by(3 * std::max(1, key.wheel));
        break;
    case Key::WheelDown:
        screen_.scroll_by(-3 * std::max(1, -key.wheel));
        break;
    case Key::F2: {
        const std::string msg = copy_text_to_clipboard(screen_.export_text());
        screen_.commit_line(msg, Style::System);
        break;
    }
    case Key::Resize:
        screen_.resize();
        sync_input();
        break;
    default:
        break;
    }
}

void AgentUi::handle_mouse(const KeyEvent & key) {
    if (key.key == Key::MouseDown) {
        scrollbar_drag_ = key.mouse_button == 0 &&
                          screen_.scrollbar_hit(key.mouse_x, key.mouse_y);
        if (scrollbar_drag_) {
            screen_.scrollbar_drag_to(key.mouse_y);
        }
    } else if (key.key == Key::MouseMove) {
        if (scrollbar_drag_) {
            screen_.scrollbar_drag_to(key.mouse_y);
        }
    } else if (key.key == Key::MouseUp) {
        scrollbar_drag_ = false;
    }
}

void AgentUi::submit() {
    const std::wstring text = editor_.text();
    if (text.find_first_not_of(L" \t\n") == std::wstring::npos) {
        return;
    }
    std::string u8 = wstring_to_utf8(text);

    if (menu_.visible && !menu_.labels.empty()) {
        const bool effort_ctx = (u8 == "/effort" || u8.rfind("/effort ", 0) == 0);
        const bool power_ctx = (u8 == "/power" || u8.rfind("/power ", 0) == 0);
        const bool approval_ctx = (u8 == "/approval" || u8.rfind("/approval ", 0) == 0);
        if (effort_ctx) {
            u8 = "/effort " + menu_.labels[(size_t) menu_.selected];
        } else if (power_ctx) {
            u8 = "/power " + menu_.labels[(size_t) menu_.selected];
        } else if (approval_ctx) {
            u8 = "/approval " + menu_.labels[(size_t) menu_.selected];
        } else {
            const std::string name = menu_.labels[(size_t) menu_.selected];
            const std::string typed = trim_ascii(u8);
            if (typed.find_first_of(" \t\n") == std::string::npos && typed != name) {
                // Enter on a partial command selects the highlighted command.
                // For commands with interactive choices, expand it and keep
                // those choices on screen; the next Enter applies the value.
                if (name == "/power" || name == "/effort" || name == "/approval") {
                    editor_.set_text(utf8_w(name));
                    sync_input();
                    menu_suppressed_ = false;
                    refresh_menu();
                    return;
                }
                u8 = name; // Enter on a partial command runs the selected one
            }
        }
    }

    echo_user_impl(u8);
    editor_.add_history(text);
    save_history();
    editor_.clear();
    menu_ = MenuModel{};
    menu_suppressed_ = false;
    screen_.set_menu(menu_);
    sync_input();
    ctrl_c_pending_ = false;

    {
        std::lock_guard<std::mutex> lock(sub_mu_);
        submitted_.push_back(u8);
    }
    queued_ += 1;
    sub_cv_.notify_all();
}

void AgentUi::toggle_thinking_impl() {
    if (screen_.thinking_active()) {
        screen_.set_thinking_expanded(!screen_.thinking_expanded());
        return;
    }
    if (screen_.has_last_reasoning()) {
        screen_.expand_last_reasoning();
        return;
    }
    screen_.commit_line("没有可展开的思考内容", Style::Dim);
}

void AgentUi::refresh_menu() {
    MenuModel m;
    const std::string u8 = wstring_to_utf8(editor_.text());

    // /power: horizontal server mode chips
    if (!menu_suppressed_ && (u8 == "/power" || u8.rfind("/power ", 0) == 0)) {
        static const struct {
            const char * id;
            const char * label;
            const char * desc;
        } modes[] = {
            {"fast",    "低占用", "单槽 64K，关闭 vision；重启服务器"},
            {"daily",   "日常",   "单槽 128K + vision；重启服务器"},
            {"redblue", "双路",   "双槽 128K + vision；重启服务器"},
            {"duel",    "3槽迭代", "助理+3开发者竞争迭代；使用已连接服务与配置槽位（需 >3 槽），无需重启本地服务"},
        };
        const std::string rest = u8.size() > 6 ? trim_ascii(u8.substr(6)) : std::string();
        int selected = 0;
        for (const auto & md : modes) {
            const std::string id = md.id;
            const std::string label = md.label;
            if (!rest.empty() && id.rfind(rest, 0) != 0 && label.rfind(rest, 0) != 0) {
                continue;
            }
            if (rest.empty() && id == power_) {
                selected = (int) m.labels.size();
            }
            m.labels.push_back(label);
            m.descriptions.push_back(md.desc);
        }
        if (!m.labels.empty()) {
            m.visible = true;
            m.horizontal = true;
            m.selected = std::min(std::max(0, selected), (int) m.labels.size() - 1);
        }
        menu_ = std::move(m);
        screen_.set_menu(menu_);
        return;
    }

    // /approval: horizontal safety-mode chips (auto/ask/yolo)
    if (!menu_suppressed_ && (u8 == "/approval" || u8.rfind("/approval ", 0) == 0)) {
        static const struct {
            const char * id;
            const char * desc;
        } modes[] = {
            {"auto", "静态策略：敏感操作确认，严重风险拒绝"},
            {"ask",  "所有文件写入和命令都确认"},
            {"yolo", "不确认，含严重风险操作；仅记录日志"},
        };
        const std::string rest = u8.size() > 9 ? trim_ascii(u8.substr(9)) : std::string();
        int selected = 0;
        for (const auto & md : modes) {
            const std::string id = md.id;
            if (!rest.empty() && id.rfind(rest, 0) != 0) {
                continue;
            }
            if (rest.empty() && id == approval_) {
                selected = (int) m.labels.size();
            }
            m.labels.push_back(id);
            m.descriptions.push_back(md.desc);
        }
        if (!m.labels.empty()) {
            m.visible = true;
            m.horizontal = true;
            m.selected = std::min(std::max(0, selected), (int) m.labels.size() - 1);
        }
        menu_ = std::move(m);
        screen_.set_menu(menu_);
        return;
    }

    // /effort: horizontal value chips (off/low/high/xhigh)
    if (!menu_suppressed_ && (u8 == "/effort" || u8.rfind("/effort ", 0) == 0)) {
        static const struct {
            const char * name;
            const char * desc;
        } levels[] = {
            {"off",   "关闭思考，速度最快"},
            {"low",   "轻量思考，速度较快"},
            {"high",  "默认，充分思考"},
            {"xhigh", "最多思考，速度最慢"},
        };
        const std::string rest = u8.size() > 7 ? trim_ascii(u8.substr(7)) : std::string();
        int selected = 0;
        for (const auto & lv : levels) {
            const std::string name = lv.name;
            if (!rest.empty() && name.rfind(rest, 0) != 0) {
                continue;
            }
            if (rest.empty() && name == effort_) {
                selected = (int) m.labels.size();
            }
            m.labels.push_back(name);
            m.descriptions.push_back(lv.desc);
        }
        if (!m.labels.empty()) {
            m.visible = true;
            m.horizontal = true;
            m.selected = std::min(std::max(0, selected), (int) m.labels.size() - 1);
        }
        menu_ = std::move(m);
        screen_.set_menu(menu_);
        return;
    }

    // /command: horizontal command chips, selected description below
    const bool is_command = !u8.empty() && u8[0] == '/' &&
                            u8.find_first_of(" \t\n") == std::string::npos;
    if (is_command && !menu_suppressed_) {
        for (const auto & c : repl_commands()) {
            if (c.name.rfind(u8, 0) == 0) {
                m.labels.push_back(c.name);
                m.descriptions.push_back(c.args.empty() ? c.desc : c.args + " — " + c.desc);
            }
        }
    }
    if (!m.labels.empty()) {
        m.visible = true;
        m.horizontal = false; // slash commands stay a vertical list
        m.selected = std::min(std::max(0, menu_.selected), (int) m.labels.size() - 1);
    }
    menu_ = std::move(m);
    screen_.set_menu(menu_);
}

void AgentUi::sync_input() {
    InputModel m;
    const std::wstring text = editor_.text();
    size_t start = 0;
    while (true) {
        const size_t nl = text.find(L'\n', start);
        if (nl == std::wstring::npos) {
            m.lines.push_back(text.substr(start));
            break;
        }
        m.lines.push_back(text.substr(start, nl - start));
        start = nl + 1;
    }
    if (m.lines.empty()) {
        m.lines.push_back(std::wstring());
    }
    m.caret_line = editor_.caret_line();
    m.caret_col = editor_.caret_column();
    m.busy = busy_;
    m.placeholder = busy_ ? "任务执行中，输入将排队；Ctrl+J 换行…"
                          : "输入任务，Ctrl+J/Shift+Enter 换行，/ 查看命令";
    screen_.set_input(m);
}

void AgentUi::after_edit() {
    menu_suppressed_ = false;
    refresh_menu();
    sync_input();
}

void AgentUi::on_text_changed() {
    refresh_menu();
    sync_input();
}

void AgentUi::tick() {
    const int h = health_.load();
    const int q = queued_.load();
    const bool health_changed = h != last_health_;
    const bool queue_changed = q != last_queued_;

    if (health_changed) {
        last_health_ = h;
        if (h == 1 && !down_notified_) {
            screen_.commit_line("无法连接服务器 " + opt_.host + ":" +
                                std::to_string(opt_.port) +
                                "（输入 /serverlog 查看日志）", Style::Error);
            down_notified_ = true;
        } else if (h == 2 && !loading_notified_) {
            screen_.commit_line("服务器正在加载模型（输入 /serverlog 查看进度）", Style::Dim);
            loading_notified_ = true;
        } else if (h == 3) {
            down_notified_ = false;
            loading_notified_ = false;
        }
        screen_.set_status(build_status());
        update_snapshot();
    }
    if (queue_changed) {
        last_queued_ = q;
        screen_.set_status(build_status());
    }

    if (busy_ && phase_ == StatusModel::Phase::Waiting &&
        !hint_waiting_shown_ && secs_since(phase_started_) >= 10.0) {
        // If the server log is still being written, the server is actively
        // working; a "no first token" warning would be misleading.
        if (server_log_active(8) || server_busy_.load()) {
            hint_waiting_shown_ = true;
        } else {
            hint_waiting_shown_ = true;
            screen_.commit_line(
                "模型尚未返回首个 token（已等待 10 秒）。CPU 处理长提示可能较慢；"
                "服务器状态 " + std::string(health_label(h)) +
                "，可输入 /serverlog 查看日志。", Style::Dim);
        }
    }

    if (busy_) {
        screen_.set_status(build_status());
        update_snapshot();
    }
}

bool AgentUi::server_log_active(int seconds) const {
    if (opt_.server_log.empty()) {
        return false;
    }
    std::error_code ec;
    const auto mt = std::filesystem::last_write_time(std::filesystem::u8path(opt_.server_log), ec);
    if (ec) {
        return false;
    }
    const auto now = decltype(mt)::clock::now();
    if (now <= mt) {
        return true;
    }
    return std::chrono::duration_cast<std::chrono::seconds>(now - mt).count() < seconds;
}

StatusModel AgentUi::build_status() const {
    StatusModel s;
    s.phase = phase_;
    s.model = opt_.model;
    s.n_ctx = opt_.n_ctx;
    s.iteration = iteration_;
    s.tool_count = tool_count_;
    s.last_completion_tokens = last_completion_;
    s.last_tps = last_tps_;
    s.phase_seconds = secs_since(phase_started_);
    s.task_seconds = busy_ ? secs_since(task_started_) : 0.0;
    s.server = health_.load();
    s.tool_name = tool_name_;
    s.queued = queued_.load();
    return s;
}

void AgentUi::update_snapshot() {
    std::ostringstream out;
    out << "server: " << opt_.host << ":" << opt_.port
        << " (" << health_label(health_.load()) << ")\n";
    out << "model: " << opt_.model;
    if (opt_.n_ctx > 0) {
        out << " · ctx " << opt_.n_ctx;
    }
    out << "\n";
    out << "phase: " << (busy_ ? phase_name(phase_) : "idle")
        << " · iteration " << iteration_
        << " · tools " << tool_count_
        << " · queued " << queued_.load() << "\n";
    out << "last chat: prompt " << last_prompt_
        << " · completion " << last_completion_;
    if (last_tps_ > 0) {
        out << " · " << fmt_rate(last_tps_);
    }
    out << "\nserver log: " << opt_.server_log;
    std::lock_guard<std::mutex> lock(snap_mu_);
    snapshot_ = out.str();
}

void AgentUi::echo_user_impl(const std::string & text) {
    const std::string s = sanitize_utf8(text);
    const bool is_command = !s.empty() && s[0] == '/';
    if (!is_command && !screen_.last_line_blank()) {
        screen_.commit_line("", Style::Default);
    }
    const auto lines = split_lines(s);
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i == 0) {
            screen_.commit_line("❯ " + lines[i], Style::User);
        } else {
            screen_.commit_line("  " + lines[i], Style::User);
        }
    }
}

void AgentUi::load_history() {
    if (opt_.history_file.empty()) {
        return;
    }
    std::ifstream in(std::filesystem::u8path(opt_.history_file), std::ios::binary);
    if (!in) {
        return;
    }
    std::string line;
    bool encoded = false;
    bool first = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (first) {
            encoded = line == "# turbo-agent-history-v2";
            first = false;
            if (encoded) {
                continue;
            }
        }
        if (!line.empty()) {
            editor_.add_history(encoded ? history_decode(line) : utf8_w(line));
        }
    }
}

void AgentUi::save_history() const {
    if (opt_.history_file.empty()) {
        return;
    }
    std::error_code ec;
    const std::filesystem::path path = std::filesystem::u8path(opt_.history_file);
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return;
    }
    out << "# turbo-agent-history-v2\n";
    for (const auto & line : editor_.history()) {
        out << history_encode(line) << '\n';
    }
}

void AgentUi::on_task_start(const std::string &) {
    Event ev;
    ev.type = Event::Type::TaskStart;
    post(std::move(ev));
}

void AgentUi::on_task_end() {
    Event ev;
    ev.type = Event::Type::TaskEnd;
    post(std::move(ev));
}

void AgentUi::on_chat_start(int iteration, int prompt_tokens_est) {
    Event ev;
    ev.type = Event::Type::ChatStart;
    ev.n = iteration;
    ev.m = prompt_tokens_est;
    post(std::move(ev));
}

void AgentUi::on_first_token() {
    Event ev;
    ev.type = Event::Type::FirstToken;
    post(std::move(ev));
}

void AgentUi::on_reasoning_delta(const std::string & text) {
    Event ev;
    ev.type = Event::Type::Reasoning;
    ev.a = text;
    post(std::move(ev));
}

void AgentUi::on_content_delta(const std::string & text) {
    Event ev;
    ev.type = Event::Type::Content;
    ev.a = text;
    post(std::move(ev));
}

void AgentUi::on_chat_end(const std::string & finish_reason,
                          int prompt_tokens, int completion_tokens) {
    Event ev;
    ev.type = Event::Type::ChatEnd;
    ev.a = finish_reason;
    ev.n = prompt_tokens;
    ev.m = completion_tokens;
    post(std::move(ev));
}

void AgentUi::on_tool_call(const std::string & name, const std::string & args_brief) {
    Event ev;
    ev.type = Event::Type::ToolCall;
    ev.a = name;
    ev.b = args_brief;
    post(std::move(ev));
}

void AgentUi::on_tool_result(const std::string & name, size_t bytes,
                             int64_t elapsed_ms, bool ok) {
    Event ev;
    ev.type = Event::Type::ToolResult;
    ev.a = name;
    ev.t = (int64_t) bytes;
    ev.n = (int) elapsed_ms;
    ev.flag = ok;
    post(std::move(ev));
}

void AgentUi::on_fast_reply_delta(const std::string & text) {
    Event ev;
    ev.type = Event::Type::FastReplyDelta;
    ev.a = text;
    post(std::move(ev));
}

void AgentUi::on_fast_reply(const std::string & text) {
    Event ev;
    ev.type = Event::Type::FastReply;
    ev.a = text;
    post(std::move(ev));
}

void AgentUi::on_file_diff(const diff::FileDiff & d) {
    Event ev;
    ev.type = Event::Type::FileDiff;
    ev.diff = std::make_shared<diff::FileDiff>(d);
    post(std::move(ev));
}

void AgentUi::on_notice(NoticeLevel level, const std::string & text) {
    Event ev;
    ev.type = Event::Type::Notice;
    ev.level = level;
    ev.a = text;
    post(std::move(ev));
}

void AgentUi::on_todos(const std::string & rendered) {
    Event ev;
    ev.type = Event::Type::Todos;
    ev.a = rendered;
    post(std::move(ev));
}

} // namespace ui

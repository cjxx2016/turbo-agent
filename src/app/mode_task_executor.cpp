#include "mode_task_executor.h"

#include "blueprint.h"

#include <filesystem>
#include <map>
#include <stdexcept>
#include <utility>

namespace app {
namespace {

std::string current_repo() {
    std::error_code ec;
    const auto cwd = std::filesystem::current_path(ec);
    return ec ? std::string() : cwd.u8string();
}

} // namespace

struct ModeTaskExecutor::Impl {
    Impl(TaskExecutor & normal, AgentConfig slot_base)
        : normal_(normal), slot_base_(std::move(slot_base)) {}

    TaskExecutor & normal_;
    AgentConfig slot_base_;
    std::unique_ptr<SayDuelRuntime> duel_;
    std::string duel_repo_;
    int idle_limit_ = 0;
    int duel_slots_ = 0; // 0 = use endpoint config slot count
    int duel_developers_ = 0; // 0 = default 3; CLI/startup override otherwise
    int current_developers_ = 0;
    int current_slots_ = 0;
    int current_requested_slots_ = -1;
    std::shared_ptr<runtime::SlotManager> slot_manager_;
    std::string endpoints_config_path_;
    BlueprintStore * console_blueprint_ = nullptr;
    std::map<std::string, std::vector<std::string>> pending_node_messages_;
    std::function<void(const nlohmann::json &)> sink_;
};

ModeTaskExecutor::ModeTaskExecutor(TaskExecutor & normal, AgentConfig slot_base)
    : impl_(std::make_unique<Impl>(normal, std::move(slot_base))) {}

ModeTaskExecutor::~ModeTaskExecutor() = default;

std::string ModeTaskExecutor::run(const std::string & prompt) {
    // Duel/3-slot iteration is strictly opt-in (CLI --power N / --duel or the
    // /power command). Blueprint developer nodes are design templates that the
    // assistant materializes dynamically at task start, not an auto-switch.
    if (!impl_->duel_) {
        return impl_->normal_.run(prompt);
    }
    std::string out;
    std::string err;
    if (!impl_->duel_->submit(prompt, out, err)) {
        throw std::runtime_error(err);
    }
    return out;
}

void ModeTaskExecutor::cancel() {
    if (impl_->duel_) {
        impl_->duel_->cancel();
    }
    impl_->normal_.cancel();
}

bool ModeTaskExecutor::enter_duel(const std::string & repo,
                                  const AgentConfig & slot_base,
                                  const std::vector<std::string> & gates,
                                  int tick_ms,
                                  std::string & err,
                                  int developer_count) {
    const std::string target = repo.empty() ? current_repo() : repo;
    if (target.empty()) {
        err = "current working directory is not available";
        return false;
    }
    const int requested_developers =
        developer_count > 0
            ? developer_count
            : (impl_->console_blueprint_
                   ? (impl_->duel_developers_ > 0 ? impl_->duel_developers_ : 0)
                   : (impl_->duel_developers_ > 0 ? impl_->duel_developers_ : 3));
    const int requested_slots = impl_->duel_slots_ > 0 ? impl_->duel_slots_ : 0;
    if (impl_->duel_ && impl_->duel_repo_ == target &&
        impl_->current_developers_ == requested_developers &&
        impl_->current_requested_slots_ == requested_slots) {
        err.clear();
        return true;
    }
    if (impl_->duel_) {
        impl_->duel_->stop();
        impl_->duel_.reset();
    }

    DuelRuntimeConfig config;
    config.repo = target;
    config.mainline_ref = "ta/main";
    // Empty gates are intentional: the NL judge/verify nodes decide how to
    // validate a candidate. Explicit --duel-gate commands remain supported.
    config.gate_commands = gates;
    config.tick_ms = tick_ms > 0 ? tick_ms : 5000;
    config.idle_limit = impl_->idle_limit_;
    config.slot_count = requested_slots;
    config.developer_count = requested_developers;
    config.slot_base = slot_base;
    config.slot_base.approval_mode = "yolo";
    config.slot_base.fast_reply_enabled = false;
    config.slot_manager = impl_->slot_manager_;
    config.endpoints_config_path = impl_->endpoints_config_path_;
    if (impl_->console_blueprint_) {
        config.shared_blueprint = impl_->console_blueprint_;
        config.enable_web_console = false;
    }

    auto runtime = std::make_unique<SayDuelRuntime>();
    if (impl_->sink_) runtime->set_event_sink(impl_->sink_);
    if (!runtime->start(config, err)) {
        return false;
    }
    if (impl_->sink_) runtime->set_event_sink(impl_->sink_);
    const int actual_slots = runtime->slot_count();
    // Deliver any operator messages sent to nodes before the flow existed.
    if (!impl_->pending_node_messages_.empty()) {
        for (const auto & kv : impl_->pending_node_messages_) {
            for (const auto & msg : kv.second) {
                runtime->push_node_message(kv.first, msg);
            }
        }
        impl_->pending_node_messages_.clear();
    }
    impl_->duel_ = std::move(runtime);
    impl_->duel_repo_ = target;
    impl_->current_developers_ = requested_developers;
    impl_->current_slots_ = actual_slots;
    impl_->current_requested_slots_ = requested_slots;
    impl_->slot_base_ = std::move(config.slot_base);
    err.clear();
    return true;
}

bool ModeTaskExecutor::leave_duel() {
    if (!impl_->duel_) return false;
    impl_->duel_->stop();
    impl_->duel_.reset();
    impl_->duel_repo_.clear();
    return true;
}

void ModeTaskExecutor::set_duel_idle_limit(int limit) {
    impl_->idle_limit_ = limit > 0 ? limit : 0;
}

void ModeTaskExecutor::set_duel_slots(int slots) {
    impl_->duel_slots_ = slots > 0 ? slots : 0;
}

void ModeTaskExecutor::set_duel_developers(int developers) {
    impl_->duel_developers_ = developers > 0 ? developers : 0;
}

void ModeTaskExecutor::set_endpoint_runtime(
    std::shared_ptr<runtime::SlotManager> manager,
    const std::string & config_path) {
    impl_->slot_manager_ = std::move(manager);
    impl_->endpoints_config_path_ = config_path;
}

void ModeTaskExecutor::set_console_blueprint(BlueprintStore * store) {
    impl_->console_blueprint_ = store;
}

nlohmann::json ModeTaskExecutor::web_state() {
    if (!impl_->duel_) return nlohmann::json::object();
    return impl_->duel_->blueprint_state();
}

void ModeTaskExecutor::sync_endpoint_slots() {
    if (impl_->duel_) (void) impl_->duel_->sync_endpoint_slots();
}

void ModeTaskExecutor::remove_agent(const std::string & id) {
    if (impl_->duel_) impl_->duel_->remove_agent(id);
}

bool ModeTaskExecutor::inject_node_message(const std::string & id,
                                           const std::string & text,
                                           std::string & err) {
    if (id.empty() || text.empty()) {
        err = "node id and message text are required";
        return false;
    }
    if (id == "assistant") {
        err = "assistant node input must go through the main conversation";
        return false;
    }
    if (impl_->duel_) {
        if (impl_->duel_->push_node_message(id, text)) return true;
        err = "node is not attached to the active flow: " + id;
        return false;
    }
    impl_->pending_node_messages_[id].push_back(text);
    return true;
}

int ModeTaskExecutor::duel_slots() const {
    if (impl_->current_slots_ > 0) return impl_->current_slots_;
    return impl_->duel_slots_ > 0 ? impl_->duel_slots_ : 3;
}

int ModeTaskExecutor::duel_developers() const {
    return impl_->duel_developers_ > 0 ? impl_->duel_developers_ : 3;
}

bool ModeTaskExecutor::duel_active() const {
    return impl_->duel_ != nullptr;
}

std::string ModeTaskExecutor::duel_repo() const {
    return impl_->duel_repo_;
}

bool ModeTaskExecutor::open_web_console(std::string & url, std::string & err) {
    if (!impl_->duel_) {
        err = "3槽迭代未激活";
        return false;
    }
    return impl_->duel_->open_web_console(url, err);
}

void ModeTaskExecutor::stop_web_console() {
    if (impl_->duel_) impl_->duel_->stop_web_console();
}

void ModeTaskExecutor::set_event_sink(
    std::function<void(const nlohmann::json &)> sink) {
    impl_->sink_ = std::move(sink);
    if (impl_->duel_) {
        impl_->duel_->set_event_sink(impl_->sink_);
    }
}

} // namespace app

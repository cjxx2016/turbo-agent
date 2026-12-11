#include "mode_task_executor.h"

#include "../workspace/git_repo.h"

#include <filesystem>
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
    std::function<void(const nlohmann::json &)> sink_;
};

ModeTaskExecutor::ModeTaskExecutor(TaskExecutor & normal, AgentConfig slot_base)
    : impl_(std::make_unique<Impl>(normal, std::move(slot_base))) {}

ModeTaskExecutor::~ModeTaskExecutor() = default;

std::string ModeTaskExecutor::run(const std::string & prompt) {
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

bool ModeTaskExecutor::validate_repo(const std::string & repo, std::string & err) {
    const std::string target = repo.empty() ? current_repo() : repo;
    if (target.empty()) {
        err = "当前工作目录不可用";
        return false;
    }
    workspace::GitRepo git(target);
    std::string head;
    std::string detail;
    if (!git.head(head, detail) || head.empty()) {
        err = "3槽迭代需要已提交的 git 仓库（至少一个 commit）: " + detail;
        return false;
    }
    err.clear();
    return true;
}

bool ModeTaskExecutor::enter_duel(const std::string & repo,
                                  const AgentConfig & slot_base,
                                  const std::vector<std::string> & gates,
                                  int tick_ms,
                                  std::string & err) {
    const std::string target = repo.empty() ? current_repo() : repo;
    if (target.empty()) {
        err = "current working directory is not available";
        return false;
    }
    if (!validate_repo(target, err)) {
        return false;
    }
    if (impl_->duel_ && impl_->duel_repo_ == target) {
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
    config.gate_commands = gates;
    if (config.gate_commands.empty()) {
        config.gate_commands.push_back("git diff --check");
    }
    config.tick_ms = tick_ms > 0 ? tick_ms : 5000;
    config.slot_base = slot_base;
    config.slot_base.approval_mode = "yolo";
    config.slot_base.fast_reply_enabled = false;

    auto runtime = std::make_unique<SayDuelRuntime>();
    if (impl_->sink_) runtime->set_event_sink(impl_->sink_);
    if (!runtime->start(config, err)) {
        return false;
    }
    if (impl_->sink_) runtime->set_event_sink(impl_->sink_);
    impl_->duel_ = std::move(runtime);
    impl_->duel_repo_ = target;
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

bool ModeTaskExecutor::duel_active() const {
    return impl_->duel_ != nullptr;
}

std::string ModeTaskExecutor::duel_repo() const {
    return impl_->duel_repo_;
}

void ModeTaskExecutor::set_event_sink(
    std::function<void(const nlohmann::json &)> sink) {
    impl_->sink_ = std::move(sink);
    if (impl_->duel_) {
        impl_->duel_->set_event_sink(impl_->sink_);
    }
}

} // namespace app

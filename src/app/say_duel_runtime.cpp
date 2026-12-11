#include "say_duel_runtime.h"

#include <filesystem>
#include <stdexcept>
#include <utility>

#include <windows.h>

namespace app {
namespace {

std::string resolve_script_dir(const std::string & configured) {
    const std::filesystem::path path = std::filesystem::u8path(configured);
    std::error_code ec;
    if (std::filesystem::exists(path / "assistant.nl", ec)) {
        return configured;
    }
    if (!path.is_absolute()) {
        wchar_t buf[4096]{};
        const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
        if (n > 0 && n < 4096) {
            const auto candidate =
                std::filesystem::path(std::wstring(buf, n)).parent_path() / path;
            if (std::filesystem::exists(candidate / "assistant.nl", ec)) {
                return candidate.u8string();
            }
        }
    }
    return configured;
}

} // namespace

struct SayDuelRuntime::Impl {
    DuelRuntimeConfig config;
    std::unique_ptr<DuelProject> project;
    std::unique_ptr<LocalAgentSlot> local_slot;
    std::unique_ptr<say::Runtime> runtime;
    std::unique_ptr<SayDuelService> service;
};

SayDuelRuntime::SayDuelRuntime() : impl_(std::make_unique<Impl>()) {}
SayDuelRuntime::~SayDuelRuntime() = default;

bool SayDuelRuntime::start(const DuelRuntimeConfig & config, std::string & err) {
    if (config.repo.empty()) {
        err = "duel repo is required";
        return false;
    }
    impl_->config = config;
    impl_->config.script_dir = resolve_script_dir(impl_->config.script_dir);
    if (impl_->config.mainline_ref.find("refs/") != 0) {
        impl_->config.mainline_ref = "refs/heads/" + impl_->config.mainline_ref;
    }
    if (impl_->config.run_dir.empty()) {
        impl_->config.run_dir = (std::filesystem::u8path(impl_->config.repo) /
                                 ".turbo-agent" / "duel").u8string();
    }

    DuelProjectConfig pc;
    pc.repo = impl_->config.repo;
    pc.base_ref = impl_->config.base_ref;
    pc.mainline_ref = impl_->config.mainline_ref;
    pc.worktree_root = impl_->config.worktree_root;
    pc.run_dir = impl_->config.run_dir;
    pc.gate_commands = impl_->config.gate_commands;
    // Bootstrap is an assistant-script responsibility: the project may be an
    // empty directory or a git repo without any commit when the runtime starts.
    impl_->project = std::make_unique<DuelProject>(std::move(pc));

    AgentConfig base = impl_->config.slot_base;
    base.approval_mode = "yolo";
    base.quiet = true;
    base.fast_reply_enabled = false;
    base.tools_enabled = true;
    if (base.sessions_dir.empty()) {
        const std::string run_dir = impl_->config.run_dir.empty()
            ? (std::filesystem::u8path(impl_->config.repo) /
               ".turbo-agent" / "duel").u8string()
            : impl_->config.run_dir;
        base.sessions_dir = (std::filesystem::u8path(run_dir) / "sessions").u8string();
    }
    impl_->local_slot = std::make_unique<LocalAgentSlot>(
        std::move(base), [this](const std::string & agent) {
            return impl_->project->workspace_for(agent);
        });

    impl_->runtime = std::make_unique<say::Runtime>();
    for (const char * id : {"s0", "s1", "s2"}) {
        impl_->runtime->add_slot(id, "local",
            [this](const std::string & agent, const std::string & context,
                   const std::string & prompt, std::string & slot_err) {
                return impl_->local_slot->run(agent, context, prompt, slot_err);
            });
    }

    impl_->service = std::make_unique<SayDuelService>(
        *impl_->runtime, impl_->config.script_dir, impl_->config.run_dir,
        impl_->config.tick_ms, impl_->project.get());
    if (!impl_->service->load(err)) {
        return false;
    }
    impl_->service->start();
    err.clear();
    return true;
}

bool SayDuelRuntime::submit(const std::string & input, std::string & out,
                            std::string & err) {
    if (!impl_->service) {
        err = "duel runtime is not started";
        return false;
    }
    return impl_->service->submit(input, out, err);
}

std::string SayDuelRuntime::status(std::string & err) {
    if (!impl_->project) {
        err = "duel runtime is not started";
        return {};
    }
    nlohmann::json status = {
        {"agents", impl_->runtime ? impl_->runtime->agents().size() : 0},
        {"slots", impl_->runtime ? impl_->runtime->slots().size() : 0},
    };
    const std::string project_status = impl_->project->status_json(err);
    if (err.empty()) {
        const auto parsed = nlohmann::json::parse(project_status, nullptr, false);
        if (!parsed.is_discarded()) status.update(parsed);
    }
    return status.dump();
}

void SayDuelRuntime::set_event_sink(std::function<void(const nlohmann::json &)> sink) {
    if (impl_->runtime) {
        impl_->runtime->set_event_sink(std::move(sink));
    }
}

void SayDuelRuntime::cancel() {
    if (impl_->runtime) impl_->runtime->cancel();
    if (impl_->service) impl_->service->stop();
}

void SayDuelRuntime::stop() {
    if (impl_->service) impl_->service->stop();
}

} // namespace app

#include "say_task_executor.h"

#include "../say/say_runtime.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <utility>

#include <windows.h>

namespace app {
namespace {

constexpr const char * kDefaultAgentScript = R"(
start(prompt)
    let result = agent_task(prompt)
    return result
end
)";

std::string default_script_path() {
    if (const char * env = std::getenv("TURBO_SAY_SCRIPT")) {
        if (*env) return env;
    }
    // Prefer the script shipped next to the executable (the packaged client),
    // then fall back to the current working directory (the development repo).
    wchar_t buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    if (n > 0 && n < 4096) {
        std::error_code ec;
        const auto candidate = std::filesystem::path(std::wstring(buf, n)).parent_path() /
                               "scripts" / "default_agent.nl";
        if (std::filesystem::exists(candidate, ec)) {
            return candidate.u8string();
        }
    }
    std::error_code ec;
    const auto cwd = std::filesystem::current_path(ec);
    if (ec) return {};
    return (cwd / "scripts" / "default_agent.nl").u8string();
}

std::string read_text(const std::string & path, std::string & err) {
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in) {
        err = "cannot read say script: " + path;
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

} // namespace

struct SayTaskExecutor::Impl {
    Impl(TaskExecutor & base, std::string path)
        : base_(base), path_(std::move(path)) {
        runtime_.add_slot("native", "native",
            [this](const std::string & prompt, std::string & err) {
                try {
                    return base_.run(prompt);
                } catch (const std::exception & e) {
                    err = e.what();
                    return std::string();
                } catch (...) {
                    err = "native task failed";
                    return std::string();
                }
            });

        std::string source = kDefaultAgentScript;
        // Keep the configured path even when the file is absent: if the user
        // creates it later, the next run reloads it via the mtime check.
        std::string load_path = path_;
        std::error_code ec;
        if (!path_.empty() && std::filesystem::exists(std::filesystem::u8path(path_), ec)) {
            std::string read_err;
            const std::string from_file = read_text(path_, read_err);
            if (!read_err.empty()) {
                std::fprintf(stderr, "[say] %s\n", read_err.c_str());
            } else if (!from_file.empty()) {
                source = from_file;
            }
        }
        std::string err;
        if (runtime_.add_agent("default", source, load_path, err, "native")) {
            enabled_ = true;
        } else {
            std::fprintf(stderr, "[say] script disabled: %s\n", err.c_str());
        }
        if (std::getenv("TURBO_SAY_DEBUG")) {
            std::fprintf(stderr, "[say] path=%s load_path=%s enabled=%d\n",
                         path_.c_str(), load_path.c_str(), enabled_ ? 1 : 0);
        }
    }

    TaskExecutor & base_;
    std::string path_;
    say::Runtime runtime_;
    bool enabled_ = false;
};

SayTaskExecutor::SayTaskExecutor(TaskExecutor & base, std::string script_path)
    : impl_(std::make_unique<Impl>(base,
          script_path.empty() ? default_script_path() : std::move(script_path))) {}

SayTaskExecutor::~SayTaskExecutor() = default;

std::string SayTaskExecutor::run(const std::string & prompt) {
    impl_->runtime_.reset_cancel();
    if (!impl_->enabled_) {
        return impl_->base_.run(prompt);
    }
    try {
        return impl_->runtime_.run_agent("default", prompt);
    } catch (const std::exception & e) {
        if (impl_->runtime_.cancelled()) {
            return {};
        }
        std::string message = e.what();
        const std::string agent_prefix = "say agent 'default': ";
        if (message.rfind(agent_prefix, 0) == 0) {
            message.erase(0, agent_prefix.size());
        }
        const std::string slot_prefix = "slot 'native': ";
        if (message.rfind(slot_prefix, 0) == 0) {
            message.erase(0, slot_prefix.size());
        }
        throw std::runtime_error(message);
    }
}

void SayTaskExecutor::cancel() {
    impl_->runtime_.cancel();
    impl_->base_.cancel();
}

bool SayTaskExecutor::reload(std::string & err) {
    if (impl_->path_.empty()) {
        err = "no say script path configured";
        return false;
    }
    return impl_->runtime_.reload_agent_file("default", err);
}

bool SayTaskExecutor::set_script_source(const std::string & source,
                                        std::string & err) {
    if (!impl_->enabled_) {
        err = "say executor is disabled";
        return false;
    }
    if (source.empty()) {
        err = "script source is empty";
        return false;
    }
    return impl_->runtime_.reload_agent("default", source, err);
}

void SayTaskExecutor::set_event_sink(
    std::function<void(const nlohmann::json &)> sink) {
    impl_->runtime_.set_event_sink(std::move(sink));
}

bool SayTaskExecutor::active() const {
    return impl_->enabled_;
}

const std::string & SayTaskExecutor::script_path() const {
    return impl_->path_;
}

} // namespace app

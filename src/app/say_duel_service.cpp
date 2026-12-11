#include "say_duel_service.h"

#include "duel_project.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace app {
namespace {

std::string read_text(const std::filesystem::path & path, std::string & err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        err = "cannot read " + path.u8string();
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

std::string replace_all(std::string text, const std::string & from,
                        const std::string & to) {
    if (from.empty()) return text;
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

std::string arg_string(const nlohmann::json & args, size_t index) {
    if (!args.is_array() || args.size() <= index || !args[index].is_string()) {
        return {};
    }
    return args[index].get<std::string>();
}

nlohmann::json status_json(DuelProject & project) {
    std::string err;
    const std::string text = project.status_json(err);
    const nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded()) {
        throw std::runtime_error("duel project status is not valid JSON");
    }
    return parsed;
}

} // namespace

struct SayDuelService::Impl {
    Impl(say::Runtime & runtime, std::string scripts, std::string run, int tick,
         DuelProject * project)
        : runtime_(runtime), script_dir_(std::move(scripts)),
          run_dir_(std::move(run)), tick_ms_(tick), project_(project) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(run_dir_), ec);
    }

    ~Impl() { stop(); }

    DuelProject & project() {
        if (!project_) {
            throw std::runtime_error("duel project is not configured");
        }
        return *project_;
    }

    void bind_hosts() {
        runtime_.bind_host("project_bootstrap",
            [this](const nlohmann::json &) {
                std::string err;
                if (!project().bootstrap(err)) {
                    throw std::runtime_error(err);
                }
                return status_json(project());
            });

        runtime_.bind_host("workspace_alloc",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                if (agent.empty()) {
                    throw std::runtime_error("workspace_alloc(agent_id)");
                }
                const std::string branch = arg_string(args, 1);
                const std::string base = arg_string(args, 2);
                std::string path;
                std::string err;
                if (!project().ensure_workspace(agent, branch, base, path, err)) {
                    throw std::runtime_error(err);
                }
                return nlohmann::json({{"ok", true},
                                       {"agent_id", agent},
                                       {"path", path},
                                       {"branch", branch}});
            });

        runtime_.bind_host("workspace_path",
            [this](const nlohmann::json & args) {
                return nlohmann::json(project().workspace_for(arg_string(args, 0)));
            });

        runtime_.bind_host("workspace_list",
            [this](const nlohmann::json &) {
                const nlohmann::json status = status_json(project());
                return status.value("workspaces", nlohmann::json::object());
            });

        runtime_.bind_host("workspace_sync",
            [this](const nlohmann::json & args) {
                bool conflict = false;
                std::string err;
                const bool ok = project().sync_workspace(
                    arg_string(args, 0), conflict, err);
                return nlohmann::json(
                    {{"ok", ok}, {"conflict", conflict}, {"error", err}});
            });

        runtime_.bind_host("workspace_reset",
            [this](const nlohmann::json & args) {
                std::string err;
                const bool ok = project().reset_workspace(arg_string(args, 0), err);
                return nlohmann::json({{"ok", ok}, {"error", err}});
            });

        runtime_.bind_host("project_diff",
            [this](const nlohmann::json & args) {
                std::string err;
                const std::string diff =
                    project().diff_for(arg_string(args, 0), err);
                if (!err.empty()) throw std::runtime_error(err);
                return nlohmann::json(diff);
            });

        runtime_.bind_host("project_diff_stat",
            [this](const nlohmann::json & args) {
                std::string err;
                const std::string stat =
                    project().diff_stat_for(arg_string(args, 0), err);
                if (!err.empty()) throw std::runtime_error(err);
                return nlohmann::json(stat);
            });

        runtime_.bind_host("project_promote",
            [this](const nlohmann::json & args) {
                const std::string agent = arg_string(args, 0);
                const int round = args.is_array() && args.size() > 1 &&
                                          args[1].is_number()
                                      ? static_cast<int>(args[1].get<double>())
                                      : 0;
                const std::string message = args.is_array() && args.size() > 2 &&
                                                    args[2].is_string()
                                                ? args[2].get<std::string>()
                                                : "duel round " +
                                                      std::to_string(round) + " " +
                                                      agent;
                std::string before;
                std::string after;
                std::string tag;
                std::string reason;
                std::string err;
                const bool ok = project().promote(agent, round, message, before,
                                                  after, tag, reason, err);
                return nlohmann::json({{"ok", ok},
                                       {"reason", reason},
                                       {"error", err},
                                       {"before", before},
                                       {"after", after},
                                       {"tag", tag}});
            });

        runtime_.bind_host("project_status",
            [this](const nlohmann::json &) { return status_json(project()); });

        runtime_.bind_host("script_source",
            [this](const nlohmann::json & args) {
                const std::string name = arg_string(args, 0);
                if (name.empty() || name.front() == '/' ||
                    name.find("..") != std::string::npos ||
                    name.find(':') != std::string::npos ||
                    name.find('\\') != std::string::npos) {
                    throw std::runtime_error("invalid script name: " + name);
                }
                std::string err;
                const std::string source =
                    read_text(std::filesystem::u8path(script_dir_) / name, err);
                if (!err.empty()) throw std::runtime_error(err);
                return nlohmann::json(source);
            });

        runtime_.bind_host("str_replace",
            [](const nlohmann::json & args) {
                return nlohmann::json(replace_all(arg_string(args, 0),
                                                 arg_string(args, 1),
                                                 arg_string(args, 2)));
            });

        runtime_.bind_host("str_contains",
            [](const nlohmann::json & args) {
                return nlohmann::json(arg_string(args, 0).find(arg_string(args, 1)) !=
                                      std::string::npos);
            });

        runtime_.bind_host("str_find",
            [](const nlohmann::json & args) {
                const size_t pos =
                    arg_string(args, 0).find(arg_string(args, 1));
                return nlohmann::json(pos == std::string::npos
                                          ? -1
                                          : static_cast<int64_t>(pos));
            });

        runtime_.bind_host("str_substr",
            [](const nlohmann::json & args) {
                const std::string text = arg_string(args, 0);
                const int64_t start =
                    args.is_array() && args.size() > 1 && args[1].is_number()
                        ? args[1].get<int64_t>()
                        : 0;
                const int64_t len =
                    args.is_array() && args.size() > 2 && args[2].is_number()
                        ? args[2].get<int64_t>()
                        : static_cast<int64_t>(text.size());
                if (start < 0 || start >= static_cast<int64_t>(text.size())) {
                    return nlohmann::json(std::string());
                }
                const size_t b = static_cast<size_t>(start);
                const size_t n =
                    len < 0 ? std::string::npos : static_cast<size_t>(len);
                return nlohmann::json(text.substr(b, n));
            });

        runtime_.bind_host("str_len",
            [](const nlohmann::json & args) {
                return nlohmann::json(static_cast<int64_t>(
                    arg_string(args, 0).size()));
            });

        runtime_.bind_host("str_find_any",
            [](const nlohmann::json & args) {
                const std::string text = arg_string(args, 0);
                std::string best;
                size_t best_pos = std::string::npos;
                if (args.is_array() && args.size() > 1 && args[1].is_array()) {
                    for (const auto & item : args[1]) {
                        if (!item.is_string()) continue;
                        const std::string needle = item.get<std::string>();
                        if (needle.empty()) continue;
                        const size_t pos = text.find(needle);
                        if (pos != std::string::npos &&
                            (best_pos == std::string::npos || pos < best_pos)) {
                            best = needle;
                            best_pos = pos;
                        }
                    }
                }
                return nlohmann::json(best);
            });
    }

    void tick_once() {
        if (!loaded_.load()) return;
        try {
            (void) runtime_.run_agent("assistant", "__tick__");
        } catch (...) {
            // periodic checks must not terminate the service
        }
    }

    void start() {
        if (running_.exchange(true)) return;
        worker_ = std::thread([this] {
            while (running_.load()) {
                tick_once();
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(tick_ms_ > 0 ? tick_ms_ : 5000));
            }
        });
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (worker_.joinable()) worker_.join();
    }

    say::Runtime & runtime_;
    std::string script_dir_;
    std::string run_dir_;
    int tick_ms_ = 5000;
    DuelProject * project_ = nullptr;
    std::atomic<bool> loaded_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

SayDuelService::SayDuelService(say::Runtime & runtime, std::string script_dir,
                               std::string run_dir, int tick_ms,
                               DuelProject * project)
    : impl_(std::make_unique<Impl>(runtime, std::move(script_dir),
                                   std::move(run_dir), tick_ms, project)) {}

SayDuelService::~SayDuelService() = default;

bool SayDuelService::load(std::string & err) {
    if (impl_->loaded_.load()) {
        err = "duel service already loaded";
        return false;
    }
    if (impl_->runtime_.has_agent("assistant")) {
        err = "runtime already has an assistant agent";
        return false;
    }
    const std::filesystem::path assistant_path =
        std::filesystem::u8path(impl_->script_dir_) / "assistant.nl";
    std::string source = read_text(assistant_path, err);
    if (!err.empty()) {
        return false;
    }
    impl_->bind_hosts();
    if (!impl_->runtime_.add_agent("assistant", source,
                                   assistant_path.u8string(), err)) {
        return false;
    }
    impl_->loaded_.store(true);
    return true;
}

bool SayDuelService::submit(const std::string & input, std::string & out,
                            std::string & err) {
    if (!impl_->loaded_.load()) {
        err = "duel service is not loaded";
        return false;
    }
    try {
        out = impl_->runtime_.run_agent("assistant", input);
        err.clear();
        return true;
    } catch (const std::exception & e) {
        err = e.what();
        return false;
    }
}

void SayDuelService::tick_once() {
    impl_->tick_once();
}

void SayDuelService::start() {
    impl_->start();
}

void SayDuelService::stop() {
    impl_->stop();
}

bool SayDuelService::loaded() const {
    return impl_->loaded_.load();
}

const std::string & SayDuelService::run_dir() const {
    return impl_->run_dir_;
}

} // namespace app

#include "say_duel_service.h"

#include "duel_project.h"

#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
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
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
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

    std::filesystem::path mainline_path() const {
        return std::filesystem::u8path(run_dir_) / "mainline.txt";
    }

    std::string read_mainline() const {
        std::string err;
        return read_text(mainline_path(), err);
    }

    void bind_hosts() {
        runtime_.bind_host("duel_developer_source",
            [this](const nlohmann::json & args) {
                std::string id = args.is_array() && !args.empty() &&
                                 args[0].is_string()
                    ? args[0].get<std::string>() : "dev";
                std::string err;
                std::string source = read_text(
                    std::filesystem::u8path(script_dir_) / "developer.nl", err);
                if (!err.empty()) {
                    throw std::runtime_error(err);
                }
                return nlohmann::json(replace_all(std::move(source), "{{AGENT}}", id));
            });

        runtime_.bind_host("duel_select",
            [this](const nlohmann::json & args) {
                // Fixed selection interface for the first scripted solution:
                // pick the longest candidate. The return value is the agent id
                // so the commit host can merge that candidate's worktree.
                std::string best;
                int best_index = 0;
                if (args.is_array()) {
                    const size_t n = std::min<size_t>(3, args.size());
                    for (size_t i = 0; i < n; ++i) {
                        if (args[i].is_string() &&
                            args[i].get<std::string>().size() > best.size()) {
                            best = args[i].get<std::string>();
                            best_index = (int) i;
                        }
                    }
                }
                last_selected_text_ = best;
                return nlohmann::json("dev" + std::to_string(best_index + 1));
            });

        runtime_.bind_host("duel_parse_choice",
            [this](const nlohmann::json & args) {
                std::string choice;
                std::string best;
                int best_index = 0;
                if (args.is_array() && !args.empty() && args[0].is_string()) {
                    choice = args[0].get<std::string>();
                }
                for (int i = 0; i < 3; ++i) {
                    const std::string id = "dev" + std::to_string(i + 1);
                    const char letter = (char) ('A' + i);
                    const bool by_id = choice.find(id) != std::string::npos;
                    const bool by_letter =
                        (choice.size() == 1 &&
                         std::toupper((unsigned char) choice[0]) == letter) ||
                        choice.find(std::string("Candidate ") + letter) != std::string::npos ||
                        choice.find(std::string("\n") + letter) != std::string::npos;
                    if (by_id || by_letter) {
                        if (args.is_array() && (size_t)(i + 1) < args.size() &&
                            args[i + 1].is_string()) {
                            last_selected_text_ = args[i + 1].get<std::string>();
                        }
                        return nlohmann::json(id);
                    }
                }
                if (args.is_array()) {
                    const size_t n = std::min<size_t>(4, args.size());
                    for (size_t i = 1; i < n; ++i) {
                        if (args[i].is_string() &&
                            args[i].get<std::string>().size() > best.size()) {
                            best = args[i].get<std::string>();
                            best_index = (int) i - 1;
                        }
                    }
                }
                last_selected_text_ = best;
                return nlohmann::json("dev" + std::to_string(best_index + 1));
            });

        runtime_.bind_host("duel_diff",
            [this](const nlohmann::json & args) {
                if (!project_) return nlohmann::json(std::string());
                const std::string agent = args.is_array() && !args.empty() &&
                                          args[0].is_string()
                    ? args[0].get<std::string>() : std::string();
                std::string err;
                const std::string diff = project_->diff_for(agent, err);
                if (!err.empty()) {
                    throw std::runtime_error(err);
                }
                return nlohmann::json(diff);
            });

        runtime_.bind_host("duel_commit",
            [this](const nlohmann::json & args) {
                const std::string agent = args.is_array() && args.size() > 0 &&
                                          args[0].is_string()
                    ? args[0].get<std::string>() : std::string();
                const int round = args.is_array() && args.size() > 1 &&
                                  args[1].is_number()
                    ? (int) args[1].get<double>() : 0;
                if (project_) {
                    std::string out;
                    std::string err;
                    if (!project_->commit_and_merge(agent, round, out, err)) {
                        throw std::runtime_error(err);
                    }
                    return nlohmann::json(out);
                }
                std::error_code ec;
                std::filesystem::create_directories(
                    std::filesystem::u8path(run_dir_), ec);
                {
                    std::ofstream out(mainline_path(),
                                      std::ios::binary | std::ios::trunc);
                    out << last_selected_text_;
                }
                std::ofstream history(std::filesystem::u8path(run_dir_) /
                                          "rounds.ndjson",
                                      std::ios::binary | std::ios::app);
                history << nlohmann::json({{"round", round},
                                           {"mainline", last_selected_text_}}).dump()
                        << "\n";
                return nlohmann::json(true);
            });

        runtime_.bind_host("duel_tick",
            [this](const nlohmann::json &) {
                nlohmann::json status = {
                    {"agents", runtime_.agents().size()},
                    {"slots", runtime_.slots().size()},
                };
                if (project_) {
                    std::string err;
                    const std::string text = project_->status_json(err);
                    const auto parsed = nlohmann::json::parse(text, nullptr, false);
                    if (!parsed.is_discarded()) status.update(parsed);
                    if (!err.empty()) status["error"] = err;
                } else {
                    const std::string mainline = read_mainline();
                    status["mainline_bytes"] = mainline.size();
                    status["mainline_preview"] = mainline.substr(0, 200);
                }
                return status;
            });

        runtime_.bind_host("duel_status",
            [this](const nlohmann::json &) {
                if (project_) {
                    std::string err;
                    return nlohmann::json(project_->status_json(err));
                }
                return nlohmann::json(read_mainline());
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
    std::string last_selected_text_;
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
    std::string source = read_text(
        std::filesystem::u8path(impl_->script_dir_) / "assistant.nl", err);
    if (!err.empty()) {
        return false;
    }
    impl_->bind_hosts();
    const std::string path =
        (std::filesystem::u8path(impl_->script_dir_) / "assistant.nl").u8string();
    if (!impl_->runtime_.add_agent("assistant", source, path, err, "s0")) {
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

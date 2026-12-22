#include "console_web.h"

#include "endpoint_runtime.h"

#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <windows.h>

namespace app {
namespace {

std::string exe_dir() {
    wchar_t buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    if (n == 0 || n >= 4096) return {};
    return std::filesystem::path(std::wstring(buf, n)).parent_path().u8string();
}

std::string resolve_script_dir(const std::string & configured) {
    const std::filesystem::path path = std::filesystem::u8path(configured);
    std::error_code ec;
    if (std::filesystem::exists(path / "developer.nl", ec)) {
        return configured;
    }
    if (!path.is_absolute()) {
        const std::string ed = exe_dir();
        if (!ed.empty()) {
            const auto candidate = std::filesystem::u8path(ed) / path;
            if (std::filesystem::exists(candidate / "developer.nl", ec)) {
                return candidate.u8string();
            }
        }
    }
    return configured;
}

std::string resolve_web_asset() {
    std::vector<std::filesystem::path> candidates;
    const std::string ed = exe_dir();
    if (!ed.empty()) {
        candidates.push_back(std::filesystem::u8path(ed) / "web" /
                             "blueprint.html");
    }
    std::error_code ec;
    candidates.push_back(std::filesystem::current_path(ec) / "web" /
                         "blueprint.html");
    for (const auto & candidate : candidates) {
        if (std::filesystem::exists(candidate, ec)) {
            return candidate.u8string();
        }
    }
    return candidates.empty() ? std::string()
                              : candidates.front().u8string();
}

bool file_exists(const std::string & path) {
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::u8path(path), ec);
}

} // namespace

struct ConsoleWeb::Impl {
    ConsoleWebDeps deps;
    EndpointRuntime endpoint_rt;
    std::unique_ptr<BlueprintStore> store;
    std::unique_ptr<BlueprintServer> server;
    std::string html_path;
    std::string url_;
    std::mutex mu;

    explicit Impl(ConsoleWebDeps d)
        : deps(std::move(d)),
          html_path(resolve_web_asset()) {
        const std::string repo =
            deps.repo_dir.empty() ? std::string(".") : deps.repo_dir;
        const std::filesystem::path repo_path = std::filesystem::u8path(repo);
        std::string run_dir =
            (repo_path / ".turbo-agent" / "duel").u8string();
        const std::string script_dir = resolve_script_dir(deps.script_dir);
        store = std::make_unique<BlueprintStore>(run_dir, script_dir, 0);
        std::string err;
        store->load(err);
        store->set_builtin("repo", repo);
        store->set_builtin("mainline", "refs/heads/ta/main");

        endpoint_rt.manager = deps.slot_manager;
        endpoint_rt.config_path = deps.endpoints_config_path;
        if (endpoint_rt.config_path.empty()) {
            endpoint_rt.config_path =
                (repo_path / ".turbo-agent" / "endpoints.json").u8string();
        }
        endpoint_rt.has_config_file = file_exists(endpoint_rt.config_path);
    }

    nlohmann::json composite_state() {
        nlohmann::json base = nlohmann::json::object();
        bool got_duel = false;
        if (deps.duel_state) {
            try {
                nlohmann::json d = deps.duel_state();
                if (d.is_object() && !d.empty()) {
                    base = std::move(d);
                    got_duel = true;
                }
            } catch (...) {
            }
        }
        if (!got_duel) {
            base = {
                {"mode", "console"},
                {"repo", deps.repo_dir},
                {"mainline_ref", "refs/heads/ta/main"},
                {"mainline_commit", ""},
                {"nodes", store ? store->nodes_json()
                                : nlohmann::json::array()},
                {"assistant", nlohmann::json::object()},
                {"pair", nlohmann::json::object()},
                {"pending", ""},
                {"round", 0},
                {"task", ""},
                {"agents", nlohmann::json::array()},
                {"slots", nlohmann::json::array()},
            };
            if (deps.slot_manager) {
                base["endpoints"] = deps.slot_manager->to_json();
            }
        }
        if (deps.console_state) {
            try {
                base["console"] = deps.console_state();
            } catch (const std::exception & e) {
                base["console"] = {{"error", e.what()}};
            } catch (...) {
                base["console"] = {{"error", "console state unavailable"}};
            }
        }
        return base;
    }

    void sync_slots() {
        if (deps.sync_endpoint_slots) {
            try {
                deps.sync_endpoint_slots();
            } catch (...) {
            }
        }
    }

    void build_server() {
        server = std::make_unique<BlueprintServer>(
            [this]() { return composite_state(); },
            [this](const nlohmann::json & req, std::string & e) {
                return store && store->add_node(req, e);
            },
            [this](const std::string & id, const nlohmann::json & req,
                   std::string & e) {
                return store && store->update_node(id, req, e);
            },
            [this](const std::string & id, std::string & e) {
                if (!store || !store->remove_node(id, e)) return false;
                if (deps.on_node_removed) {
                    try {
                        deps.on_node_removed(id);
                    } catch (...) {
                    }
                }
                return true;
            },
            html_path);
        server->set_store(store.get());
        server->set_endpoints_provider([this]() {
            return deps.slot_manager
                       ? deps.slot_manager->to_json()
                       : nlohmann::json{{"tiers", nlohmann::json::array()},
                                        {"endpoints", nlohmann::json::array()},
                                        {"local", ""}};
        });
        server->set_endpoint_save([this](const nlohmann::json & req) {
            nlohmann::json res = save_endpoint_from_ui(endpoint_rt, req);
            if (res.value("ok", false)) {
                sync_slots();
                if (deps.slot_manager) {
                    res["endpoints"] = deps.slot_manager->to_json();
                }
            }
            return res;
        });
        server->set_endpoint_delete([this](const nlohmann::json & req) {
            std::string id;
            if (req.is_object() && req.contains("id") &&
                req["id"].is_string()) {
                id = req["id"].get<std::string>();
            }
            nlohmann::json res = delete_endpoint_from_ui(endpoint_rt, id);
            if (res.value("ok", false)) {
                sync_slots();
                if (deps.slot_manager) {
                    res["endpoints"] = deps.slot_manager->to_json();
                }
            }
            return res;
        });
        server->set_endpoint_probe([this](const nlohmann::json & req) {
            nlohmann::json res = probe_endpoints_for_ui(endpoint_rt, req);
            if (res.value("ok", false)) {
                sync_slots();
                if (deps.slot_manager) {
                    res["endpoints"] = deps.slot_manager->to_json();
                }
            }
            return res;
        });
        server->set_local_control([this](const nlohmann::json & req) {
            nlohmann::json res = local_control_for_ui(endpoint_rt, req);
            sync_slots();
            if (deps.slot_manager) {
                res["endpoints"] = deps.slot_manager->to_json();
            }
            return res;
        });
    }
};

ConsoleWeb::ConsoleWeb(ConsoleWebDeps deps)
    : impl_(std::make_unique<Impl>(std::move(deps))) {}
ConsoleWeb::~ConsoleWeb() { stop(); }

bool ConsoleWeb::ensure_started(std::string & url, std::string & err) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->server && impl_->server->running()) {
        url = impl_->server->url();
        err.clear();
        return true;
    }
    if (!impl_->server) {
        impl_->build_server();
    }
    if (!impl_->server->start("127.0.0.1", err)) {
        return false;
    }
    impl_->url_ = impl_->server->url();
    url = impl_->url_;
    return true;
}

bool ConsoleWeb::running() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->server && impl_->server->running();
}

std::string ConsoleWeb::url() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->server && impl_->server->running()
               ? impl_->server->url()
               : std::string();
}

void ConsoleWeb::stop() {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->server) impl_->server->stop();
}

void ConsoleWeb::on_event(const nlohmann::json & event) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->server) impl_->server->on_event(event);
}

void ConsoleWeb::reset_live() {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->server) impl_->server->reset_live();
}

BlueprintStore * ConsoleWeb::store() { return impl_->store.get(); }

} // namespace app

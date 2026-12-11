#include "say_runtime.h"

#include "nlsay/NLSay.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace say {
namespace {

using NL::Value;

// Detects recursive agent calls on the same thread (A -> B -> A) while still
// allowing different agents to call each other. Cross-thread calls are
// serialized by AgentState::mu instead.
thread_local std::vector<std::string> g_run_stack;

nlohmann::json value_to_json(const Value & v) {
    switch (v.type) {
    case Value::Type::NONE: return nullptr;
    case Value::Type::INT: return v.asInt64();
    case Value::Type::DOUBLE: return v.asDouble();
    case Value::Type::STRING: return v.asString();
    case Value::Type::ARRAY: {
        nlohmann::json out = nlohmann::json::array();
        for (const auto & item : v.array()) out.push_back(value_to_json(item));
        return out;
    }
    case Value::Type::MAP: {
        nlohmann::json out = nlohmann::json::object();
        for (const auto & [key, item] : v.map()) out[key] = value_to_json(item);
        return out;
    }
    }
    return nullptr;
}

Value json_to_value(const nlohmann::json & j) {
    if (j.is_null()) return Value();
    if (j.is_boolean()) return Value(j.get<bool>());
    if (j.is_number_integer()) return Value(j.get<int64_t>());
    if (j.is_number_float()) return Value(j.get<double>());
    if (j.is_string()) return Value(j.get<std::string>());
    if (j.is_array()) {
        Value::Array arr;
        for (const auto & item : j) arr.push_back(json_to_value(item));
        return Value(std::move(arr));
    }
    if (j.is_object()) {
        Value::Map map;
        for (auto it = j.begin(); it != j.end(); ++it) {
            map[it.key()] = json_to_value(it.value());
        }
        return Value(std::move(map));
    }
    return Value();
}

std::string arg_string(const std::vector<Value> & args, size_t index) {
    return index < args.size() ? args[index].asString() : std::string();
}

std::string read_file(const std::string & path, std::string & err) {
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in) {
        err = "cannot read script: " + path;
        return {};
    }
    std::string text((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    err.clear();
    return text;
}

} // namespace

struct Runtime::Impl {
    struct SlotState {
        std::string id;
        std::string kind;
        SlotRunner runner;
        bool busy = false;
    };

    struct AgentState {
        explicit AgentState(std::string agent_id)
            : id(std::move(agent_id)), env(id, ""), script(id, &env) {}

        std::string id;
        std::string path;
        std::string source;
        std::string preferred_slot;
        std::string last_error;
        NL::BasicEnvironment env;
        NL::Script script;
        std::mutex mu;
        std::filesystem::file_time_type mtime{};
        bool has_mtime = false;
    };

    struct Lease {
        Impl * self = nullptr;
        size_t index = 0;
        ~Lease() {
            if (self) self->release(index);
        }
    };

    mutable std::mutex mu;
    std::map<std::string, std::unique_ptr<AgentState>> agents;

    std::mutex slot_mu;
    std::condition_variable slot_cv;
    std::vector<SlotState> slots;

    std::mutex sink_mu;
    std::function<void(const nlohmann::json &)> sink;
    std::atomic<bool> cancelled_{false};

    Lease acquire(const std::string & preferred) {
        std::unique_lock<std::mutex> lock(slot_mu);
        while (true) {
            if (cancelled_.load()) {
                throw std::runtime_error("say runtime cancelled");
            }
            bool any_match = false;
            for (size_t i = 0; i < slots.size(); ++i) {
                SlotState & slot = slots[i];
                if (!preferred.empty() && slot.id != preferred) continue;
                any_match = true;
                if (!slot.busy) {
                    slot.busy = true;
                    return Lease{this, i};
                }
            }
            if (!any_match) {
                throw std::runtime_error(preferred.empty()
                    ? "say runtime has no execution slot"
                    : "say runtime has no slot named '" + preferred + "'");
            }
            slot_cv.wait(lock);
        }
    }

    void release(size_t index) {
        std::lock_guard<std::mutex> lock(slot_mu);
        if (index < slots.size()) {
            slots[index].busy = false;
            slot_cv.notify_all();
        }
    }

    void emit(const nlohmann::json & event) {
        std::function<void(const nlohmann::json &)> copy;
        {
            std::lock_guard<std::mutex> lock(sink_mu);
            copy = sink;
        }
        if (copy) {
            try {
                copy(event);
            } catch (...) {
                // a display sink must not break the script runtime
            }
        }
    }

    NL::Value run_slot(const std::string & agent_id, const std::string & preferred,
                       const std::string & prompt) {
        Lease lease = acquire(preferred);
        std::string err;
        std::string out;
        try {
            out = slots[lease.index].runner(prompt, err);
        } catch (const std::exception & e) {
            err = e.what();
        } catch (...) {
            err = "slot runner failed";
        }
        if (cancelled_.load()) {
            throw std::runtime_error("say runtime cancelled");
        }
        if (!err.empty()) {
            throw std::runtime_error("slot '" + slots[lease.index].id + "': " + err);
        }
        emit({
            {"type", "slot_result"},
            {"agent_id", agent_id},
            {"slot_id", slots[lease.index].id},
            {"prompt", prompt},
            {"result", out},
        });
        return NL::Value(out);
    }

    void bind(NL::Script & script, AgentState & state) {
        const std::string agent_id = state.id;
        const std::string preferred = state.preferred_slot;
        script.bind("agent_task", [this, agent_id, preferred](
                                      NL::RuntimeInspector &,
                                      const std::vector<Value> & args) {
            return run_slot(agent_id, preferred, arg_string(args, 0));
        });
        script.bind("call_agent", [this](NL::RuntimeInspector &,
                                         const std::vector<Value> & args) {
            if (args.size() < 2) {
                throw std::runtime_error(
                    "call_agent(agent_id, prompt) needs two arguments");
            }
            return Value(run_agent(args[0].asString(), args[1].asString()));
        });
        script.bind("slot_run", [this, agent_id](NL::RuntimeInspector &,
                                                 const std::vector<Value> & args) {
            if (args.size() >= 2) {
                return run_slot(agent_id, args[0].asString(), args[1].asString());
            }
            return run_slot(agent_id, "", arg_string(args, 0));
        });
        script.bind("slot_list", [this](NL::RuntimeInspector &,
                                        const std::vector<Value> &) {
            Value::Array out;
            std::lock_guard<std::mutex> lock(slot_mu);
            for (const auto & slot : slots) out.emplace_back(slot.id);
            return Value(std::move(out));
        });
        script.bind("emit", [this, agent_id](NL::RuntimeInspector &,
                                             const std::vector<Value> & args) {
            nlohmann::json event = {
                {"type", arg_string(args, 0)},
                {"agent_id", agent_id},
            };
            if (args.size() >= 2) event["payload"] = value_to_json(args[1]);
            emit(event);
            return Value(0);
        });
        script.bind("log", [this, agent_id](NL::RuntimeInspector &,
                                            const std::vector<Value> & args) {
            emit({{"type", "log"}, {"agent_id", agent_id},
                  {"text", arg_string(args, 0)}});
            return Value(0);
        });
        script.bind("cancelled", [this](NL::RuntimeInspector &,
                                        const std::vector<Value> &) {
            return Value(cancelled_.load());
        });
    }

    bool load_agent_locked(AgentState & state, const std::string & source,
                           std::string & err) {
        try {
            if (state.script.isSuspended()) {
                err = "cannot reload a suspended script";
                return false;
            }
            state.script.load(source);
            state.source = source;
            state.last_error.clear();
            err.clear();
            return true;
        } catch (const std::exception & e) {
            err = e.what();
            state.last_error = err;
            return false;
        }
    }

    void reload_if_changed(AgentState & state) {
        if (state.path.empty()) return;
        std::error_code ec;
        const auto mtime = std::filesystem::last_write_time(
            std::filesystem::u8path(state.path), ec);
        if (ec) return;
        if (state.has_mtime && mtime == state.mtime) return;
        std::string read_err;
        const std::string source = read_file(state.path, read_err);
        if (!read_err.empty()) {
            state.last_error = read_err;
            emit({{"type", "script_error"}, {"agent_id", state.id},
                  {"error", read_err}});
            return;
        }
        std::string load_err;
        if (!load_agent_locked(state, source, load_err)) {
            emit({{"type", "script_error"}, {"agent_id", state.id},
                  {"error", load_err}});
            return;
        }
        state.mtime = mtime;
        state.has_mtime = true;
        emit({{"type", "script_reloaded"}, {"agent_id", state.id},
              {"path", state.path}});
    }

    std::string run_agent(const std::string & id, const std::string & prompt) {
        if (std::find(g_run_stack.begin(), g_run_stack.end(), id) !=
            g_run_stack.end()) {
            throw std::runtime_error("recursive agent call: " + id);
        }
        std::shared_ptr<AgentState> state;
        {
            std::lock_guard<std::mutex> lock(mu);
            const auto it = agents.find(id);
            if (it == agents.end()) {
                throw std::runtime_error("unknown say agent: " + id);
            }
            state = std::shared_ptr<AgentState>(it->second.get(),
                                                [](AgentState *) {});
        }

        g_run_stack.push_back(id);
        struct StackGuard {
            std::vector<std::string> & stack;
            ~StackGuard() { stack.pop_back(); }
        } guard{g_run_stack};
        std::lock_guard<std::mutex> agent_lock(state->mu);
        reload_if_changed(*state);
        if (cancelled_.load()) {
            throw std::runtime_error("say agent cancelled: " + id);
        }

        try {
            const Value result = state->script.run({Value(prompt)});
            switch (result.type) {
            case Value::Type::NONE: return {};
            case Value::Type::STRING: return result.asString();
            case Value::Type::ARRAY:
            case Value::Type::MAP: return value_to_json(result).dump();
            default: return result.asString();
            }
        } catch (const std::exception & e) {
            throw std::runtime_error("say agent '" + id + "': " + e.what());
        }
    }
};

Runtime::Runtime() : impl_(std::make_unique<Impl>()) {}
Runtime::~Runtime() = default;

void Runtime::add_slot(std::string id, std::string kind, SlotRunner runner) {
    if (id.empty() || !runner) return;
    std::lock_guard<std::mutex> lock(impl_->slot_mu);
    for (auto & slot : impl_->slots) {
        if (slot.id == id) {
            slot.kind = std::move(kind);
            slot.runner = std::move(runner);
            slot.busy = false;
            impl_->slot_cv.notify_all();
            return;
        }
    }
    impl_->slots.push_back({std::move(id), std::move(kind), std::move(runner), false});
    impl_->slot_cv.notify_all();
}

std::vector<SlotInfo> Runtime::slots() const {
    std::lock_guard<std::mutex> lock(impl_->slot_mu);
    std::vector<SlotInfo> out;
    out.reserve(impl_->slots.size());
    for (const auto & slot : impl_->slots) out.push_back({slot.id, slot.kind});
    return out;
}

bool Runtime::add_agent(std::string id, std::string source, std::string path,
                        std::string & err, std::string preferred_slot) {
    if (id.empty()) {
        err = "agent id is required";
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->agents.count(id)) {
        err = "agent already exists: " + id;
        return false;
    }
    auto state = std::make_unique<Impl::AgentState>(id);
    state->path = path;
    state->preferred_slot = std::move(preferred_slot);
    if (source.empty() && !path.empty()) {
        std::string read_err;
        source = read_file(path, read_err);
        if (!read_err.empty()) {
            err = read_err;
            return false;
        }
    }
    if (source.empty()) {
        err = "agent script is empty";
        return false;
    }
    impl_->bind(state->script, *state);
    if (!impl_->load_agent_locked(*state, source, err)) {
        return false;
    }
    if (!path.empty()) {
        std::error_code ec;
        state->mtime = std::filesystem::last_write_time(
            std::filesystem::u8path(path), ec);
        state->has_mtime = !ec;
    }
    impl_->agents.emplace(std::move(id), std::move(state));
    return true;
}

bool Runtime::reload_agent(const std::string & id, const std::string & source,
                           std::string & err) {
    std::lock_guard<std::mutex> map_lock(impl_->mu);
    const auto it = impl_->agents.find(id);
    if (it == impl_->agents.end()) {
        err = "unknown agent: " + id;
        return false;
    }
    std::lock_guard<std::mutex> agent_lock(it->second->mu);
    return impl_->load_agent_locked(*it->second, source, err);
}

bool Runtime::reload_agent_file(const std::string & id, std::string & err) {
    std::string path;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        const auto it = impl_->agents.find(id);
        if (it == impl_->agents.end()) {
            err = "unknown agent: " + id;
            return false;
        }
        path = it->second->path;
    }
    if (path.empty()) {
        err = "agent has no script path: " + id;
        return false;
    }
    std::string read_err;
    const std::string source = read_file(path, read_err);
    if (!read_err.empty()) {
        err = read_err;
        return false;
    }
    return reload_agent(id, source, err);
}

bool Runtime::has_agent(const std::string & id) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->agents.count(id) != 0;
}

std::vector<std::string> Runtime::agents() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    std::vector<std::string> out;
    out.reserve(impl_->agents.size());
    for (const auto & kv : impl_->agents) out.push_back(kv.first);
    return out;
}

std::string Runtime::run_agent(const std::string & id, const std::string & prompt) {
    std::shared_ptr<Impl::AgentState> state;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        const auto it = impl_->agents.find(id);
        if (it == impl_->agents.end()) {
            throw std::runtime_error("unknown say agent: " + id);
        }
        // AgentState is owned by the map; keep the lock only for lookup.
        state = std::shared_ptr<Impl::AgentState>(it->second.get(), [](Impl::AgentState *) {});
    }

    std::lock_guard<std::mutex> agent_lock(state->mu);
    impl_->reload_if_changed(*state);
    if (impl_->cancelled_.load()) {
        throw std::runtime_error("say agent cancelled: " + id);
    }

    try {
        const Value result = state->script.run({Value(prompt)});
        switch (result.type) {
        case Value::Type::NONE: return {};
        case Value::Type::STRING: return result.asString();
        case Value::Type::ARRAY:
        case Value::Type::MAP: return value_to_json(result).dump();
        default: return result.asString();
        }
    } catch (const std::exception & e) {
        throw std::runtime_error("say agent '" + id + "': " + e.what());
    }
}

void Runtime::set_event_sink(std::function<void(const nlohmann::json &)> sink) {
    std::lock_guard<std::mutex> lock(impl_->sink_mu);
    impl_->sink = std::move(sink);
}

void Runtime::cancel() {
    impl_->cancelled_.store(true);
    impl_->slot_cv.notify_all();
}

void Runtime::reset_cancel() {
    impl_->cancelled_.store(false);
}

bool Runtime::cancelled() const {
    return impl_->cancelled_.load();
}

} // namespace say

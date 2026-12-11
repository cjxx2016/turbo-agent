#include "say_runtime.h"

#include "nlsay/NLSay.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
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
        std::string owner;
        int priority = 0;
        bool reclaim_requested = false;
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
        std::map<std::string, std::unique_ptr<NL::BasicEnvironment>> contexts;
        std::string active_context = "default";
        NL::Script script;
        std::mutex mu;
        std::filesystem::file_time_type mtime{};
        bool has_mtime = false;
    };

    struct Lease {
        Impl * self = nullptr;
        size_t index = 0;
        std::string owner;
        ~Lease() {
            if (self) self->release(index, owner);
        }
    };

    mutable std::mutex mu;
    std::map<std::string, std::unique_ptr<AgentState>> agents;

    // Agents that are targets of a parallel_agents batch (plus the joining
    // caller chain). A nested script call into any of them would block on a
    // mutex held by a thread that is waiting in join(), so it is rejected.
    std::mutex join_mu;
    std::set<std::string> joining;

    std::mutex slot_mu;
    std::condition_variable slot_cv;
    std::vector<SlotState> slots;

    std::mutex sink_mu;
    std::function<void(const nlohmann::json &)> sink;
    std::mutex host_mu;
    std::map<std::string, HostJson> hosts;
    std::atomic<bool> cancelled_{false};

    size_t acquire_index(const std::string & preferred, const std::string & owner,
                         int priority, bool strict = false) {
        std::unique_lock<std::mutex> lock(slot_mu);
        while (true) {
            if (cancelled_.load()) {
                throw std::runtime_error("say runtime cancelled");
            }
            bool any_match = false;
            std::vector<std::string> reclaim;
            auto try_claim = [&](size_t i) -> bool {
                SlotState & slot = slots[i];
                any_match = true;
                if (!slot.busy) {
                    slot.busy = true;
                    slot.owner = owner;
                    slot.priority = priority;
                    slot.reclaim_requested = false;
                    return true;
                }
                if (priority > slot.priority && !slot.reclaim_requested) {
                    slot.reclaim_requested = true;
                    reclaim.push_back(slot.id);
                }
                return false;
            };

            // Pass 1: the preferred slot (or every slot when none is set).
            for (size_t i = 0; i < slots.size(); ++i) {
                if (!preferred.empty() && slots[i].id != preferred) continue;
                if (try_claim(i)) return i;
            }
            // Pass 2: preferred is only an affinity hint. An agent may run on
            // any other free slot when its preferred slot is busy, so agents
            // and slots do not have to be 1:1.
            if (!strict && !preferred.empty()) {
                for (size_t i = 0; i < slots.size(); ++i) {
                    if (slots[i].id == preferred) continue;
                    if (try_claim(i)) return i;
                }
            }
            if (!any_match) {
                throw std::runtime_error(preferred.empty()
                    ? "say runtime has no execution slot"
                    : "say runtime has no slot named '" + preferred + "'");
            }
            if (!reclaim.empty()) {
                lock.unlock();
                for (const auto & id : reclaim) {
                    emit({{"type", "slot_reclaim_requested"},
                          {"slot_id", id}, {"requested_by", owner},
                          {"priority", priority}});
                }
                lock.lock();
            }
            slot_cv.wait(lock);
        }
    }

    Lease acquire(const std::string & preferred, const std::string & owner,
                  int priority, bool strict = false) {
        const size_t index = acquire_index(preferred, owner, priority, strict);
        return Lease{this, index, owner};
    }

    void release(size_t index, const std::string & owner) {
        std::lock_guard<std::mutex> lock(slot_mu);
        if (index >= slots.size()) return;
        SlotState & slot = slots[index];
        if (!slot.owner.empty() && slot.owner != owner) return;
        slot.busy = false;
        slot.owner.clear();
        slot.priority = 0;
        slot.reclaim_requested = false;
        slot_cv.notify_all();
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

    NL::Value run_slot(const std::string & agent_id, const std::string & context,
                       const std::string & preferred, const std::string & prompt,
                       bool strict = false) {
        Lease lease = acquire(preferred, agent_id, 0, strict);
        const std::string slot_id = slots[lease.index].id;
        emit({
            {"type", "slot_start"},
            {"agent_id", agent_id},
            {"context", context},
            {"slot_id", slot_id},
        });
        std::string err;
        std::string out;
        try {
            out = slots[lease.index].runner(agent_id, context, prompt, err);
        } catch (const std::exception & e) {
            err = e.what();
        } catch (...) {
            err = "slot runner failed";
        }
        if (cancelled_.load()) {
            throw std::runtime_error("say runtime cancelled");
        }
        if (!err.empty()) {
            throw std::runtime_error("slot '" + slot_id + "': " + err);
        }
        emit({
            {"type", "slot_result"},
            {"agent_id", agent_id},
            {"context", context},
            {"slot_id", slot_id},
            {"prompt", prompt},
            {"result", out},
        });
        return NL::Value(out);
    }

    // Runs on a slot already held by this agent. If the slot was reclaimed by
    // a higher-priority request during the reply, it is released immediately
    // after the reply so the next use must acquire again.
    NL::Value run_held(const std::string & agent_id, const std::string & context,
                       const std::string & slot_id, const std::string & prompt) {
        SlotRunner runner;
        size_t index = SIZE_MAX;
        {
            std::lock_guard<std::mutex> lock(slot_mu);
            for (size_t i = 0; i < slots.size(); ++i) {
                if (slots[i].id == slot_id && slots[i].busy &&
                    slots[i].owner == agent_id) {
                    index = i;
                    runner = slots[i].runner;
                    break;
                }
            }
        }
        if (index == SIZE_MAX) {
            // The script named this slot explicitly: no affinity fallback.
            return run_slot(agent_id, context, slot_id, prompt, true);
        }

        emit({
            {"type", "slot_start"},
            {"agent_id", agent_id},
            {"context", context},
            {"slot_id", slot_id},
        });
        std::string err;
        std::string out;
        try {
            out = runner(agent_id, context, prompt, err);
        } catch (const std::exception & e) {
            err = e.what();
        } catch (...) {
            err = "slot runner failed";
        }
        if (cancelled_.load()) {
            release(index, agent_id);
            throw std::runtime_error("say runtime cancelled");
        }
        if (!err.empty()) {
            release(index, agent_id);
            throw std::runtime_error("slot '" + slot_id + "': " + err);
        }

        bool reclaim = false;
        {
            std::lock_guard<std::mutex> lock(slot_mu);
            reclaim = index < slots.size() && slots[index].busy &&
                      slots[index].owner == agent_id &&
                      slots[index].reclaim_requested;
        }
        emit({
            {"type", "slot_result"},
            {"agent_id", agent_id},
            {"context", context},
            {"slot_id", slot_id},
            {"prompt", prompt},
            {"result", out},
        });
        if (reclaim) {
            release(index, agent_id);
            emit({{"type", "slot_reclaimed"},
                  {"agent_id", agent_id}, {"slot_id", slot_id}});
        }
        return NL::Value(out);
    }

    void bind(NL::Script & script, AgentState & state) {
        const std::string agent_id = state.id;
        const std::string preferred = state.preferred_slot;
        script.bind("agent_task", [this, &state, agent_id, preferred](
                                      NL::RuntimeInspector &,
                                      const std::vector<Value> & args) {
            return run_slot(agent_id, state.active_context, preferred,
                            arg_string(args, 0));
        });
        script.bind("call_agent", [this](NL::RuntimeInspector &,
                                         const std::vector<Value> & args) {
            if (args.size() < 2) {
                throw std::runtime_error(
                    "call_agent(agent_id, prompt) needs two arguments");
            }
            return Value(run_agent(args[0].asString(), args[1].asString()));
        });
        script.bind("call_agent_safe", [this](NL::RuntimeInspector &,
                                              const std::vector<Value> & args) {
            if (args.size() < 2) {
                throw std::runtime_error(
                    "call_agent_safe(agent_id, prompt) needs two arguments");
            }
            Value::Map result;
            try {
                result["ok"] = Value(true);
                result["text"] =
                    Value(run_agent(args[0].asString(), args[1].asString()));
            } catch (const std::exception & e) {
                result["ok"] = Value(false);
                result["text"] = Value();
                result["error"] = Value(std::string(e.what()));
            }
            return Value(std::move(result));
        });
        script.bind("parallel_agents", [this](NL::RuntimeInspector &,
                                              const std::vector<Value> & args) {
            if (args.size() < 2 || args[0].type != Value::Type::ARRAY ||
                args[1].type != Value::Type::ARRAY) {
                throw std::runtime_error(
                    "parallel_agents(agent_ids, prompts) needs two arrays");
            }
            const auto & ids = args[0].array();
            const auto & prompts = args[1].array();
            const size_t count = std::min(ids.size(), prompts.size());
            std::vector<std::string> id_values;
            id_values.reserve(count);
            std::set<std::string> unique;
            for (size_t i = 0; i < count; ++i) {
                const std::string id = ids[i].asString();
                if (id.empty()) {
                    throw std::runtime_error("parallel_agents has an empty id");
                }
                if (!unique.insert(id).second) {
                    throw std::runtime_error(
                        "parallel_agents has a duplicate id: " + id);
                }
                if (std::find(g_run_stack.begin(), g_run_stack.end(), id) !=
                    g_run_stack.end()) {
                    throw std::runtime_error(
                        "parallel_agents cannot target a running agent: " + id);
                }
                id_values.push_back(id);
            }

            // The caller chain and every target are busy for the duration of
            // the batch. A nested call into any of them would block on a mutex
            // whose owner is waiting in join(), so reject it.
            std::vector<std::string> marks = g_run_stack;
            marks.insert(marks.end(), id_values.begin(), id_values.end());
            {
                std::lock_guard<std::mutex> lock(join_mu);
                for (const auto & id : marks) joining.insert(id);
            }
            struct JoinMark {
                Impl * self;
                std::vector<std::string> ids;
                ~JoinMark() {
                    std::lock_guard<std::mutex> lock(self->join_mu);
                    for (const auto & id : ids) self->joining.erase(id);
                }
            } mark{this, marks};

            struct Outcome {
                bool ok = false;
                size_t seq = 0;
                std::string text;
                std::string error;
            };
            std::vector<Outcome> outcomes(count);
            std::atomic<size_t> done_seq{0};
            std::vector<std::thread> workers;
            workers.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                workers.emplace_back([this, &outcomes, &done_seq, &id_values,
                                      &prompts, i] {
                    try {
                        outcomes[i].text = run_agent_internal(
                            id_values[i], prompts[i].asString(), true);
                        outcomes[i].ok = true;
                    } catch (const std::exception & e) {
                        outcomes[i].error = e.what();
                    } catch (...) {
                        outcomes[i].error = "parallel agent call failed";
                    }
                    outcomes[i].seq = done_seq.fetch_add(1);
                });
            }
            for (auto & worker : workers) worker.join();

            // Completion order is the pairing order used by the assistant:
            // the first two agents to finish review each other, the odd one
            // waits for the next completion.
            std::vector<size_t> order(count);
            for (size_t i = 0; i < count; ++i) order[i] = i;
            std::sort(order.begin(), order.end(),
                      [&outcomes](size_t a, size_t b) {
                          return outcomes[a].seq < outcomes[b].seq;
                      });
            Value::Array out;
            out.reserve(count);
            for (size_t index : order) {
                Value::Map item;
                item["agent"] = Value(id_values[index]);
                item["ok"] = Value(outcomes[index].ok);
                item["text"] = Value(outcomes[index].text);
                item["error"] = Value(outcomes[index].error);
                out.emplace_back(std::move(item));
            }
            return Value(std::move(out));
        });
        script.bind("slot_run", [this, &state, agent_id](
                                    NL::RuntimeInspector &,
                                    const std::vector<Value> & args) {
            if (args.size() >= 2) {
                return run_held(agent_id, state.active_context,
                                args[0].asString(), args[1].asString());
            }
            return run_slot(agent_id, state.active_context, "",
                            arg_string(args, 0));
        });
        script.bind("slot_acquire", [this, agent_id, preferred](
                                        NL::RuntimeInspector &,
                                        const std::vector<Value> & args) {
            const int priority = args.empty() ? 0 : args[0].asInt();
            const size_t index = acquire_index(preferred, agent_id, priority);
            std::string id;
            {
                std::lock_guard<std::mutex> lock(slot_mu);
                if (index < slots.size()) id = slots[index].id;
            }
            return Value(id);
        });
        script.bind("slot_release", [this, agent_id](NL::RuntimeInspector &,
                                                     const std::vector<Value> & args) {
            if (args.empty()) return Value(false);
            const std::string id = args[0].asString();
            bool ok = false;
            std::lock_guard<std::mutex> lock(slot_mu);
            for (size_t i = 0; i < slots.size(); ++i) {
                if (slots[i].id == id && slots[i].busy &&
                    slots[i].owner == agent_id) {
                    slots[i].busy = false;
                    slots[i].owner.clear();
                    slots[i].priority = 0;
                    slots[i].reclaim_requested = false;
                    slot_cv.notify_all();
                    ok = true;
                    break;
                }
            }
            return Value(ok);
        });
        script.bind("slot_valid", [this, agent_id](NL::RuntimeInspector &,
                                                   const std::vector<Value> & args) {
            if (args.empty()) return Value(false);
            const std::string id = args[0].asString();
            std::lock_guard<std::mutex> lock(slot_mu);
            for (const auto & slot : slots) {
                if (slot.id == id) {
                    return Value(slot.busy && slot.owner == agent_id &&
                                 !slot.reclaim_requested);
                }
            }
            return Value(false);
        });
        script.bind("agent_create", [this](NL::RuntimeInspector &,
                                           const std::vector<Value> & args) {
            if (args.size() < 2) {
                throw std::runtime_error(
                    "agent_create(agent_id, script_source[, preferred_slot])");
            }
            const std::string preferred = args.size() >= 3
                ? args[2].asString() : std::string();
            std::string err;
            const bool ok = add_agent(args[0].asString(), args[1].asString(),
                                      "", err, preferred);
            if (!ok) emit({{"type", "agent_create_error"},
                           {"agent_id", args[0].asString()}, {"error", err}});
            return Value(ok);
        });
        script.bind("agent_list", [this](NL::RuntimeInspector &,
                                         const std::vector<Value> &) {
            Value::Array out;
            std::lock_guard<std::mutex> lock(mu);
            for (const auto & kv : agents) out.emplace_back(kv.first);
            return Value(std::move(out));
        });
        script.bind("agent_has", [this](NL::RuntimeInspector &,
                                        const std::vector<Value> & args) {
            if (args.empty()) return Value(false);
            std::lock_guard<std::mutex> lock(mu);
            return Value(agents.count(args[0].asString()) != 0);
        });
        script.bind("agent_reload", [this](NL::RuntimeInspector &,
                                           const std::vector<Value> & args) {
            if (args.size() < 2) return Value(false);
            std::string err;
            const bool ok = reload_agent(args[0].asString(), args[1].asString(), err);
            if (!ok) emit({{"type", "agent_reload_error"},
                           {"agent_id", args[0].asString()}, {"error", err}});
            return Value(ok);
        });
        script.bind("slot_list", [this](NL::RuntimeInspector &,
                                        const std::vector<Value> &) {
            Value::Array out;
            std::lock_guard<std::mutex> lock(slot_mu);
            for (const auto & slot : slots) out.emplace_back(slot.id);
            return Value(std::move(out));
        });
        script.bind("host_call", [this](NL::RuntimeInspector &,
                                        const std::vector<Value> & args) {
            if (args.empty()) {
                throw std::runtime_error("host_call needs a function name");
            }
            const std::string name = args[0].asString();
            HostJson fn;
            {
                std::lock_guard<std::mutex> lock(host_mu);
                const auto it = hosts.find(name);
                if (it != hosts.end()) fn = it->second;
            }
            if (!fn) {
                throw std::runtime_error("unknown host function: " + name);
            }
            nlohmann::json argv = nlohmann::json::array();
            for (size_t i = 1; i < args.size(); ++i) argv.push_back(value_to_json(args[i]));
            return json_to_value(fn(argv));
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
        script.bind("sleep_ms", [](NL::RuntimeInspector &,
                                   const std::vector<Value> & args) {
            const int ms = args.empty() ? 0 : args[0].asInt();
            if (ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            }
            return Value(0);
        });
        script.bind("context_create", [&state](NL::RuntimeInspector &,
                                               const std::vector<Value> & args) {
            if (args.empty()) return Value(false);
            const std::string name = args[0].asString();
            if (name.empty() || name == "default" ||
                name.find_first_of("/\\") != std::string::npos ||
                state.contexts.count(name)) {
                return Value(false);
            }
            state.contexts[name] = std::make_unique<NL::BasicEnvironment>(name, "");
            return Value(true);
        });
        script.bind("context_switch", [&state, &script](NL::RuntimeInspector &,
                                                        const std::vector<Value> & args) {
            if (args.empty()) return Value(false);
            const std::string name = args[0].asString();
            NL::BasicEnvironment * env = nullptr;
            if (name == "default") env = &state.env;
            else {
                const auto it = state.contexts.find(name);
                if (it != state.contexts.end()) env = it->second.get();
            }
            if (!env) return Value(false);
            script.attachEnvironment(env);
            state.active_context = name;
            return Value(true);
        });
        script.bind("context_list", [&state](NL::RuntimeInspector &,
                                             const std::vector<Value> &) {
            Value::Array out;
            out.emplace_back("default");
            for (const auto & kv : state.contexts) out.emplace_back(kv.first);
            return Value(std::move(out));
        });
        script.bind("context_current", [&state](NL::RuntimeInspector &,
                                                const std::vector<Value> &) {
            return Value(state.active_context);
        });
        script.bind("context_delete", [&state](NL::RuntimeInspector &,
                                               const std::vector<Value> & args) {
            if (args.empty()) return Value(false);
            const std::string name = args[0].asString();
            if (name == "default" || name == state.active_context) return Value(false);
            return Value(state.contexts.erase(name) != 0);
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

    // A host binding that throws unwinds NLSay mid-statement and leaves its
    // persistent Context with leaked scopes/frames. Rebuild the script and
    // Context from the last loaded source so the agent can run again; the
    // BasicEnvironment attributes and named contexts are preserved.
    void reset_script_locked(AgentState & state) {
        state.active_context = "default";
        state.script = NL::Script(state.id, &state.env);
        bind(state.script, state);
        state.script.attachEnvironment(&state.env);
        if (!state.source.empty()) {
            std::string err;
            load_agent_locked(state, state.source, err);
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

    bool add_agent(const std::string & id, const std::string & source_in,
                   const std::string & path, std::string & err,
                   const std::string & preferred) {
        if (id.empty()) {
            err = "agent id is required";
            return false;
        }
        std::lock_guard<std::mutex> lock(mu);
        if (agents.count(id)) {
            err = "agent already exists: " + id;
            return false;
        }
        auto state = std::make_unique<AgentState>(id);
        state->path = path;
        state->preferred_slot = preferred;
        std::string source = source_in;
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
        bind(state->script, *state);
        if (!load_agent_locked(*state, source, err)) {
            return false;
        }
        if (!path.empty()) {
            std::error_code ec;
            state->mtime = std::filesystem::last_write_time(
                std::filesystem::u8path(path), ec);
            state->has_mtime = !ec;
        }
        agents.emplace(id, std::move(state));
        return true;
    }

    bool reload_agent(const std::string & id, const std::string & source,
                      std::string & err) {
        if (std::find(g_run_stack.begin(), g_run_stack.end(), id) !=
            g_run_stack.end()) {
            err = "cannot reload a running agent: " + id;
            return false;
        }
        std::lock_guard<std::mutex> map_lock(mu);
        const auto it = agents.find(id);
        if (it == agents.end()) {
            err = "unknown agent: " + id;
            return false;
        }
        std::lock_guard<std::mutex> agent_lock(it->second->mu);
        return load_agent_locked(*it->second, source, err);
    }

    bool is_joining(const std::string & id) {
        std::lock_guard<std::mutex> lock(join_mu);
        return joining.count(id) != 0;
    }

    std::string run_agent_internal(const std::string & id,
                                   const std::string & prompt,
                                   bool allow_joining) {
        if (std::find(g_run_stack.begin(), g_run_stack.end(), id) !=
            g_run_stack.end()) {
            throw std::runtime_error("recursive agent call: " + id);
        }
        if (!allow_joining && is_joining(id)) {
            throw std::runtime_error(
                "agent is part of a running parallel batch: " + id);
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
            reset_script_locked(*state);
            throw std::runtime_error("say agent '" + id + "': " + e.what());
        }
    }

    std::string run_agent(const std::string & id, const std::string & prompt) {
        return run_agent_internal(id, prompt, false);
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

void Runtime::add_slot(std::string id, std::string kind, SimpleSlotRunner runner) {
    if (!runner) return;
    add_slot(std::move(id), std::move(kind),
             [runner = std::move(runner)](const std::string &,
                                          const std::string &,
                                          const std::string & prompt,
                                          std::string & err) {
                 return runner(prompt, err);
             });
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
    return impl_->add_agent(id, source, path, err, preferred_slot);
}

bool Runtime::reload_agent(const std::string & id, const std::string & source,
                           std::string & err) {
    return impl_->reload_agent(id, source, err);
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
    return impl_->run_agent(id, prompt);
}

void Runtime::set_event_sink(std::function<void(const nlohmann::json &)> sink) {
    std::lock_guard<std::mutex> lock(impl_->sink_mu);
    impl_->sink = std::move(sink);
}

void Runtime::bind_host(std::string name, HostJson fn) {
    if (name.empty() || !fn) return;
    std::lock_guard<std::mutex> lock(impl_->host_mu);
    impl_->hosts[std::move(name)] = std::move(fn);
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

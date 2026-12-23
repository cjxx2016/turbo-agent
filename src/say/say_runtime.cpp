#include "say_runtime.h"

#include "nlsay/NLSay.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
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
        std::string context;
        int priority = 0;
        bool reclaim_requested = false;
        bool active = true;
        bool retiring = false;
        nlohmann::json caps = nlohmann::json::object();
    };

    static bool scalar_equal(const nlohmann::json & a,
                             const nlohmann::json & b) {
        if (a == b) return true;
        auto as_int = [](const nlohmann::json & j, int64_t & out) {
            if (j.is_boolean()) {
                out = j.get<bool>() ? 1 : 0;
                return true;
            }
            if (j.is_number_integer()) {
                out = j.get<int64_t>();
                return true;
            }
            return false;
        };
        int64_t av = 0;
        int64_t bv = 0;
        return as_int(a, av) && as_int(b, bv) && av == bv;
    }

    static bool caps_match(const nlohmann::json & caps,
                           const nlohmann::json & required) {
        if (!required.is_object() || required.empty()) return true;
        if (!caps.is_object()) return false;
        for (auto it = required.begin(); it != required.end(); ++it) {
            const std::string key = it.key();
            if (key.rfind("min_", 0) == 0) {
                const std::string base = key.substr(4);
                if (!caps.contains(base) || !caps[base].is_number() ||
                    !it.value().is_number()) {
                    return false;
                }
                if (caps[base].get<double>() < it.value().get<double>()) {
                    return false;
                }
                continue;
            }
            if (!caps.contains(key) ||
                !scalar_equal(caps[key], it.value())) {
                return false;
            }
        }
        return true;
    }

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
        nlohmann::json required_caps = nlohmann::json::object();
        NL::Script script;
        bool removing = false;
        std::mutex mu;
        std::filesystem::file_time_type mtime{};
        bool has_mtime = false;
        int last_step_line = 0;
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

    // Agents that are targets of a running parallel batch (plus the joining
    // caller chain). Counts allow a nested batch to mark the same caller.
    // A target is unmarked as soon as its own task completes, so it can be
    // reviewed while an odd third task is still running.
    std::mutex join_mu;
    std::map<std::string, int> joining;

    struct ParallelItem {
        bool ok = false;
        std::string agent;
        std::string text;
        std::string error;
    };

    struct ParallelBatch {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<ParallelItem> done;
        size_t remaining = 0;
        bool cancelled = false;
        std::vector<std::thread> workers;
        std::vector<std::string> caller_marks;
        std::vector<std::string> target_marks;
        std::vector<bool> target_done;
        std::vector<bool> target_started;

        ~ParallelBatch() {
            for (auto & worker : workers) {
                if (worker.joinable()) worker.join();
            }
        }
    };

    std::mutex batch_mu;
    std::map<std::string, std::shared_ptr<ParallelBatch>> batches;
    uint64_t next_batch_id = 0;

    std::mutex slot_mu;
    std::condition_variable slot_cv;
    std::vector<SlotState> slots;

    std::mutex sink_mu;
    std::function<void(const nlohmann::json &)> sink;
    std::mutex host_mu;
    std::map<std::string, HostJson> hosts;
    std::atomic<bool> cancelled_{false};

    size_t acquire_index(const std::string & preferred, const std::string & owner,
                         int priority, bool strict = false,
                         const nlohmann::json & required =
                             nlohmann::json::object()) {
        std::unique_lock<std::mutex> lock(slot_mu);
        while (true) {
            if (cancelled_.load()) {
                throw std::runtime_error("say runtime cancelled");
            }
            bool any_match = false;
            std::vector<std::string> reclaim;
            auto try_claim = [&](size_t i) -> bool {
                SlotState & slot = slots[i];
                if (!slot.active || slot.retiring) return false;
                if (!strict && !caps_match(slot.caps, required)) return false;
                any_match = true;
                if (!slot.busy) {
                    slot.busy = true;
                    slot.owner = owner;
                    slot.context.clear();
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
                if (!strict && required.is_object() && !required.empty() &&
                    !preferred.empty()) {
                    throw std::runtime_error(
                        "say runtime has no slot matching preferred '" +
                        preferred + "' and required capabilities " +
                        required.dump());
                }
                if (!strict && required.is_object() && !required.empty()) {
                    throw std::runtime_error(
                        "say runtime has no slot matching required capabilities " +
                        required.dump());
                }
                throw std::runtime_error(preferred.empty()
                    ? "say runtime has no execution slot"
                    : "say runtime has no slot named '" + preferred + "'");
            }
            if (strict && !preferred.empty()) {
                bool preferred_live = false;
                for (const auto & slot : slots) {
                    if (slot.id == preferred && slot.active &&
                        !slot.retiring) {
                        preferred_live = true;
                        break;
                    }
                }
                if (!preferred_live) {
                    throw std::runtime_error("say runtime has no slot named '" +
                                             preferred + "'");
                }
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
                  int priority, bool strict = false,
                  const nlohmann::json & required =
                      nlohmann::json::object()) {
        const size_t index =
            acquire_index(preferred, owner, priority, strict, required);
        return Lease{this, index, owner};
    }

    void release(size_t index, const std::string & owner) {
        std::lock_guard<std::mutex> lock(slot_mu);
        if (index >= slots.size()) return;
        SlotState & slot = slots[index];
        if (!slot.owner.empty() && slot.owner != owner) return;
        slot.busy = false;
        slot.owner.clear();
        slot.context.clear();
        slot.priority = 0;
        slot.reclaim_requested = false;
        slot_cv.notify_all();
    }

    bool remove_slot(const std::string & id, bool drain, std::string & err,
                     const std::string & caller_agent) {
        std::unique_lock<std::mutex> lock(slot_mu);
        const auto it = std::find_if(
            slots.begin(), slots.end(),
            [&](const SlotState & slot) { return slot.id == id; });
        if (it == slots.end() || !it->active) {
            err = "unknown slot: " + id;
            return false;
        }
        if (it->busy && !caller_agent.empty() && it->owner == caller_agent) {
            err = "cannot remove a slot held by the caller";
            return false;
        }
        it->retiring = true;
        slot_cv.notify_all();
        if (it->busy) {
            if (!drain) {
                it->retiring = false;
                slot_cv.notify_all();
                err = "slot is busy: " + id;
                return false;
            }
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(120);
            if (!slot_cv.wait_until(lock, deadline, [&] {
                    return !it->busy || cancelled_.load();
                })) {
                it->retiring = false;
                slot_cv.notify_all();
                err = "timed out draining slot: " + id;
                return false;
            }
            if (cancelled_.load()) {
                it->retiring = false;
                slot_cv.notify_all();
                err = "runtime cancelled";
                return false;
            }
        }
        it->active = false;
        it->retiring = false;
        it->busy = false;
        it->owner.clear();
        it->context.clear();
        it->priority = 0;
        it->reclaim_requested = false;
        it->runner = SlotRunner{};
        it->caps = nlohmann::json::object();
        slot_cv.notify_all();
        err.clear();
        return true;
    }

    bool remove_agent(const std::string & id, bool drain, std::string & err) {
        if (std::find(g_run_stack.begin(), g_run_stack.end(), id) !=
            g_run_stack.end()) {
            err = "cannot remove a running agent from itself: " + id;
            return false;
        }
        std::shared_ptr<AgentState> state;
        {
            std::lock_guard<std::mutex> lock(mu);
            const auto it = agents.find(id);
            if (it == agents.end()) {
                err = "unknown agent: " + id;
                return false;
            }
            state = std::shared_ptr<AgentState>(it->second.get(),
                                               [](AgentState *) {});
            state->removing = true;
        }
        if (drain) {
            std::lock_guard<std::mutex> agent_lock(state->mu);
            std::lock_guard<std::mutex> lock(mu);
            const auto it = agents.find(id);
            if (it == agents.end()) {
                err = "unknown agent: " + id;
                return false;
            }
            agents.erase(it);
        } else {
            std::unique_lock<std::mutex> agent_lock(state->mu,
                                                    std::try_to_lock);
            if (!agent_lock.owns_lock()) {
                state->removing = false;
                err = "agent is running: " + id;
                return false;
            }
            std::lock_guard<std::mutex> lock(mu);
            const auto it = agents.find(id);
            if (it == agents.end()) {
                err = "unknown agent: " + id;
                return false;
            }
            agents.erase(it);
        }
        err.clear();
        return true;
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

    static std::string trace_clip(std::string s, size_t limit) {
        if (s.size() <= limit) return s;
        s.resize(limit);
        while (!s.empty() &&
               (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) {
            s.pop_back();
        }
        if (!s.empty() &&
            (static_cast<unsigned char>(s.back()) & 0x80) != 0) {
            s.pop_back();
        }
        s += "…";
        return s;
    }

    static std::string trace_scalar(const NL::Value & v, size_t limit) {
        switch (v.type) {
        case NL::Value::Type::STRING:
            return trace_clip(v.string(), limit);
        case NL::Value::Type::INT:
            return std::to_string(v.asInt64());
        case NL::Value::Type::DOUBLE: {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.6g", v.asDouble());
            return buf;
        }
        case NL::Value::Type::ARRAY:
            return "[array " + std::to_string(v.array().size()) + "]";
        case NL::Value::Type::MAP:
            return "{map " + std::to_string(v.map().size()) + "}";
        default:
            return "null";
        }
    }

    static std::string trace_type_name(const NL::Value & v) {
        switch (v.type) {
        case NL::Value::Type::STRING: return "string";
        case NL::Value::Type::INT: return "int";
        case NL::Value::Type::DOUBLE: return "double";
        case NL::Value::Type::ARRAY: return "array";
        case NL::Value::Type::MAP: return "map";
        default: return "null";
        }
    }

    static nlohmann::json trace_preview(const NL::Value & v) {
        nlohmann::json out = nlohmann::json::object();
        out["type"] = trace_type_name(v);
        if (v.type == NL::Value::Type::ARRAY) {
            std::string text = "[";
            const auto & items = v.array();
            for (size_t i = 0; i < items.size() && i < 4; ++i) {
                if (i) text += ", ";
                text += trace_scalar(items[i], 50);
            }
            if (items.size() > 4) text += ", …";
            text += "]";
            out["preview"] = trace_clip(text, 300);
        } else if (v.type == NL::Value::Type::MAP) {
            std::string text = "{";
            size_t n = 0;
            for (const auto & kv : v.map()) {
                if (n >= 4) { text += ", …"; break; }
                if (n) text += ", ";
                text += kv.first + ": " + trace_scalar(kv.second, 45);
                ++n;
            }
            text += "}";
            out["preview"] = trace_clip(text, 300);
        } else {
            out["preview"] = trace_scalar(v, 280);
        }
        return out;
    }

    // Builds the live execution trace (call stack + variable previews) for an
    // agent while it is running inside this runtime (called on the script
    // thread, usually while AgentState::mu is held).
    nlohmann::json trace_snapshot(AgentState & state) {
        nlohmann::json trace = nlohmann::json::object();
        nlohmann::json stack = nlohmann::json::array();
        nlohmann::json vars = nlohmann::json::array();
        auto ctx = state.script.ctx;
        if (ctx) {
            for (const auto & f : ctx->callStack) {
                const bool is_start = f.name == "__start__";
                const std::string name = is_start ? std::string("start") : f.name;
                stack.push_back({{"name", name},
                                 {"call_line", is_start ? 0 : f.call_line},
                                 {"def_line", f.def_line > 0 ? f.def_line
                                                             : (is_start ? 1 : 0)}});
            }
            trace["current_line"] = ctx->currentStatementLine;
        }
        trace["stack"] = stack;
        // Environment variables (env_set/env_get) first, then lexical scopes
        // from innermost to the global entry scope. Values are clipped so the
        // polled blueprint snapshot stays small even for large prompts/reports.
        const size_t kMaxVars = 160;
        try {
            for (const auto & name : state.env.GetAttrNames()) {
                if (vars.size() >= kMaxVars) break;
                nlohmann::json pv;
                try {
                    pv = trace_preview(state.env.GetAttrValue(name));
                } catch (...) {
                    continue;
                }
                vars.push_back({{"scope", "env"},
                                {"name", name},
                                {"type", pv.value("type", "")},
                                {"preview", pv.value("preview", "")}});
            }
        } catch (...) {
        }
        if (ctx) {
            for (auto it = ctx->scopes.rbegin();
                 it != ctx->scopes.rend() && vars.size() < kMaxVars; ++it) {
                const int idx =
                    static_cast<int>(ctx->scopes.size() - 1 -
                                     (it - ctx->scopes.rbegin()));
                const std::string scope =
                    idx == 0 ? std::string("global")
                             : ("local " + std::to_string(idx));
                for (const auto & kv : *it) {
                    if (vars.size() >= kMaxVars) break;
                    nlohmann::json pv = trace_preview(kv.second);
                    vars.push_back({{"scope", scope},
                                    {"name", kv.first},
                                    {"type", pv.value("type", "")},
                                    {"preview", pv.value("preview", "")}});
                }
            }
        }
        trace["variables"] = vars;
        return trace;
    }

    NL::Value run_slot(const std::string & agent_id, const std::string & context,
                       const std::string & preferred, const std::string & prompt,
                       bool strict = false,
                       const nlohmann::json & required =
                           nlohmann::json::object()) {
        Lease lease = acquire(preferred, agent_id, 0, strict, required);
        SlotRunner runner;
        std::string slot_id;
        {
            std::lock_guard<std::mutex> lock(slot_mu);
            if (lease.index < slots.size() && slots[lease.index].active) {
                slot_id = slots[lease.index].id;
                runner = slots[lease.index].runner;
            }
        }
        if (!runner) {
            throw std::runtime_error("slot is no longer active");
        }
        {
            std::lock_guard<std::mutex> lock(slot_mu);
            if (lease.index < slots.size()) {
                slots[lease.index].context = context;
            }
        }
        emit({
            {"type", "slot_start"},
            {"agent_id", agent_id},
            {"context", context},
            {"slot_id", slot_id},
            {"prompt", prompt},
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
                if (slots[i].id == slot_id && slots[i].active &&
                    slots[i].busy && slots[i].owner == agent_id) {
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

        {
            std::lock_guard<std::mutex> lock(slot_mu);
            slots[index].context = context;
        }
        emit({
            {"type", "slot_start"},
            {"agent_id", agent_id},
            {"context", context},
            {"slot_id", slot_id},
            {"prompt", prompt},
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
            reclaim = index < slots.size() && slots[index].active &&
                      slots[index].busy &&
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
        // Live control-flow observation: report the source line of each
        // statement as it begins executing (deduped per line change).
        if (script.ctx) {
            script.ctx->statementObserver = [this, &state](int line) {
                if (line <= 0 || line == state.last_step_line) return;
                state.last_step_line = line;
                nlohmann::json ev = {{"type", "step"},
                                     {"agent_id", state.id},
                                     {"context", state.active_context},
                                     {"line", line}};
                try {
                    nlohmann::json trace = trace_snapshot(state);
                    ev["stack"] = std::move(trace["stack"]);
                    ev["variables"] = std::move(trace["variables"]);
                    ev["current_line"] = trace.value("current_line", line);
                } catch (...) {
                }
                emit(ev);
            };
        }
        script.bind("agent_task", [this, &state, agent_id, preferred](
                                      NL::RuntimeInspector &,
                                      const std::vector<Value> & args) {
            return run_slot(agent_id, state.active_context, preferred,
                            arg_string(args, 0), false, state.required_caps);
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
        auto read_parallel_args = [](const std::vector<Value> & args,
                                     std::vector<std::string> & ids,
                                     std::vector<std::string> & prompts) {
            if (args.size() < 2 || args[0].type != Value::Type::ARRAY ||
                args[1].type != Value::Type::ARRAY) {
                throw std::runtime_error(
                    "parallel batch needs (agent_ids, prompts) arrays");
            }
            const auto & id_values = args[0].array();
            const auto & prompt_values = args[1].array();
            const size_t count = std::min(id_values.size(), prompt_values.size());
            ids.clear();
            prompts.clear();
            ids.reserve(count);
            prompts.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                ids.push_back(id_values[i].asString());
                prompts.push_back(prompt_values[i].asString());
            }
        };
        auto start_cb = [this, read_parallel_args](
                            NL::RuntimeInspector &,
                            const std::vector<Value> & args) {
            std::vector<std::string> ids;
            std::vector<std::string> prompts;
            read_parallel_args(args, ids, prompts);
            return Value(start_batch(ids, prompts));
        };
        auto next_cb = [this](NL::RuntimeInspector &,
                              const std::vector<Value> & args) {
            if (args.empty()) {
                throw std::runtime_error("task_next(batch_token)");
            }
            return Value(next_batch(args[0].asString()));
        };
        auto release_cb = [this](NL::RuntimeInspector &,
                                 const std::vector<Value> & args) {
            if (args.empty()) return Value(false);
            return Value(release_batch(args[0].asString()));
        };
        auto run_cb = [this, read_parallel_args](
                          NL::RuntimeInspector &,
                          const std::vector<Value> & args) {
            std::vector<std::string> ids;
            std::vector<std::string> prompts;
            read_parallel_args(args, ids, prompts);
            return Value(run_batch_sync(ids, prompts));
        };
        // Fixed task interface: start N agent tasks, consume completions in
        // order, release. `parallel_*`/`parallel_agents` are compatibility
        // aliases; the orchestration policy stays in NL.
        script.bind("task_start", start_cb);
        script.bind("task_next", next_cb);
        script.bind("task_release", release_cb);
        script.bind("task_run", run_cb);
        script.bind("parallel_start", start_cb);
        script.bind("parallel_next", next_cb);
        script.bind("parallel_release", release_cb);
        script.bind("parallel_agents", run_cb);
        script.bind("slot_run", [this, &state, agent_id](
                                    NL::RuntimeInspector &,
                                    const std::vector<Value> & args) {
            if (args.size() >= 2) {
                return run_held(agent_id, state.active_context,
                                args[0].asString(), args[1].asString());
            }
            return run_slot(agent_id, state.active_context, "",
                            arg_string(args, 0), false, state.required_caps);
        });
        script.bind("slot_acquire", [this, &state, agent_id, preferred](
                                        NL::RuntimeInspector &,
                                        const std::vector<Value> & args) {
            const int priority = args.empty() ? 0 : args[0].asInt();
            nlohmann::json caps = state.required_caps;
            if (args.size() >= 2 && args[1].type == Value::Type::MAP) {
                caps = value_to_json(args[1]);
            }
            const size_t index =
                acquire_index(preferred, agent_id, priority, false, caps);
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
                    slots[i].context.clear();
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
                    return Value(slot.active && slot.busy &&
                                 slot.owner == agent_id &&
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
            nlohmann::json caps = nlohmann::json::object();
            if (ok && args.size() >= 4 && args[3].type == Value::Type::MAP) {
                caps = value_to_json(args[3]);
                std::lock_guard<std::mutex> lock(mu);
                const auto it = agents.find(args[0].asString());
                if (it != agents.end()) {
                    it->second->required_caps = caps;
                }
            }
            if (ok) {
                emit({{"type", "agent_created"},
                      {"agent_id", args[0].asString()},
                      {"script", args[1].asString()},
                      {"slot", preferred},
                      {"caps", caps}});
            }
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
            if (ok) {
                emit({{"type", "agent_updated"},
                      {"agent_id", args[0].asString()},
                      {"script", args[1].asString()}});
            }
            if (!ok) emit({{"type", "agent_reload_error"},
                           {"agent_id", args[0].asString()}, {"error", err}});
            return Value(ok);
        });
        script.bind("agent_set_slot", [this](NL::RuntimeInspector &,
                                             const std::vector<Value> & args) {
            if (args.size() < 2) return Value(false);
            const std::string id = args[0].asString();
            const std::string slot = args[1].asString();
            std::shared_ptr<AgentState> state;
            {
                std::lock_guard<std::mutex> lock(mu);
                const auto it = agents.find(id);
                if (it == agents.end()) return Value(false);
                state = std::shared_ptr<AgentState>(it->second.get(),
                                                    [](AgentState *) {});
            }
            std::lock_guard<std::mutex> agent_lock(state->mu);
            state->preferred_slot = slot;
            return Value(true);
        });
        script.bind("agent_set_caps", [this](NL::RuntimeInspector &,
                                             const std::vector<Value> & args) {
            if (args.size() < 2 || args[1].type != Value::Type::MAP) {
                return Value(false);
            }
            std::lock_guard<std::mutex> lock(mu);
            const auto it = agents.find(args[0].asString());
            if (it == agents.end()) return Value(false);
            it->second->required_caps = value_to_json(args[1]);
            return Value(true);
        });
        script.bind("agent_remove", [this](NL::RuntimeInspector &,
                                           const std::vector<Value> & args) {
            if (args.empty()) return Value(false);
            const bool drain = args.size() < 2 || args[1].asInt() != 0;
            std::string err;
            const bool ok = remove_agent(args[0].asString(), drain, err);
            if (ok) {
                emit({{"type", "agent_removed"},
                      {"agent_id", args[0].asString()}});
            }
            if (!ok) emit({{"type", "agent_remove_error"},
                           {"agent_id", args[0].asString()}, {"error", err}});
            return Value(ok);
        });
        script.bind("slot_remove", [this, agent_id](NL::RuntimeInspector &,
                                                    const std::vector<Value> & args) {
            if (args.empty()) return Value(false);
            const bool drain = args.size() < 2 || args[1].asInt() != 0;
            std::string err;
            const bool ok =
                remove_slot(args[0].asString(), drain, err, agent_id);
            if (!ok) emit({{"type", "slot_remove_error"},
                           {"slot_id", args[0].asString()}, {"error", err}});
            return Value(ok);
        });
        script.bind("slot_status", [this](NL::RuntimeInspector &,
                                          const std::vector<Value> &) {
            Value::Array out;
            std::lock_guard<std::mutex> lock(slot_mu);
            for (const auto & slot : slots) {
                if (!slot.active) continue;
                Value::Map item;
                item["id"] = Value(slot.id);
                item["kind"] = Value(slot.kind);
                item["owner"] = Value(slot.owner);
                item["context"] = Value(slot.context);
                item["busy"] = Value(slot.busy ? 1 : 0);
                item["priority"] = Value(slot.priority);
                item["caps"] = json_to_value(slot.caps);
                out.emplace_back(std::move(item));
            }
            return Value(std::move(out));
        });
        script.bind("array_new", [](NL::RuntimeInspector &,
                                    const std::vector<Value> &) {
            return Value(Value::Array{});
        });
        script.bind("array_len", [](NL::RuntimeInspector &,
                                    const std::vector<Value> & args) {
            if (args.empty() || args[0].type != Value::Type::ARRAY) return Value(0);
            return Value(static_cast<int>(args[0].array().size()));
        });
        script.bind("array_push", [](NL::RuntimeInspector &,
                                     const std::vector<Value> & args) {
            if (args.size() < 2 || args[0].type != Value::Type::ARRAY) {
                throw std::runtime_error("array_push(array, value)");
            }
            Value::Array out = args[0].array();
            out.push_back(args[1]);
            return Value(std::move(out));
        });
        script.bind("slot_list", [this](NL::RuntimeInspector &,
                                        const std::vector<Value> &) {
            Value::Array out;
            std::lock_guard<std::mutex> lock(slot_mu);
            for (const auto & slot : slots) {
                if (slot.active) out.emplace_back(slot.id);
            }
            return Value(std::move(out));
        });
        script.bind("host_call", [this, &state, agent_id](
                                     NL::RuntimeInspector &,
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
            for (size_t i = 1; i < args.size(); ++i) {
                argv.push_back(value_to_json(args[i]));
            }
            auto clip_summary = [](std::string s, size_t limit) {
                if (s.size() > limit) {
                    s.resize(limit);
                    s += "…";
                }
                return s;
            };
            nlohmann::json brief_args = nlohmann::json::array();
            for (size_t i = 0;
                 i < argv.size() && i < 3; ++i) {
                std::string text = argv[i].is_string()
                                       ? argv[i].get<std::string>()
                                       : argv[i].dump();
                brief_args.push_back(clip_summary(std::move(text), 180));
            }
            // Live blueprint telemetry: every host call marks the current
            // operation of the calling agent (git worktree/commit, pair wait,
            // review, mainline promotion, verification...).
            nlohmann::json trace_before;
            try {
                trace_before = trace_snapshot(state);
            } catch (...) {
                trace_before = nlohmann::json::object();
            }
            nlohmann::json host_start = {{"type", "host_op"},
                                         {"agent_id", agent_id},
                                         {"name", name},
                                         {"phase", "start"},
                                         {"args", brief_args}};
            if (trace_before.contains("stack")) {
                host_start["stack"] = trace_before["stack"];
                host_start["variables"] = trace_before["variables"];
                host_start["current_line"] =
                    trace_before.value("current_line", 0);
            }
            emit(host_start);
            nlohmann::json result;
            try {
                result = fn(argv);
            } catch (const std::exception & e) {
                nlohmann::json host_err = {{"type", "host_op"},
                                           {"agent_id", agent_id},
                                           {"name", name},
                                           {"phase", "done"},
                                           {"ok", false},
                                           {"error", e.what()}};
                try {
                    nlohmann::json tr = trace_snapshot(state);
                    host_err["stack"] = tr["stack"];
                    host_err["variables"] = tr["variables"];
                } catch (...) {
                }
                emit(host_err);
                throw;
            } catch (...) {
                emit({{"type", "host_op"},
                      {"agent_id", agent_id},
                      {"name", name},
                      {"phase", "done"},
                      {"ok", false},
                      {"error", "host call failed"}});
                throw;
            }
            nlohmann::json summary = nlohmann::json::object();
            bool ok = true;
            if (result.is_object()) {
                if (result.contains("ok")) {
                    if (result["ok"].is_boolean()) {
                        ok = result["ok"].get<bool>();
                    } else if (result["ok"].is_number()) {
                        ok = result["ok"].get<double>() != 0.0;
                    }
                }
                static const char * kKeep[] = {
                    "ok",       "error",  "commit", "after",  "before",
                    "reason",   "path",   "branch", "changed", "action",
                    "peer",     "pair_id", "evaluator", "stop", "count",
                    "healthy",  "missing", "round",  "result", "agent_id",
                    "sibling_agents",
                };
                for (const char * k : kKeep) {
                    if (!result.contains(k)) continue;
                    const auto & v = result[k];
                    if (v.is_string()) {
                        summary[k] = clip_summary(v.get<std::string>(), 260);
                    } else if (v.is_boolean() || v.is_number() ||
                               v.is_null()) {
                        summary[k] = v;
                    } else if (v.size() <= 8) {
                        summary[k] = v;
                    }
                }
            } else if (result.is_string()) {
                summary["value"] = clip_summary(result.get<std::string>(), 260);
            } else if (result.is_boolean() || result.is_number() ||
                       result.is_null()) {
                summary["value"] = result;
            } else if (result.is_array()) {
                summary["count"] = result.size();
            }
            nlohmann::json host_done = {{"type", "host_op"},
                                        {"agent_id", agent_id},
                                        {"name", name},
                                        {"phase", "done"},
                                        {"ok", ok},
                                        {"summary", summary}};
            try {
                nlohmann::json tr = trace_snapshot(state);
                host_done["stack"] = tr["stack"];
                host_done["variables"] = tr["variables"];
                host_done["current_line"] = tr.value("current_line", 0);
            } catch (...) {
            }
            emit(host_done);
            return json_to_value(result);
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

    void mark_joining(const std::string & id) {
        std::lock_guard<std::mutex> lock(join_mu);
        ++joining[id];
    }

    void unmark_joining(const std::string & id) {
        std::lock_guard<std::mutex> lock(join_mu);
        const auto it = joining.find(id);
        if (it == joining.end()) return;
        if (--it->second <= 0) joining.erase(it);
    }

    bool is_joining(const std::string & id) {
        std::lock_guard<std::mutex> lock(join_mu);
        const auto it = joining.find(id);
        return it != joining.end() && it->second > 0;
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
        state->last_step_line = 0;
        if (state->removing) {
            throw std::runtime_error("say agent was removed: " + id);
        }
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

    // Starts N agents concurrently and returns a batch token. `parallel_next`
    // yields one outcome per call in completion order, so the script can pair
    // the first two finishers while the others are still running.
    std::string start_batch(const std::vector<std::string> & ids,
                            const std::vector<std::string> & prompts) {
        if (ids.empty() || ids.size() != prompts.size()) {
            throw std::runtime_error("parallel batch needs matching id/prompt lists");
        }
        std::set<std::string> unique;
        for (const auto & id : ids) {
            if (id.empty()) {
                throw std::runtime_error("parallel batch has an empty id");
            }
            if (!unique.insert(id).second) {
                throw std::runtime_error("parallel batch has a duplicate id: " + id);
            }
            if (std::find(g_run_stack.begin(), g_run_stack.end(), id) !=
                g_run_stack.end()) {
                throw std::runtime_error(
                    "parallel batch cannot target a running agent: " + id);
            }
            if (is_joining(id)) {
                throw std::runtime_error(
                    "agent is already part of a running parallel batch: " + id);
            }
        }

        auto batch = std::make_shared<ParallelBatch>();
        batch->remaining = ids.size();
        batch->target_marks = ids;
        batch->target_done.assign(ids.size(), false);
        batch->caller_marks = g_run_stack;
        for (const auto & id : batch->caller_marks) mark_joining(id);
        for (const auto & id : batch->target_marks) mark_joining(id);

        try {
            batch->workers.reserve(ids.size());
            for (size_t i = 0; i < ids.size(); ++i) {
                batch->workers.emplace_back(
                    [this, batch, i, id = ids[i], prompt = prompts[i]] {
                        ParallelItem item;
                        item.agent = id;
                        try {
                            item.text = run_agent_internal(id, prompt, true);
                            item.ok = true;
                        } catch (const std::exception & e) {
                            item.error = e.what();
                        } catch (...) {
                            item.error = "parallel agent call failed";
                        }
                        unmark_joining(id);
                        {
                            std::lock_guard<std::mutex> lock(batch->mu);
                            batch->done.push_back(std::move(item));
                            batch->target_done[i] = true;
                            if (batch->remaining > 0) --batch->remaining;
                        }
                        batch->cv.notify_all();
                    });
            }
        } catch (...) {
            for (auto & worker : batch->workers) {
                if (worker.joinable()) worker.join();
            }
            for (size_t i = 0; i < ids.size(); ++i) {
                if (!batch->target_done[i]) unmark_joining(ids[i]);
            }
            for (const auto & id : batch->caller_marks) unmark_joining(id);
            throw;
        }

        std::lock_guard<std::mutex> lock(batch_mu);
        const std::string token = "batch-" + std::to_string(++next_batch_id);
        batches[token] = batch;
        return token;
    }

    Value::Map next_batch(const std::string & token) {
        std::shared_ptr<ParallelBatch> batch;
        {
            std::lock_guard<std::mutex> lock(batch_mu);
            const auto it = batches.find(token);
            if (it != batches.end()) batch = it->second;
        }
        if (!batch) {
            throw std::runtime_error("unknown parallel batch: " + token);
        }
        std::unique_lock<std::mutex> lock(batch->mu);
        batch->cv.wait(lock, [&] {
            return !batch->done.empty() || batch->remaining == 0 ||
                   batch->cancelled || cancelled_.load();
        });
        Value::Map out;
        if (!batch->done.empty()) {
            ParallelItem item = std::move(batch->done.front());
            batch->done.pop_front();
            out["done"] = Value(0);
            out["agent"] = Value(item.agent);
            out["ok"] = Value(item.ok);
            out["text"] = Value(item.text);
            out["error"] = Value(item.error);
        } else {
            out["done"] = Value(1);
        }
        return out;
    }

    bool release_batch(const std::string & token) {
        std::shared_ptr<ParallelBatch> batch;
        {
            std::lock_guard<std::mutex> lock(batch_mu);
            const auto it = batches.find(token);
            if (it == batches.end()) return false;
            batch = it->second;
            batches.erase(it);
        }
        for (auto & worker : batch->workers) {
            if (worker.joinable()) worker.join();
        }
        for (size_t i = 0; i < batch->target_marks.size(); ++i) {
            if (!batch->target_done[i]) unmark_joining(batch->target_marks[i]);
        }
        for (const auto & id : batch->caller_marks) unmark_joining(id);
        return true;
    }

    Value::Array run_batch_sync(const std::vector<std::string> & ids,
                                const std::vector<std::string> & prompts) {
        const std::string token = start_batch(ids, prompts);
        Value::Array out;
        while (true) {
            Value::Map item = next_batch(token);
            const auto done = item.find("done");
            if (done != item.end() && done->second.asInt() != 0) break;
            out.push_back(std::move(item));
        }
        release_batch(token);
        return out;
    }

    ~Impl() {
        cancelled_.store(true);
        slot_cv.notify_all();
        std::vector<std::shared_ptr<ParallelBatch>> copy;
        {
            std::lock_guard<std::mutex> lock(batch_mu);
            for (auto & kv : batches) copy.push_back(kv.second);
            batches.clear();
        }
        for (auto & batch : copy) {
            {
                std::lock_guard<std::mutex> lock(batch->mu);
                batch->cancelled = true;
            }
            batch->cv.notify_all();
        }
        for (auto & batch : copy) {
            for (auto & worker : batch->workers) {
                if (worker.joinable()) worker.join();
            }
        }
    }
};

Runtime::Runtime() : impl_(std::make_unique<Impl>()) {}
Runtime::~Runtime() = default;

void Runtime::add_slot(std::string id, std::string kind, SlotRunner runner) {
    add_slot(std::move(id), std::move(kind), nlohmann::json::object(),
             std::move(runner));
}

void Runtime::add_slot(std::string id, std::string kind, nlohmann::json caps,
                       SlotRunner runner) {
    if (id.empty() || !runner) return;
    std::lock_guard<std::mutex> lock(impl_->slot_mu);
    for (auto & slot : impl_->slots) {
        if (slot.id == id) {
            slot.kind = std::move(kind);
            slot.runner = std::move(runner);
            slot.caps = std::move(caps);
            // Do not clear a live lease. The running call already copied its
            // runner; replacements apply to the next acquisition.
            if (!slot.busy) {
                slot.active = true;
                slot.retiring = false;
            }
            impl_->slot_cv.notify_all();
            return;
        }
    }
    Runtime::Impl::SlotState slot;
    slot.id = std::move(id);
    slot.kind = std::move(kind);
    slot.runner = std::move(runner);
    slot.caps = std::move(caps);
    impl_->slots.push_back(std::move(slot));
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

bool Runtime::remove_slot(const std::string & id, bool drain,
                          std::string & err,
                          const std::string & caller_agent) {
    return impl_->remove_slot(id, drain, err, caller_agent);
}

bool Runtime::remove_agent(const std::string & id, bool drain,
                           std::string & err) {
    return impl_->remove_agent(id, drain, err);
}

std::vector<SlotInfo> Runtime::slots() const {
    std::lock_guard<std::mutex> lock(impl_->slot_mu);
    std::vector<SlotInfo> out;
    out.reserve(impl_->slots.size());
    for (const auto & slot : impl_->slots) {
        if (!slot.active) continue;
        out.push_back({slot.id, slot.kind, slot.caps});
    }
    return out;
}

std::vector<SlotStatus> Runtime::slot_status() const {
    std::lock_guard<std::mutex> lock(impl_->slot_mu);
    std::vector<SlotStatus> out;
    out.reserve(impl_->slots.size());
    for (const auto & slot : impl_->slots) {
        if (!slot.active) continue;
        out.push_back({slot.id, slot.kind, slot.owner, slot.context,
                       slot.busy, slot.priority, slot.caps});
    }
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
    std::vector<std::shared_ptr<Impl::ParallelBatch>> copy;
    {
        std::lock_guard<std::mutex> lock(impl_->batch_mu);
        for (auto & kv : impl_->batches) copy.push_back(kv.second);
    }
    for (auto & batch : copy) {
        {
            std::lock_guard<std::mutex> lock(batch->mu);
            batch->cancelled = true;
        }
        batch->cv.notify_all();
    }
}

void Runtime::reset_cancel() {
    impl_->cancelled_.store(false);
}

bool Runtime::cancelled() const {
    return impl_->cancelled_.load();
}

} // namespace say

#pragma once

// Slot manager: the single place that knows every model endpoint the client can
// use - the one locally controlled llama-server plus any number of remote API
// services (kimi, deepseek, opencode, ...). It answers two questions:
//
//   query()   "what is available right now?"  (read-only, never blocks)
//   acquire() "give me a slot of at least capability tier T"  (leases capacity)
//
// It is deliberately independent of Agent/HTTP/UI: it only manages metadata and
// lease counters, so it lives in ta-runtime and depends on nlohmann/json only.
//
// Capability tiers (1..5) are defined in tier_table(); see docs/ENDPOINTS.md.

#include "../json.hpp"

#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace runtime {

// ---------------------------------------------------------------------------
// Capability tiers
// ---------------------------------------------------------------------------

enum Tier : int {
    kTierBasic = 1,     // 基础: small local model; formatting, summaries, previews
    kTierStandard = 2,  // 标准: mid coder model; single-file edits with guidance
    kTierAdvanced = 3,  // 进阶: strong model; multi-file features, code review
    kTierExpert = 4,    // 专家: frontier model; architecture, hard debugging, merges
    kTierFlagship = 5,  // 旗舰: best available; planning, arbitration, final judging
};

constexpr int kMinTier = kTierBasic;
constexpr int kMaxTier = kTierFlagship;

const char * tier_name(int tier);        // "basic" ... "flagship" ("" if invalid)
const char * tier_label_zh(int tier);    // 基础/标准/进阶/专家/旗舰
// Accepts an integer 1..5, a numeric string, an English or Chinese tier name.
// Returns `fallback` when the value is missing/unrecognised.
int parse_tier(const nlohmann::json & value, int fallback);
// Machine-readable definition of every tier (for UI, docs and scripts).
nlohmann::json tier_table();
// Suggested minimum tier for a node role (developer/reviewer/judge/...).
int tier_for_role(const std::string & role);

// ---------------------------------------------------------------------------
// Endpoint description
// ---------------------------------------------------------------------------

// Tokens reserved below the server's own window. The client context must stay
// strictly below what the server advertises so prompt + completion + protocol
// overhead never overflow a slot.
constexpr int kContextHeadroom = 1024;

struct EndpointSpec {
    std::string id;
    std::string kind = "api";     // local (the one controllable server) | api
    std::string label;            // display name
    bool enabled = true;

    // connection
    std::string protocol = "openai"; // openai | anthropic
    std::string scheme = "http";     // http | https
    std::string host = "127.0.0.1";
    int port = 0;                    // 0 = scheme default
    std::string base_path;           // API root; empty = /v1, "/" = none
    std::string api_key;             // resolved secret (never serialized)
    std::string api_key_env;         // env var the key was/will be read from

    // model + behaviour
    std::string model;
    std::string reasoning_effort;    // remote default: not sent
    double temperature = -1;         // <0 = keep client default

    // capacity
    int slots = 1;                   // concurrent tasks this endpoint accepts
    int tier = kTierStandard;        // capability tier 1..5
    int context = 0;                 // client max context; 0 = use server value
    int server_context = 0;          // server/model window: probed (local) or declared (remote)
    int max_output = 0;              // 0 = derive from context
    bool tools = true;
    bool vision = false;
    int priority = 0;                // tie-break, higher first
    std::vector<std::string> tags;

    // local control (kind == local only)
    nlohmann::json control = nlohmann::json::object();

    bool is_local() const { return kind == "local"; }

    // The context the client may actually use: always strictly below the
    // server's own window (by kContextHeadroom) when the server value is known,
    // and never above an explicit client cap.
    int effective_context() const {
        if (server_context > 0) {
            const int limit = server_context > kContextHeadroom
                                  ? server_context - kContextHeadroom
                                  : (server_context > 1 ? server_context - 1
                                                        : server_context);
            if (context > 0) return context < limit ? context : limit;
            return limit;
        }
        return context > 0 ? context : 0;
    }
};

// Snapshot of one endpoint: spec + live state.
struct EndpointInfo {
    EndpointSpec spec;
    int slots_total = 0;       // effective slots (min of configured and probed)
    int slots_busy = 0;
    bool health_known = false;
    bool healthy = true;
    std::string last_error;
    int effective_context = 0;

    int slots_free() const { return slots_total > slots_busy ? slots_total - slots_busy : 0; }
    nlohmann::json to_json() const; // never contains the api key
};

// ---------------------------------------------------------------------------
// Query / acquire
// ---------------------------------------------------------------------------

struct SlotQuery {
    int min_tier = 0;              // 0 = any
    int max_tier = 0;              // 0 = any
    std::string id;                // exact endpoint id
    std::string kind;              // "local" | "api"
    std::string tag;
    bool needs_tools = false;
    bool needs_vision = false;
    int min_context = 0;           // effective client context lower bound
    bool only_available = false;   // at least one free slot and not known-unhealthy
    bool include_disabled = false;
};

enum class TierPreference {
    Cheapest,   // lowest tier that satisfies min_tier (saves strong models for hard work)
    Strongest,  // highest tier available
};

struct SlotAsk {
    int min_tier = kMinTier;
    int max_tier = kMaxTier;       // cost ceiling
    std::string preferred_id;      // try this endpoint first
    bool strict_preferred = false; // fail rather than fall back
    bool needs_tools = false;
    bool needs_vision = false;
    int min_context = 0;
    std::string tag;
    TierPreference prefer = TierPreference::Cheapest;
    int wait_ms = 0;               // 0 = no wait, <0 = wait until a slot frees up
    std::function<bool()> cancelled;
    std::string owner;             // who asks (agent id), shown in status
};

struct SlotGrant {
    bool ok = false;
    std::string endpoint_id;
    long token = 0;                // pass back to release()
    int tier = 0;
    EndpointInfo endpoint;         // snapshot at grant time
    std::string error;
};

class SlotManager {
public:
    // Replace nothing: add a new endpoint. Returns false (err set) on invalid
    // spec, duplicate id, or a second `local` endpoint (only one local server is
    // client-controllable).
    bool add(const EndpointSpec & spec, std::string & err);
    // Insert or update one endpoint in place. Updating an endpoint with the
    // same id keeps its live counters/health when the connection fields did
    // not change; refusing to update a busy endpoint with changed fields.
    bool upsert(const EndpointSpec & spec, std::string & err);
    // Replace the whole configuration atomically (config reload from the web
    // console). Endpoints removed/replaced while busy are rejected and the
    // previous configuration is kept.
    bool replace_all(const std::vector<EndpointSpec> & specs, std::string & err);
    bool remove(const std::string & id);
    bool set_enabled(const std::string & id, bool enabled);

    // Record a probe result. server_context>0 overwrites the endpoint's
    // server_context (so the client context is re-clamped); total_slots>0 caps
    // the usable slots (a llama-server with --parallel 2 accepts 2 tasks).
    void update_probe(const std::string & id, bool healthy, int server_context,
                      int total_slots, const std::string & error);

    bool get(const std::string & id, EndpointInfo & out) const;
    std::vector<EndpointInfo> list() const;
    std::vector<EndpointInfo> query(const SlotQuery & q) const;
    // The one locally controlled endpoint (if configured).
    bool local(EndpointInfo & out) const;
    // The single local endpoint's id ("" when none is configured).
    std::string local_id() const;

    // Lease one slot from an endpoint matching `ask` (capability tier, tools,
    // vision, context, tag, preferred id). With wait_ms < 0 it waits until a
    // matching slot frees up or `cancelled()` returns true; wait_ms == 0 never
    // waits; wait_ms > 0 waits at most that long. On failure `grant.ok` is
    // false and `grant.error` explains why.
    bool acquire(const SlotAsk & ask, SlotGrant & grant);
    void release(const SlotGrant & grant);

    // Full state for the web console / scripts: tiers + endpoints + usage.
    nlohmann::json to_json() const;
    size_t size() const;

private:
    struct Entry {
        EndpointSpec spec;
        int in_use = 0;
        int probed_slots = 0;
        bool health_known = false;
        bool healthy = true;
        std::string last_error;
        std::vector<std::string> owners;
    };

    static int usable_slots(const Entry & e);
    static EndpointInfo snapshot(const Entry & e);
    static bool matches(const Entry & e, const SlotQuery & q);
    static bool satisfies(const Entry & e, const SlotAsk & a);
    static bool same_connection(const EndpointSpec & a, const EndpointSpec & b);
    // Returns the index of a free satisfying entry, or -1. `any_satisfying`
    // reports whether any endpoint satisfies the capability constraints at all
    // (so a caller can distinguish "busy" from "nothing can ever match").
    // `blocked` reports whether all satisfying endpoints are unavailable
    // (disabled / known unhealthy).
    int pick_locked(const SlotAsk & a, bool require_free, bool & any_satisfying,
                    bool & blocked) const;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::vector<Entry> entries_;
    long next_token_ = 1;
    struct Lease {
        long token;
        std::string id;
        std::string owner;
        int tier = 0;
    };
    std::vector<Lease> leases_;
};

} // namespace runtime

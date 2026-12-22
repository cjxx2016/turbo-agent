#include "slot_manager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <limits>
#include <utility>

namespace runtime {
namespace {

std::string lower_copy(std::string s) {
    for (char & c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim_copy(std::string s) {
    size_t b = 0;
    while (b < s.size() &&
           std::isspace(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    size_t e = s.size();
    while (e > b &&
           std::isspace(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return s.substr(b, e - b);
}

bool valid_endpoint_id(const std::string & id) {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!std::isalnum(u) && c != '_' && c != '-' && c != '.') return false;
    }
    return true;
}

bool valid_spec(const EndpointSpec & s, std::string & err) {
    if (!valid_endpoint_id(s.id)) {
        err = "invalid endpoint id (use letters, digits, '_', '-', '.'): '" +
              s.id + "'";
        return false;
    }
    if (s.kind != "local" && s.kind != "api") {
        err = "endpoint '" + s.id + "': kind must be 'local' or 'api'";
        return false;
    }
    if (s.protocol != "openai" && s.protocol != "anthropic") {
        err = "endpoint '" + s.id +
              "': protocol must be 'openai' or 'anthropic'";
        return false;
    }
    if (s.scheme != "http" && s.scheme != "https") {
        err = "endpoint '" + s.id + "': scheme must be 'http' or 'https'";
        return false;
    }
    if (s.host.empty()) {
        err = "endpoint '" + s.id + "': host is required";
        return false;
    }
    if (s.port < 0 || s.port > 65535) {
        err = "endpoint '" + s.id + "': port must be 0..65535";
        return false;
    }
    if (s.tier < kMinTier || s.tier > kMaxTier) {
        err = "endpoint '" + s.id + "': tier must be " +
              std::to_string(kMinTier) + ".." + std::to_string(kMaxTier);
        return false;
    }
    if (s.slots < 1 || s.slots > 4096) {
        err = "endpoint '" + s.id + "': slots must be 1..4096";
        return false;
    }
    if (s.context < 0 || s.server_context < 0 || s.max_output < 0) {
        err = "endpoint '" + s.id + "': context values cannot be negative";
        return false;
    }
    return true;
}

int clamp_tier(int t) {
    if (t < kMinTier) return kMinTier;
    if (t > kMaxTier) return kMaxTier;
    return t;
}

} // namespace

// ---------------------------------------------------------------------------
// Capability tiers
// ---------------------------------------------------------------------------

const char * tier_name(int tier) {
    switch (tier) {
    case kTierBasic: return "basic";
    case kTierStandard: return "standard";
    case kTierAdvanced: return "advanced";
    case kTierExpert: return "expert";
    case kTierFlagship: return "flagship";
    default: return "";
    }
}

const char * tier_label_zh(int tier) {
    switch (tier) {
    case kTierBasic: return "基础";
    case kTierStandard: return "标准";
    case kTierAdvanced: return "进阶";
    case kTierExpert: return "专家";
    case kTierFlagship: return "旗舰";
    default: return "";
    }
}

int parse_tier(const nlohmann::json & value, int fallback) {
    if (value.is_number_integer()) {
        const int t = value.get<int>();
        return (t >= kMinTier && t <= kMaxTier) ? t : fallback;
    }
    if (value.is_number_unsigned()) {
        const unsigned t = value.get<unsigned>();
        return (t >= (unsigned) kMinTier && t <= (unsigned) kMaxTier)
                   ? (int) t
                   : fallback;
    }
    if (value.is_number_float()) {
        const double d = value.get<double>();
        const int t = (int) d;
        if (d == (double) t && t >= kMinTier && t <= kMaxTier) return t;
        return fallback;
    }
    if (!value.is_string()) return fallback;
    std::string s = lower_copy(trim_copy(value.get<std::string>()));
    if (s.empty()) return fallback;
    bool digits = true;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            digits = false;
            break;
        }
    }
    if (digits) {
        try {
            const int t = std::stoi(s);
            return (t >= kMinTier && t <= kMaxTier) ? t : fallback;
        } catch (...) {
            return fallback;
        }
    }
    if (s == "basic" || s == "mini" || s == "tiny" || s == "low" ||
        s == "light" || s == "基础" || s == "入门") {
        return kTierBasic;
    }
    if (s == "standard" || s == "std" || s == "medium" || s == "normal" ||
        s == "普通" || s == "标准") {
        return kTierStandard;
    }
    if (s == "advanced" || s == "adv" || s == "high" || s == "coder" ||
        s == "strong" || s == "进阶" || s == "高级") {
        return kTierAdvanced;
    }
    if (s == "expert" || s == "pro" || s == "premium" || s == "frontier" ||
        s == "专家" || s == "专业") {
        return kTierExpert;
    }
    if (s == "flagship" || s == "max" || s == "ultra" || s == "best" ||
        s == "top" || s == "旗舰" || s == "顶级") {
        return kTierFlagship;
    }
    return fallback;
}

nlohmann::json tier_table() {
    return nlohmann::json::array({
        {{"tier", kTierBasic},
         {"name", tier_name(kTierBasic)},
         {"label_zh", tier_label_zh(kTierBasic)},
         {"label", "Basic"},
         {"cost", "lowest"},
         {"summary", "小参数/本地轻量模型：格式化、摘要、分类、预览、简单问答。"},
         {"capabilities",
          {"无需复杂推理的文本处理；输出稳定但深度有限；不适合多文件修改。"}},
         {"use_cases",
          {"fast_preview", "summary", "classify", "format", "simple_qa"}},
         {"typical_context", "8k-32k"}},
        {{"tier", kTierStandard},
         {"name", tier_name(kTierStandard)},
         {"label_zh", tier_label_zh(kTierStandard)},
         {"label", "Standard"},
         {"cost", "low"},
         {"summary", "中等编码模型：在明确指导下做单文件修改、脚本和小型测试。"},
         {"capabilities",
          {"单文件/小范围编辑；按给定步骤执行；基础调试与测试编写。"}},
         {"use_cases",
          {"single_file_edit", "test_writer", "docs", "routine_fix"}},
         {"typical_context", "32k-128k"}},
        {{"tier", kTierAdvanced},
         {"name", tier_name(kTierAdvanced)},
         {"label_zh", tier_label_zh(kTierAdvanced)},
         {"label", "Advanced"},
         {"cost", "medium"},
         {"summary", "强编码模型：多文件功能实现、代码审查、常规调试，是开发者的默认档。"},
         {"capabilities",
          {"多文件功能开发；独立设计方案并实现；审查与互评；定位并修复缺陷。"}},
         {"use_cases",
          {"developer", "implement", "code_review", "debug", "refactor"}},
         {"typical_context", "128k+"}},
        {{"tier", kTierExpert},
         {"name", tier_name(kTierExpert)},
         {"label_zh", tier_label_zh(kTierExpert)},
         {"label", "Expert"},
         {"cost", "high"},
         {"summary", "专家级模型：架构设计、困难调试、候选综合/合并、主线评审。"},
         {"capabilities",
          {"跨模块架构与接口设计；深度调试；综合多份候选实现并保证不回归；主线验收与合并。"}},
         {"use_cases",
          {"architecture", "mainline_review", "synthesis", "merge", "hard_debug"}},
         {"typical_context", "128k-256k"}},
        {{"tier", kTierFlagship},
         {"name", tier_name(kTierFlagship)},
         {"label_zh", tier_label_zh(kTierFlagship)},
         {"label", "Flagship"},
         {"cost", "highest"},
         {"summary", "旗舰模型：任务规划、目标质量策略、最终仲裁与高难度决策。"},
         {"capabilities",
          {"全局规划与目标拆解；制定质量/验收标准；冲突仲裁；对结果承担最终判断。"}},
         {"use_cases",
          {"planner", "strategy", "judge", "arbiter", "final_review"}},
         {"typical_context", "256k+"}},
    });
}

int tier_for_role(const std::string & role) {
    const std::string r = lower_copy(trim_copy(role));
    if (r.empty()) return kTierAdvanced;
    if (r == "assistant" || r == "planner" || r == "strategy" ||
        r == "judge" || r == "arbiter" || r == "final_review" ||
        r == "规划" || r == "仲裁") {
        return kTierFlagship;
    }
    if (r == "reviewer" || r == "review" || r == "verify" ||
        r == "verifier" || r == "synthesis" || r == "synthesizer" ||
        r == "merge" || r == "merger" || r == "architect" ||
        r == "mainline_review" || r == "critic") {
        return kTierExpert;
    }
    if (r == "developer" || r == "dev" || r == "implementer" ||
        r == "coder" || r == "engineer" || r == "minimalist" ||
        r == "detailer" || r == "explorer" || r == "optimizer" ||
        r == "innovator" || r == "pragmatist" || r == "integrator" ||
        r == "reliability" || r == "interaction") {
        return kTierAdvanced;
    }
    if (r == "tester" || r == "doc" || r == "documentation" ||
        r == "summarizer" || r == "summary" || r == "format") {
        return kTierStandard;
    }
    if (r == "preview" || r == "fast" || r == "classifier" ||
        r == "classify") {
        return kTierBasic;
    }
    return kTierAdvanced;
}

// ---------------------------------------------------------------------------
// EndpointInfo
// ---------------------------------------------------------------------------

nlohmann::json EndpointInfo::to_json() const {
    nlohmann::json j = {
        {"id", spec.id},
        {"kind", spec.kind},
        {"label", spec.label.empty() ? spec.id : spec.label},
        {"enabled", spec.enabled},
        {"protocol", spec.protocol},
        {"scheme", spec.scheme},
        {"host", spec.host},
        {"port", spec.port},
        {"base_path", spec.base_path},
        {"model", spec.model},
        {"reasoning_effort", spec.reasoning_effort},
        {"temperature", spec.temperature},
        {"slots", spec.slots},
        {"slots_total", slots_total},
        {"slots_busy", slots_busy},
        {"slots_free", slots_free()},
        {"tier", spec.tier},
        {"tier_name", tier_name(spec.tier)},
        {"tier_label", tier_label_zh(spec.tier)},
        {"context", spec.context},
        {"server_context", spec.server_context},
        {"effective_context", effective_context},
        {"max_output", spec.max_output},
        {"tools", spec.tools},
        {"vision", spec.vision},
        {"priority", spec.priority},
        {"tags", spec.tags},
        {"has_api_key", !spec.api_key.empty()},
        {"api_key_env", spec.api_key_env},
        {"control", spec.control},
        {"health_known", health_known},
        {"healthy", healthy},
        {"last_error", last_error},
    };
    return j;
}

// ---------------------------------------------------------------------------
// SlotManager
// ---------------------------------------------------------------------------

bool SlotManager::same_connection(const EndpointSpec & a,
                                  const EndpointSpec & b) {
    return a.kind == b.kind && a.protocol == b.protocol &&
           a.scheme == b.scheme && a.host == b.host && a.port == b.port &&
           a.base_path == b.base_path && a.api_key == b.api_key &&
           a.api_key_env == b.api_key_env && a.model == b.model;
}

bool SlotManager::add(const EndpointSpec & spec_in, std::string & err) {
    EndpointSpec spec = spec_in;
    if (spec.kind == "remote" || spec.kind == "network") spec.kind = "api";
    if (spec.kind == "local_server") spec.kind = "local";
    if (spec.label.empty()) spec.label = spec.id;
    if (!valid_spec(spec, err)) return false;
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto & e : entries_) {
        if (e.spec.id == spec.id) {
            err = "duplicate endpoint id: " + spec.id;
            return false;
        }
        if (spec.is_local() && e.spec.is_local()) {
            err = "only one local controllable endpoint is allowed (already '" +
                  e.spec.id + "')";
            return false;
        }
    }
    Entry e;
    e.spec = std::move(spec);
    entries_.push_back(std::move(e));
    err.clear();
    return true;
}

bool SlotManager::upsert(const EndpointSpec & spec_in, std::string & err) {
    EndpointSpec spec = spec_in;
    if (spec.kind == "remote" || spec.kind == "network") spec.kind = "api";
    if (spec.kind == "local_server") spec.kind = "local";
    if (spec.label.empty()) spec.label = spec.id;
    if (!valid_spec(spec, err)) return false;
    std::lock_guard<std::mutex> lock(mu_);
    size_t existing = SIZE_MAX;
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].spec.id == spec.id) {
            existing = i;
            continue;
        }
        if (spec.is_local() && entries_[i].spec.is_local()) {
            err = "only one local controllable endpoint is allowed (already '" +
                  entries_[i].spec.id + "')";
            return false;
        }
    }
    if (existing == SIZE_MAX) {
        Entry e;
        e.spec = std::move(spec);
        entries_.push_back(std::move(e));
        err.clear();
        return true;
    }
    Entry & cur = entries_[existing];
    const bool same = same_connection(cur.spec, spec);
    if (cur.in_use > 0 && (!same || cur.spec.slots != spec.slots)) {
        err = "endpoint '" + spec.id +
              "' is busy; wait for tasks to finish before changing its "
              "connection or slot count";
        return false;
    }
    if (same) {
        // keep health/probe/in_use state
        cur.spec = std::move(spec);
    } else {
        cur.spec = std::move(spec);
        cur.probed_slots = 0;
        cur.health_known = false;
        cur.healthy = true;
        cur.last_error.clear();
    }
    cv_.notify_all();
    err.clear();
    return true;
}

bool SlotManager::replace_all(const std::vector<EndpointSpec> & specs_in,
                              std::string & err) {
    std::vector<EndpointSpec> specs;
    specs.reserve(specs_in.size());
    int local_count = 0;
    for (const auto & raw : specs_in) {
        EndpointSpec s = raw;
        if (s.kind == "remote" || s.kind == "network") s.kind = "api";
        if (s.kind == "local_server") s.kind = "local";
        if (s.label.empty()) s.label = s.id;
        if (!valid_spec(s, err)) return false;
        if (s.is_local()) ++local_count;
        for (const auto & prev : specs) {
            if (prev.id == s.id) {
                err = "duplicate endpoint id: " + s.id;
                return false;
            }
        }
        specs.push_back(std::move(s));
    }
    if (local_count > 1) {
        err = "only one local controllable endpoint is allowed";
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    // Verify no busy endpoint is removed or reconfigured incompatibly.
    for (const auto & old : entries_) {
        if (old.in_use <= 0) continue;
        const EndpointSpec * next = nullptr;
        for (const auto & s : specs) {
            if (s.id == old.spec.id) {
                next = &s;
                break;
            }
        }
        if (!next) {
            err = "endpoint '" + old.spec.id +
                  "' still has active slots; cannot remove it now";
            return false;
        }
        if (!same_connection(old.spec, *next) ||
            old.spec.slots != next->slots) {
            err = "endpoint '" + old.spec.id +
                  "' is busy; cannot change its connection or slot count now";
            return false;
        }
    }
    std::vector<Entry> next_entries;
    next_entries.reserve(specs.size());
    for (auto & s : specs) {
        Entry e;
        e.spec = std::move(s);
        for (const auto & old : entries_) {
            if (old.spec.id != e.spec.id) continue;
            if (same_connection(old.spec, e.spec)) {
                e.in_use = old.in_use;
                e.probed_slots = old.probed_slots;
                e.health_known = old.health_known;
                e.healthy = old.healthy;
                e.last_error = old.last_error;
                e.owners = old.owners;
            }
            break;
        }
        next_entries.push_back(std::move(e));
    }
    entries_ = std::move(next_entries);
    // Drop leases referencing removed endpoints (they cannot be busy, so this
    // is only defensive).
    leases_.erase(
        std::remove_if(leases_.begin(), leases_.end(),
                       [&](const Lease & l) {
                           return std::none_of(
                               entries_.begin(), entries_.end(),
                               [&](const Entry & e) {
                                   return e.spec.id == l.id;
                               });
                       }),
        leases_.end());
    cv_.notify_all();
    err.clear();
    return true;
}

bool SlotManager::remove(const std::string & id) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->spec.id != id) continue;
        if (it->in_use > 0) return false;
        entries_.erase(it);
        cv_.notify_all();
        return true;
    }
    return false;
}

bool SlotManager::set_enabled(const std::string & id, bool enabled) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto & e : entries_) {
        if (e.spec.id == id) {
            e.spec.enabled = enabled;
            cv_.notify_all();
            return true;
        }
    }
    return false;
}

void SlotManager::update_probe(const std::string & id, bool healthy,
                               int server_context, int total_slots,
                               const std::string & error) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto & e : entries_) {
        if (e.spec.id != id) continue;
        e.health_known = true;
        e.healthy = healthy;
        e.last_error = error;
        if (server_context > 0) e.spec.server_context = server_context;
        // total_slots == 0 keeps the previous probe; a positive value caps the
        // configured capacity (e.g. llama-server --parallel 2 accepts 2 tasks).
        if (total_slots > 0) e.probed_slots = total_slots;
        if (!healthy && e.probed_slots > 0 && total_slots <= 0) {
            // Keep probed capacity so a later healthy probe restores it.
        }
        cv_.notify_all();
        return;
    }
}

int SlotManager::usable_slots(const Entry & e) {
    int n = e.spec.slots;
    if (e.probed_slots > 0 && e.probed_slots < n) n = e.probed_slots;
    if (n < 1) n = 1;
    return n;
}

EndpointInfo SlotManager::snapshot(const Entry & e) {
    EndpointInfo info;
    info.spec = e.spec;
    info.slots_total = usable_slots(e);
    info.slots_busy = e.in_use;
    info.health_known = e.health_known;
    info.healthy = e.healthy;
    info.last_error = e.last_error;
    info.effective_context = e.spec.effective_context();
    return info;
}

bool SlotManager::matches(const Entry & e, const SlotQuery & q) {
    const EndpointSpec & s = e.spec;
    if (!q.include_disabled && !s.enabled) return false;
    if (!q.id.empty() && s.id != q.id) return false;
    if (!q.kind.empty() && s.kind != q.kind) return false;
    if (q.min_tier > 0 && s.tier < q.min_tier) return false;
    if (q.max_tier > 0 && s.tier > q.max_tier) return false;
    if (q.needs_tools && !s.tools) return false;
    if (q.needs_vision && !s.vision) return false;
    if (q.min_context > 0 && s.effective_context() < q.min_context) return false;
    if (!q.tag.empty()) {
        if (std::find(s.tags.begin(), s.tags.end(), q.tag) == s.tags.end()) {
            return false;
        }
    }
    if (q.only_available) {
        if (e.in_use >= usable_slots(e)) return false;
        if (e.health_known && !e.healthy) return false;
    }
    return true;
}

bool SlotManager::satisfies(const Entry & e, const SlotAsk & a) {
    const EndpointSpec & s = e.spec;
    if (a.min_tier > 0 && s.tier < a.min_tier) return false;
    if (a.max_tier > 0 && s.tier > a.max_tier) return false;
    if (a.needs_tools && !s.tools) return false;
    if (a.needs_vision && !s.vision) return false;
    if (a.min_context > 0 && s.effective_context() < a.min_context) return false;
    if (!a.tag.empty()) {
        if (std::find(s.tags.begin(), s.tags.end(), a.tag) == s.tags.end()) {
            return false;
        }
    }
    return true;
}

int SlotManager::pick_locked(const SlotAsk & a, bool require_free,
                             bool & any_satisfying, bool & blocked) const {
    any_satisfying = false;
    blocked = false;

    const Entry * preferred = nullptr;
    if (!a.preferred_id.empty()) {
        for (const auto & e : entries_) {
            if (e.spec.id == a.preferred_id) {
                preferred = &e;
                break;
            }
        }
        if (!preferred && a.strict_preferred) {
            return -1; // unknown preferred endpoint
        }
    }

    auto available = [](const Entry & e) {
        if (!e.spec.enabled) return false;
        if (e.health_known && !e.healthy) return false;
        return true;
    };
    auto free_slot = [](const Entry & e) {
        return e.in_use < usable_slots(e);
    };

    if (preferred && a.strict_preferred) {
        const bool cap_ok = satisfies(*preferred, a);
        any_satisfying = cap_ok;
        if (!cap_ok) return -1;
        const bool avail = available(*preferred);
        if (!avail) {
            blocked = true;
            return -1;
        }
        if (require_free && !free_slot(*preferred)) return -1;
        return (int) (preferred - entries_.data());
    }

    // Pool: every endpoint matching capabilities. With a non-strict preferred
    // id still satisfying capabilities, that endpoint wins when it can serve.
    int best = -1;
    int best_tier = 0;
    int best_priority = 0;
    std::string best_id;
    bool any_available = false;

    for (size_t i = 0; i < entries_.size(); ++i) {
        const Entry & e = entries_[i];
        if (!satisfies(e, a)) continue;
        any_satisfying = true;
        if (!available(e)) continue;
        any_available = true;
        if (require_free && !free_slot(e)) continue;
        const int tier = e.spec.tier;
        const int priority = e.spec.priority;
        bool better = false;
        if (best < 0) {
            better = true;
        } else if (preferred && e.spec.id == preferred->spec.id &&
                   !(entries_[best].spec.id == preferred->spec.id)) {
            better = true;
        } else if (preferred &&
                   entries_[best].spec.id == preferred->spec.id) {
            better = false;
        } else if (a.prefer == TierPreference::Strongest) {
            if (tier != best_tier) better = tier > best_tier;
            else if (priority != best_priority) better = priority > best_priority;
            else better = e.spec.id < best_id;
        } else { // Cheapest: lowest tier that satisfies min_tier
            if (tier != best_tier) better = tier < best_tier;
            else if (priority != best_priority) better = priority > best_priority;
            else better = e.spec.id < best_id;
        }
        if (better) {
            best = (int) i;
            best_tier = tier;
            best_priority = priority;
            best_id = e.spec.id;
        }
    }

    if (best < 0 && any_satisfying && !any_available) blocked = true;
    return best;
}

bool SlotManager::get(const std::string & id, EndpointInfo & out) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto & e : entries_) {
        if (e.spec.id == id) {
            out = snapshot(e);
            return true;
        }
    }
    return false;
}

std::vector<EndpointInfo> SlotManager::list() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<EndpointInfo> out;
    out.reserve(entries_.size());
    for (const auto & e : entries_) out.push_back(snapshot(e));
    return out;
}

std::vector<EndpointInfo> SlotManager::query(const SlotQuery & q) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<EndpointInfo> out;
    for (const auto & e : entries_) {
        if (matches(e, q)) out.push_back(snapshot(e));
    }
    return out;
}

bool SlotManager::local(EndpointInfo & out) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto & e : entries_) {
        if (e.spec.is_local()) {
            out = snapshot(e);
            return true;
        }
    }
    return false;
}

std::string SlotManager::local_id() const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto & e : entries_) {
        if (e.spec.is_local()) return e.spec.id;
    }
    return {};
}

bool SlotManager::acquire(const SlotAsk & ask, SlotGrant & grant) {
    grant = SlotGrant{};
    const SlotAsk a = ask;
    std::unique_lock<std::mutex> lock(mu_);
    const auto deadline_from = [](int wait_ms) {
        if (wait_ms <= 0) {
            return std::chrono::steady_clock::time_point::max();
        }
        return std::chrono::steady_clock::now() +
               std::chrono::milliseconds(wait_ms);
    };
    const auto deadline = deadline_from(a.wait_ms);

    while (true) {
        if (a.cancelled && a.cancelled()) {
            grant.ok = false;
            grant.error = "cancelled";
            return false;
        }
        bool any = false;
        bool blocked = false;
        const int idx = pick_locked(a, true, any, blocked);
        if (idx >= 0 && idx < (int) entries_.size()) {
            Entry & e = entries_[idx];
            ++e.in_use;
            if (!a.owner.empty()) e.owners.push_back(a.owner);
            Lease lease;
            lease.token = next_token_++;
            lease.id = e.spec.id;
            lease.owner = a.owner;
            lease.tier = e.spec.tier;
            leases_.push_back(lease);

            grant.ok = true;
            grant.endpoint_id = e.spec.id;
            grant.token = lease.token;
            grant.tier = e.spec.tier;
            grant.endpoint = snapshot(e);
            grant.error.clear();
            return true;
        }

        if (!any) {
            grant.ok = false;
            if (!a.preferred_id.empty() && a.strict_preferred) {
                bool exists = false;
                for (const auto & e : entries_) {
                    if (e.spec.id == a.preferred_id) exists = true;
                }
                grant.error = exists
                                  ? "endpoint '" + a.preferred_id +
                                        "' does not satisfy the requested capabilities"
                                  : "unknown endpoint '" + a.preferred_id + "'";
            } else {
                grant.error =
                    "no endpoint satisfies the requested capability (min_tier=" +
                    std::to_string(a.min_tier) + ", max_tier=" +
                    std::to_string(a.max_tier) + ")";
            }
            return false;
        }
        if (blocked) {
            grant.ok = false;
            std::string detail;
            for (const auto & e : entries_) {
                if (e.spec.enabled && (e.health_known && !e.healthy) &&
                    !e.last_error.empty()) {
                    if (!detail.empty()) detail += "; ";
                    detail += e.spec.id + ": " + e.last_error;
                }
            }
            grant.error = "no enabled/healthy endpoint satisfies the request";
            if (!detail.empty()) grant.error += " (" + detail + ")";
            return false;
        }
        if (a.wait_ms == 0) {
            grant.ok = false;
            grant.error = "all matching slots are busy";
            return false;
        }
        if (a.wait_ms > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                grant.ok = false;
                grant.error = "timed out waiting for a matching slot";
                return false;
            }
            const auto step = std::min(
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::milliseconds(100)),
                deadline - now);
            cv_.wait_for(lock, step);
        } else {
            // wait_ms < 0: wait for a slot, polling cancellation.
            cv_.wait_for(lock, std::chrono::milliseconds(100));
        }
    }
}

void SlotManager::release(const SlotGrant & grant) {
    if (!grant.ok || grant.token == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = std::find_if(leases_.begin(), leases_.end(),
                           [&](const Lease & l) {
                               return l.token == grant.token &&
                                      l.id == grant.endpoint_id;
                           });
    if (it == leases_.end()) return;
    const std::string id = it->id;
    const std::string owner = it->owner;
    leases_.erase(it);
    for (auto & e : entries_) {
        if (e.spec.id != id) continue;
        if (e.in_use > 0) --e.in_use;
        if (!owner.empty()) {
            auto oit = std::find(e.owners.begin(), e.owners.end(), owner);
            if (oit != e.owners.end()) e.owners.erase(oit);
        }
        break;
    }
    cv_.notify_all();
}

nlohmann::json SlotManager::to_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    nlohmann::json endpoints = nlohmann::json::array();
    std::string local;
    for (const auto & e : entries_) {
        endpoints.push_back(snapshot(e).to_json());
        if (e.spec.is_local()) local = e.spec.id;
    }
    return nlohmann::json{
        {"tiers", tier_table()},
        {"endpoints", endpoints},
        {"local", local},
    };
}

size_t SlotManager::size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return entries_.size();
}

} // namespace runtime

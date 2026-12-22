#include "http.h"

#include "httplib.h"
#include "json.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// Helpers defined in the WinHTTP section further down (same unnamed namespace).
namespace {
std::wstring u8w(const std::string & s);
HINTERNET open_winhttp_session();
long query_status(HINTERNET req);

// The request handle of the in-flight WinHTTP exchange. cancel() may close it
// from another thread, which makes the blocked call fail immediately; the
// worker then sees that `req` no longer matches and must not close it again.
struct WinHttpAbort {
    std::mutex mu;
    HINTERNET req = nullptr;
};

// One HTTP exchange over WinHTTP with streamed delivery. Returns the HTTP
// status, or 0 on transport failure (err set). `on_chunk` may be empty, then
// the body is not collected (callers pass a collecting lambda).
long wh_exchange(const ApiOptions & o, bool post, const std::string & path,
                 const std::vector<std::pair<std::string, std::string>> & headers,
                 const std::string & body, const ChunkFn & on_chunk,
                 std::string & err, WinHttpAbort & abort,
                 const std::atomic<bool> & cancelled) {
    err.clear();
    const bool https = o.scheme == "https";
    const int port = o.port > 0 ? o.port : (https ? 443 : 80);

    HINTERNET session = open_winhttp_session();
    if (!session) {
        err = "WinHttpOpen failed";
        return 0;
    }
    WinHttpSetTimeouts(session, 10000, 10000, 120000, 1800000);
    HINTERNET conn = WinHttpConnect(session, u8w(o.host).c_str(),
                                    (INTERNET_PORT) port, 0);
    if (!conn) {
        err = "connect setup failed";
        WinHttpCloseHandle(session);
        return 0;
    }
    HINTERNET req = WinHttpOpenRequest(
        conn, post ? L"POST" : L"GET", u8w(path).c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        https ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        err = "request setup failed";
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(session);
        return 0;
    }
    {
        std::lock_guard<std::mutex> lock(abort.mu);
        abort.req = req;
    }
    long status = 0;
    bool aborted_by_cancel = false;
    auto finish = [&]() {
        {
            std::lock_guard<std::mutex> lock(abort.mu);
            if (abort.req == req) {
                abort.req = nullptr;
                WinHttpCloseHandle(req);
            } else {
                aborted_by_cancel = true; // cancel() already closed it
            }
        }
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(session);
    };

    std::wstring hdr;
    for (const auto & kv : headers) {
        hdr += u8w(kv.first) + L": " + u8w(kv.second) + L"\r\n";
    }
    if (cancelled.load()) {
        finish();
        err = "cancelled";
        return 0;
    }
    LPVOID body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA
                                   : const_cast<char *>(body.data());
    const DWORD body_len = (DWORD) body.size();
    if (!WinHttpSendRequest(req, hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(),
                            (DWORD) hdr.size(), body_ptr, body_len, body_len, 0)) {
        const DWORD code = GetLastError();
        finish();
        err = cancelled.load() ? "cancelled"
                               : "send failed, err " + std::to_string(code);
        return 0;
    }
    if (!WinHttpReceiveResponse(req, nullptr)) {
        const DWORD code = GetLastError();
        finish();
        err = cancelled.load() ? "cancelled"
                               : "receive failed, err " + std::to_string(code);
        return 0;
    }
    status = query_status(req);
    std::vector<char> buf(64 * 1024);
    while (true) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
        DWORD want = std::min<DWORD>(avail, (DWORD) buf.size());
        DWORD got = 0;
        if (!WinHttpReadData(req, buf.data(), want, &got) || got == 0) break;
        if (on_chunk && !on_chunk(buf.data(), got)) break;
    }
    finish();
    if (aborted_by_cancel || cancelled.load()) {
        err = "cancelled";
        return 0;
    }
    return status;
}

std::string trim_slashes_end(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

} // namespace

// ---------------------------------------------------------------------------
// Chat API client: llama-server (plain http, cpp-httplib) and remote
// OpenAI/Anthropic compatible APIs (https via WinHTTP, bearer/x-api-key auth)
// ---------------------------------------------------------------------------

bool parse_base_url(const std::string & url, ApiOptions & out) {
    std::string rest;
    if (url.rfind("https://", 0) == 0) {
        out.scheme = "https";
        rest = url.substr(8);
    } else if (url.rfind("http://", 0) == 0) {
        out.scheme = "http";
        rest = url.substr(7);
    } else {
        return false;
    }
    const size_t slash = rest.find('/');
    std::string hostport = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string path = slash == std::string::npos ? std::string() : rest.substr(slash);
    out.port = 0;
    const size_t colon = hostport.rfind(':');
    if (colon != std::string::npos && hostport.find(']') == std::string::npos) {
        out.port = atoi(hostport.c_str() + colon + 1);
        hostport = hostport.substr(0, colon);
    }
    if (hostport.empty()) return false;
    out.host = hostport;
    out.base_path = trim_slashes_end(path);
    return true;
}

struct ApiClient::Impl {
    ApiOptions opt;
    bool tls = false;
    std::unique_ptr<httplib::Client> cli; // plain-http transport only
    std::atomic<bool> cancel_requested{false};
    WinHttpAbort abort;

    explicit Impl(const ApiOptions & o) : opt(o) {
        tls = opt.scheme == "https";
        if (!tls) {
            cli = std::make_unique<httplib::Client>(
                opt.host, opt.port > 0 ? opt.port : 80);
            cli->set_connection_timeout(std::chrono::seconds(10));
            // generous read timeout: prompt processing of a long context on CPU
            // can take minutes before the first token is streamed
            cli->set_read_timeout(std::chrono::seconds(1800));
            cli->set_write_timeout(std::chrono::seconds(120));
            // Streaming responses may leave a stale keep-alive socket under load;
            // a fresh connection per request is cheap and much more robust.
            cli->set_keep_alive(false);
            httplib::Headers dh;
            for (const auto & kv : auth_headers()) dh.emplace(kv.first, kv.second);
            if (!dh.empty()) cli->set_default_headers(dh);
        }
    }

    std::vector<std::pair<std::string, std::string>> auth_headers() const {
        std::vector<std::pair<std::string, std::string>> h;
        if (!opt.api_key.empty()) {
            if (opt.protocol == "anthropic") {
                h.emplace_back("x-api-key", opt.api_key);
            } else {
                h.emplace_back("Authorization", "Bearer " + opt.api_key);
            }
        }
        if (opt.protocol == "anthropic") {
            h.emplace_back("anthropic-version", "2023-06-01");
        }
        return h;
    }

    // API root: "/v1" by default (historical), "/" means no prefix.
    std::string root() const {
        if (opt.base_path.empty()) return "/v1";
        if (opt.base_path == "/") return "";
        std::string p = trim_slashes_end(opt.base_path);
        if (p.empty() || p[0] != '/') p = "/" + p;
        return p;
    }

    // GET returning status (0 on transport error) and body.
    long get(const std::string & path, std::string & body) {
        body.clear();
        if (tls) {
            std::string err;
            std::atomic<bool> never{false};
            return wh_exchange(opt, false, path, auth_headers(), "",
                               [&](const char * d, size_t n) {
                                   if (body.size() < (1u << 20)) body.append(d, n);
                                   return true;
                               },
                               err, abort, never);
        }
        auto res = cli->Get(path);
        if (!res) return 0;
        body = res->body;
        return res->status;
    }
};

ApiClient::ApiClient(const std::string & host, int port, const std::string & protocol) {
    ApiOptions o;
    o.host = host;
    o.port = port;
    o.protocol = protocol;
    impl_ = std::make_unique<Impl>(o);
}

ApiClient::ApiClient(const ApiOptions & options)
    : impl_(std::make_unique<Impl>(options)) {}

ApiClient::~ApiClient() = default;

void ApiClient::cancel() {
    impl_->cancel_requested.store(true);
    if (impl_->cli) {
        impl_->cli->stop();
    }
    std::lock_guard<std::mutex> lock(impl_->abort.mu);
    if (impl_->abort.req) {
        WinHttpCloseHandle(impl_->abort.req);
        impl_->abort.req = nullptr;
    }
}

bool ApiClient::health() {
    std::string body;
    if (impl_->opt.remote) {
        // third-party APIs have no /health; an authenticated model listing is
        // the cheapest "reachable and key accepted" probe
        const long st = impl_->get(impl_->root() + "/models", body);
        return st >= 200 && st < 300;
    }
    const long st = impl_->get("/health", body);
    return st == 200 || !get_models().empty();
}

std::vector<std::string> ApiClient::get_models() {
    std::string body;
    const long st = impl_->get(impl_->root() + "/models", body);
    if (st != 200) {
        return {};
    }
    nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.contains("data") || !j["data"].is_array()) {
        return {};
    }
    std::vector<std::string> out;
    for (const auto & m : j["data"]) {
        if (m.contains("id") && m["id"].is_string()) {
            out.push_back(m["id"].get<std::string>());
        }
    }
    return out;
}

int ApiClient::get_n_ctx() {
    if (impl_->opt.remote) {
        return 0; // remote context comes from configuration, not a probe
    }
    std::string body;
    if (impl_->get("/props", body) == 200) {
        nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
        if (!j.is_discarded()) {
            auto settings = j.find("default_generation_settings");
            if (settings != j.end() && settings->is_object()) {
                auto n = settings->find("n_ctx");
                if (n != settings->end() && n->is_number()) {
                    return (int) n->get<int64_t>();
                }
            }
        }
    }
    std::string models_body;
    if (impl_->get(impl_->root() + "/models", models_body) == 200) {
        nlohmann::json models_json = nlohmann::json::parse(models_body, nullptr, false);
        if (!models_json.is_discarded() && models_json.contains("data") && models_json["data"].is_array()) {
            for (const auto & model : models_json["data"]) {
                if (model.contains("meta") && model["meta"].is_object()) {
                    auto n = model["meta"].find("n_ctx");
                    if (n != model["meta"].end() && n->is_number()) {
                        return (int) n->get<int64_t>();
                    }
                }
            }
        }
    }
    return 0;
}

ServerCaps ApiClient::get_caps() {
    ServerCaps c;
    if (impl_->opt.remote) {
        return c; // nothing to probe on a third-party API
    }
    std::string body;
    if (impl_->get("/props", body) == 200) {
        nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
        if (!j.is_discarded()) {
            auto s = j.find("default_generation_settings");
            if (s != j.end() && s->is_object()) {
                auto n = s->find("n_ctx");
                if (n != s->end() && n->is_number()) {
                    c.n_ctx = (int) n->get<int64_t>();
                }
                auto p = s->find("params");
                if (p != s->end() && p->is_object()) {
                    auto np = p->find("n_predict");
                    if (np != p->end() && np->is_number()) {
                        c.n_predict = (int) np->get<int64_t>();
                    }
                }
            }
            auto ts = j.find("total_slots");
            if (ts != j.end() && ts->is_number()) {
                c.total_slots = (int) ts->get<int64_t>();
            }
            auto caps = j.find("chat_template_caps");
            if (caps != j.end() && caps->is_object()) {
                auto flag = [&](const char * key) {
                    auto f = caps->find(key);
                    return f != caps->end() && f->is_boolean() && f->get<bool>();
                };
                c.tools = flag("supports_tools");
                c.parallel_tool_calls = flag("supports_parallel_tool_calls");
                c.system_role = flag("supports_system_role");
            }
            auto md = j.find("modalities");
            if (md != j.end() && md->is_object()) {
                auto v = md->find("vision");
                c.vision = v != md->end() && v->is_boolean() && v->get<bool>();
            }
            auto bi = j.find("build_info");
            if (bi != j.end() && bi->is_string()) {
                c.build = bi->get<std::string>();
            }
        }
    }
    if (c.n_ctx == 0) {
        c.n_ctx = get_n_ctx();
    }
    return c;
}

long ApiClient::messages(const std::string & body, const ChunkFn & on_chunk,
                        std::string & err, std::string & err_body) {
    err.clear();
    err_body.clear();
    impl_->cancel_requested.store(false);

    bool got_any = false;
    bool saw_sse = false;
    auto receiver = [&](const char * data, size_t len) -> bool {
        got_any = true;
        if (!saw_sse) {
            const std::string chunk(data, std::min<size_t>(len, 64));
            saw_sse = chunk.find("data:") != std::string::npos ||
                      chunk.find("event:") != std::string::npos;
        }
        // keep the response head around for error reporting
        if (err_body.size() < 16384) {
            err_body.append(data, std::min(len, 16384 - err_body.size()));
        }
        return on_chunk ? on_chunk(data, len) : true;
    };

    // Retry only when the server rejected the request before streaming began:
    // a 429/5xx JSON error body is safe to replay, a half-streamed response is
    // not. This turns transient server restarts into a short pause rather than
    // an aborted task.
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (impl_->cancel_requested.load()) {
            return 0;
        }
        got_any = false;
        saw_sse = false;
        err_body.clear();
        err.clear();
        const bool anthropic = impl_->opt.protocol == "anthropic";
        const std::string path =
            impl_->root() + (anthropic ? "/messages" : "/chat/completions");

        long status = 0;
        std::string transport_err;
        if (impl_->tls) {
            auto headers = impl_->auth_headers();
            headers.emplace_back("Content-Type", "application/json");
            headers.emplace_back("Accept", "text/event-stream");
            status = wh_exchange(impl_->opt, true, path, headers, body, receiver,
                                 transport_err, impl_->abort,
                                 impl_->cancel_requested);
        } else {
            httplib::Headers headers{{"Accept", "text/event-stream"}};
            auto res = impl_->cli->Post(path, headers, body, "application/json",
                                        receiver);
            if (res) {
                status = res->status;
            } else {
                transport_err = httplib::to_string(res.error());
            }
        }
        if (impl_->cancel_requested.load()) {
            err = "cancelled";
            return 0;
        }
        if (status > 0) {
            const bool retryable = status == 429 || status == 500 || status == 502 ||
                                   status == 503 || status == 504;
            if (retryable && !saw_sse && attempt < 2) {
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(250 * (1 << attempt)));
                continue;
            }
            return status;
        }
        err = transport_err;
        if (got_any) {
            break; // never replay a half-streamed response
        }
        if (attempt < 2) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(250 * (1 << attempt)));
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// URL fetch via WinHTTP (http and https)
// ---------------------------------------------------------------------------

namespace {

std::wstring u8w(const std::string & s) {
    if (s.empty()) {
        return {};
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w((size_t) n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), &w[0], n);
    return w;
}

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() {
        if (h) {
            WinHttpCloseHandle(h);
        }
    }
};

long query_status(HINTERNET req) {
    DWORD st = 0;
    DWORD sz = sizeof(st);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
    return (long) st;
}

HINTERNET open_winhttp_session() {
    // Use the same proxy as Edge/IE when configured (common on machines that
    // need a local SOCKS/HTTP proxy for outbound access). WinHTTP's "default
    // proxy" alone reads the machine-wide WinHTTP setting, which is often
    // direct even when the user's browser uses a proxy.
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG pi{};
    const BOOL have = WinHttpGetIEProxyConfigForCurrentUser(&pi);
    HINTERNET session = nullptr;
    if (have && pi.lpszProxy && pi.lpszProxy[0]) {
        session = WinHttpOpen(L"turbo-agent/1.0", WINHTTP_ACCESS_TYPE_NAMED_PROXY,
                              pi.lpszProxy, pi.lpszProxyBypass, 0);
    } else {
        session = WinHttpOpen(L"turbo-agent/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (have) {
        if (pi.lpszProxy) GlobalFree(pi.lpszProxy);
        if (pi.lpszProxyBypass) GlobalFree(pi.lpszProxyBypass);
        if (pi.lpszAutoConfigUrl) GlobalFree(pi.lpszAutoConfigUrl);
    }
    return session;
}

bool do_request(const std::wstring & host, INTERNET_PORT port, bool https,
                const std::wstring & path, const wchar_t * method,
                const std::string & body, const wchar_t * extra_headers,
                HttpResponse & res, const ChunkFn & on_chunk, size_t max_bytes) {
    Handle session{ open_winhttp_session() };
    if (!session.h) {
        res.error = "WinHttpOpen failed";
        return false;
    }
    WinHttpSetTimeouts(session.h, 10000, 10000, 30000, 60000);

    Handle conn{ WinHttpConnect(session.h, host.c_str(), port, 0) };
    if (!conn.h) {
        res.error = "connect setup failed";
        return false;
    }

    Handle req{ WinHttpOpenRequest(conn.h, method, path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0) };
    if (!req.h) {
        res.error = "request setup failed";
        return false;
    }

    // Follow standard HTTP redirects (for example vendor spec pages that
    // return 302 to a locale-specific URL). Without this WinHTTP reports 302
    // as a terminal response and the agent may retry the same URL forever.
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(req.h, WINHTTP_OPTION_REDIRECT_POLICY,
                     &redirect_policy, sizeof(redirect_policy));

    static const wchar_t * kDefaultHeaders =
        L"User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
        L"AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0 Safari/537.36\r\n"
        L"Accept: text/html,application/json;q=0.9,*/*;q=0.8\r\n";
    const wchar_t * headers = extra_headers ? extra_headers : kDefaultHeaders;
    LPCVOID body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA : body.data();
    DWORD body_len = (DWORD) body.size();
    if (!WinHttpSendRequest(req.h, headers,
                            (DWORD) wcslen(headers),
                            const_cast<LPVOID>(body_ptr), body_len, body_len, 0)) {
        res.error = "send failed, err " + std::to_string(GetLastError());
        return false;
    }
    if (!WinHttpReceiveResponse(req.h, nullptr)) {
        res.error = "receive failed, err " + std::to_string(GetLastError());
        return false;
    }
    res.status = query_status(req.h);

    DWORD avail = 0;
    std::vector<char> buf(64 * 1024);
    while (WinHttpQueryDataAvailable(req.h, &avail) && avail > 0) {
        size_t want = (size_t) avail < buf.size() ? (size_t) avail : buf.size();
        DWORD got = 0;
        if (!WinHttpReadData(req.h, buf.data(), (DWORD) want, &got) || got == 0) {
            break;
        }
        if (on_chunk) {
            if (!on_chunk(buf.data(), got)) {
                return true; // aborted by caller, not an error
            }
        } else {
            if (res.body.size() + got > max_bytes) {
                got = (DWORD) (max_bytes > res.body.size() ? max_bytes - res.body.size() : 0);
            }
            if (got == 0) {
                break;
            }
            res.body.append(buf.data(), got);
        }
        avail = 0;
    }
    return true;
}

} // namespace

HttpResponse http_get_url(const std::string & url, size_t max_bytes) {
    HttpResponse res;

    std::string rest;
    bool https = false;
    if (url.rfind("https://", 0) == 0) {
        https = true;
        rest = url.substr(8);
    } else if (url.rfind("http://", 0) == 0) {
        rest = url.substr(7);
    } else {
        res.error = "unsupported URL scheme";
        return res;
    }

    size_t path_pos = rest.find('/');
    std::string hostport = path_pos == std::string::npos ? rest : rest.substr(0, path_pos);
    std::string path = path_pos == std::string::npos ? "/" : rest.substr(path_pos);

    int port = https ? 443 : 80;
    size_t colon = hostport.find(':');
    if (colon != std::string::npos) {
        port = atoi(hostport.c_str() + colon + 1);
        hostport = hostport.substr(0, colon);
    }

    do_request(u8w(hostport), (INTERNET_PORT) port, https, u8w(path), L"GET", "",
               nullptr, res, nullptr, max_bytes);
    return res;
}

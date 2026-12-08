#include "http.h"

#include "httplib.h"
#include "json.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// llama-server API client (cpp-httplib)
// ---------------------------------------------------------------------------

struct ApiClient::Impl {
    httplib::Client cli;
    std::string protocol;
    std::atomic<bool> cancel_requested{false};

    Impl(const std::string & host, int port, const std::string & protocol)
        : cli(host, port), protocol(protocol) {
        cli.set_connection_timeout(std::chrono::seconds(10));
        // generous read timeout: prompt processing of a long context on CPU
        // can take minutes before the first token is streamed
        cli.set_read_timeout(std::chrono::seconds(1800));
        cli.set_write_timeout(std::chrono::seconds(120));
        // Streaming responses may leave a stale keep-alive socket under load;
        // a fresh local connection per request is cheap and much more robust.
        cli.set_keep_alive(false);
    }
};

ApiClient::ApiClient(const std::string & host, int port, const std::string & protocol)
    : impl_(std::make_unique<Impl>(host, port, protocol)) {}

ApiClient::~ApiClient() = default;

void ApiClient::cancel() {
    impl_->cancel_requested.store(true);
    impl_->cli.stop();
}

bool ApiClient::health() {
    auto res = impl_->cli.Get("/health");
    return (res && res->status == 200) || !get_models().empty();
}

std::vector<std::string> ApiClient::get_models() {
    auto res = impl_->cli.Get("/v1/models");
    if (!res || res->status != 200) {
        return {};
    }
    nlohmann::json j = nlohmann::json::parse(res->body, nullptr, false);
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
    auto res = impl_->cli.Get("/props");
    if (res && res->status == 200) {
        nlohmann::json j = nlohmann::json::parse(res->body, nullptr, false);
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
    auto res_models = impl_->cli.Get("/v1/models");
    if (res_models && res_models->status == 200) {
        nlohmann::json models_json = nlohmann::json::parse(res_models->body, nullptr, false);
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
    auto res = impl_->cli.Get("/props");
    if (res && res->status == 200) {
        nlohmann::json j = nlohmann::json::parse(res->body, nullptr, false);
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
        const char * path = impl_->protocol == "anthropic" ? "/v1/messages" : "/v1/chat/completions";
        httplib::Headers headers{{"Accept", "text/event-stream"}};
        if (impl_->protocol == "anthropic") {
            headers.emplace("anthropic-version", "2023-06-01");
        }
        auto res = impl_->cli.Post(path, headers,
                                   body, "application/json", receiver);
        if (impl_->cancel_requested.load()) {
            err = "cancelled";
            return 0;
        }
        if (res) {
            const long status = res->status;
            const bool retryable = status == 429 || status == 500 || status == 502 ||
                                   status == 503 || status == 504;
            if (retryable && !saw_sse && attempt < 2) {
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(250 * (1 << attempt)));
                continue;
            }
            return status;
        }
        err = httplib::to_string(res.error());
        if (impl_->cancel_requested.load()) {
            err = "cancelled";
            return 0;
        }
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

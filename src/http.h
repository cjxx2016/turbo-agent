#pragma once

// llama-server API client (cpp-httplib, keep-alive, SSE streaming)
// plus WinHTTP-based GET for external http(s) URLs (system TLS, no OpenSSL)

#include <functional>
#include <memory>
#include <string>
#include <vector>

struct HttpResponse {
    long status = 0;
    std::string body;
    std::string error;
    bool ok() const { return error.empty() && status >= 200 && status < 300; }
};

// what the server reports about the loaded model; zeros/false when unknown
struct ServerCaps {
    int n_ctx = 0;
    int n_predict = -1;   // -1 when the server does not cap the completion length
    int total_slots = 0;
    bool tools = false;
    bool parallel_tool_calls = false;
    bool system_role = false;
    bool vision = false;
    std::string build;
};

// raw response bytes as they arrive; return false to abort
using ChunkFn = std::function<bool(const char * data, size_t len)>;

// Where and how an ApiClient talks. The default (http, no key, no base path)
// is the historical llama-server behaviour. Remote APIs set scheme/base_path/
// api_key: https goes through WinHTTP (system TLS, system proxy) and the
// llama-specific /health and /props probes are replaced by GET <base>/models.
struct ApiOptions {
    std::string scheme = "http";   // http | https
    std::string host = "127.0.0.1";
    int port = 0;                  // 0 = 80/443 by scheme
    std::string protocol = "openai"; // openai | anthropic
    std::string base_path;         // e.g. "/v1"; empty = "/v1" (historical default)
    std::string api_key;           // Bearer (openai) / x-api-key (anthropic); never logged
    bool remote = false;           // true: third-party API (no /health, /props)
};

class ApiClient {
public:
    ApiClient(const std::string & host, int port, const std::string & protocol);
    explicit ApiClient(const ApiOptions & options);
    ~ApiClient();
    ApiClient(const ApiClient &) = delete;
    ApiClient & operator=(const ApiClient &) = delete;

    bool health();

    // model ids from /v1/models, empty vector on failure
    std::vector<std::string> get_models();

    // per-slot context size from /props, 0 on failure or unknown
    int get_n_ctx();

    // model and template capabilities from /props
    ServerCaps get_caps();

    // Abort the active request and suppress cancellation-triggered retries.
    void cancel();

    // POST a protocol-specific messages request and stream raw response bytes.
    // Returns HTTP status, or 0 on transport failure (err set).
    // err_body holds the response head when the server replied with an error.
    long messages(const std::string & body, const ChunkFn & on_chunk,
                  std::string & err, std::string & err_body);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// GET an absolute http(s) URL, cap response size
HttpResponse http_get_url(const std::string & url, size_t max_bytes);

// Split "https://host[:port]/base/path" into ApiOptions fields. Returns false
// when the scheme is missing/unsupported. Does not touch protocol/api_key.
bool parse_base_url(const std::string & url, ApiOptions & out);

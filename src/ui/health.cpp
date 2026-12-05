#include "health.h"

#include <windows.h>
#include <winhttp.h>

namespace ui {

namespace {

std::wstring widen(const std::string & s) {
    if (s.empty()) {
        return {};
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
    if (n <= 0) {
        return {};
    }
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

bool is_local(const std::string & host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

} // namespace

ServerHealth probe_server(const std::string & host, int port, int timeout_ms) {
    if (timeout_ms < 100) {
        timeout_ms = 100;
    }
    Handle session{WinHttpOpen(L"turbo-agent/1.0 (health)",
                               is_local(host) ? WINHTTP_ACCESS_TYPE_NO_PROXY
                                              : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (!session.h) {
        return ServerHealth::Down;
    }
    WinHttpSetTimeouts(session.h, timeout_ms, timeout_ms, timeout_ms, timeout_ms * 2);

    Handle conn{WinHttpConnect(session.h, widen(host).c_str(), (INTERNET_PORT) port, 0)};
    if (!conn.h) {
        return ServerHealth::Down;
    }
    Handle req{WinHttpOpenRequest(conn.h, L"GET", L"/health", nullptr, WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES, 0)};
    if (!req.h) {
        return ServerHealth::Down;
    }
    if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        return ServerHealth::Down;
    }
    if (!WinHttpReceiveResponse(req.h, nullptr)) {
        return ServerHealth::Down;
    }
    DWORD status = 0;
    DWORD size = sizeof(status);
    if (!WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                             WINHTTP_NO_HEADER_INDEX)) {
        return ServerHealth::Unknown;
    }
    if (status == 200) {
        return ServerHealth::Ready;
    }
    if (status == 503) {
        return ServerHealth::Loading;
    }
    return ServerHealth::Unknown;
}

} // namespace ui

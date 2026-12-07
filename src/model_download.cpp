// Native ModelScope downloader for the packaged GGUF files.
//
// Reads server/config/common.env, probes the ModelScope resolve endpoint with
// a one-byte Range request, then downloads missing files with eight parallel
// HTTP ranges. Each segment keeps a .partN progress file, so an interrupted
// download resumes from the last completed chunk.

#include <windows.h>
#include <winhttp.h>
#include <winioctl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct Config {
    fs::path file;
    fs::path root;
    std::map<std::string, std::string> values;
};

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() { if (h) WinHttpCloseHandle(h); }
    Handle() = default;
    explicit Handle(HINTERNET handle) : h(handle) {}
    Handle(const Handle &) = delete;
    Handle & operator=(const Handle &) = delete;
    Handle(Handle && o) noexcept : h(o.h) { o.h = nullptr; }
    Handle & operator=(Handle && o) noexcept {
        if (this != &o) {
            if (h) WinHttpCloseHandle(h);
            h = o.h;
            o.h = nullptr;
        }
        return *this;
    }
};

std::string trim(std::string s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

std::wstring widen(const std::string & s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w((size_t) n, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), &w[0], n);
    return w;
}

bool load_config(const fs::path & file, Config & cfg, std::string & err) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        err = "cannot open config: " + file.u8string();
        return false;
    }
    cfg.file = fs::absolute(file).u8string();
    cfg.root = cfg.file.parent_path().parent_path();
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        cfg.values[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }
    return true;
}

std::string value(const Config & cfg, const std::string & key,
                  const std::string & fallback = {}) {
    auto it = cfg.values.find(key);
    return it == cfg.values.end() || it->second.empty() ? fallback : it->second;
}

fs::path local_path(const Config & cfg, const std::string & value) {
    fs::path p = fs::u8path(value);
    return p.is_absolute() ? p : (cfg.root / p);
}

bool parse_url(const std::string & url, std::wstring & host, INTERNET_PORT & port,
               std::wstring & path, bool & secure, std::string & err) {
    const std::wstring wurl = widen(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD) -1;
    uc.dwUrlPathLength = (DWORD) -1;
    uc.dwExtraInfoLength = (DWORD) -1;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) {
        err = "invalid URL: " + url;
        return false;
    }
    host.assign(uc.lpszHostName, uc.dwHostNameLength);
    path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength) path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    port = uc.nPort;
    secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
    return true;
}

Handle open_session() {
    Handle session{WinHttpOpen(L"turbo-agent-model-download/1.0",
                               WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (session.h) {
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(session.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
        WinHttpSetTimeouts(session.h, 30000, 30000, 60000, 60000);
    }
    return session;
}

bool open_request(const std::string & url, const std::wstring & range,
                  Handle & session, Handle & conn, Handle & req,
                  std::string & err) {
    std::wstring host, path;
    INTERNET_PORT port = 0;
    bool secure = false;
    if (!parse_url(url, host, port, path, secure, err)) return false;
    session = open_session();
    if (!session.h) {
        err = "cannot open WinHTTP session";
        return false;
    }
    conn.h = WinHttpConnect(session.h, host.c_str(), port, 0);
    if (!conn.h) {
        err = "cannot connect to host";
        return false;
    }
    req.h = WinHttpOpenRequest(conn.h, L"GET", path.c_str(), nullptr,
                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                               secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req.h) {
        err = "cannot create HTTP request";
        return false;
    }
    if (!range.empty() &&
        !WinHttpAddRequestHeaders(req.h, range.c_str(), (DWORD) -1,
                                  WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
        err = "cannot set Range header";
        return false;
    }
    return true;
}

DWORD status_code(HINTERNET req) {
    DWORD status = 0;
    DWORD size = sizeof(status);
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                             WINHTTP_NO_HEADER_INDEX)) {
        return 0;
    }
    return status;
}

std::wstring header(HINTERNET req, LPCWSTR name) {
    DWORD size = 0;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, name,
                        WINHTTP_NO_OUTPUT_BUFFER, &size, WINHTTP_NO_HEADER_INDEX);
    if (size == 0) return {};
    std::wstring out(size / sizeof(wchar_t) + 1, L'\0');
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, name,
                             &out[0], &size, WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    out.resize(wcslen(out.c_str()));
    return out;
}

bool query_total(const std::string & url, unsigned long long & total, std::string & err) {
    Handle session, conn, req;
    if (!open_request(url, L"Range: bytes=0-0", session, conn, req, err)) return false;
    if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr)) {
        err = "HTTP request failed";
        return false;
    }
    const DWORD status = status_code(req.h);
    const std::wstring cr = header(req.h, L"Content-Range");
    const size_t slash = cr.find(L'/');
    if (slash != std::wstring::npos) {
        total = wcstoull(cr.c_str() + slash + 1, nullptr, 10);
        if (total > 0) return true;
    }
    if (status == 200) {
        DWORD len = 0;
        DWORD sz = sizeof(len);
        if (WinHttpQueryHeaders(req.h, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &len, &sz,
                                WINHTTP_NO_HEADER_INDEX) && len > 0) {
            total = len;
            return true;
        }
    }
    err = "unexpected HTTP status " + std::to_string(status);
    return false;
}

unsigned long long read_progress(const fs::path & path) {
    std::ifstream in(path);
    unsigned long long v = 0;
    if (in) in >> v;
    return v;
}

void write_progress(const fs::path & path, unsigned long long value) {
    std::ofstream out(path, std::ios::trunc);
    if (out) out << value;
}

bool download_segment(const std::string & url, const fs::path & target,
                      unsigned long long offset, unsigned long long length,
                      const fs::path & progress, std::atomic<long long> & done,
                      std::string & err) {
    if (length == 0) return true;
    unsigned long long already = read_progress(progress);
    if (already > length) already = 0;
    if (already == length) return true;
    const unsigned long long start = offset + already;
    const unsigned long long end = offset + length - 1;
    const std::wstring range = L"Range: bytes=" + std::to_wstring(start) +
                               L"-" + std::to_wstring(end);
    Handle session, conn, req;
    if (!open_request(url, range, session, conn, req, err)) return false;
    if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr)) {
        err = "download request failed";
        return false;
    }
    const DWORD status = status_code(req.h);
    if (status != 206 && !(status == 200 && start == 0)) {
        err = "range request returned HTTP " + std::to_string(status);
        return false;
    }
    HANDLE file = CreateFileW(target.c_str(), GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        err = "cannot open target file";
        return false;
    }
    LARGE_INTEGER pos{};
    pos.QuadPart = (LONGLONG) start;
    if (!SetFilePointerEx(file, pos, nullptr, FILE_BEGIN)) {
        CloseHandle(file);
        err = "cannot seek target file";
        return false;
    }
    unsigned long long written = already;
    unsigned long long since_sync = 0;
    std::vector<char> buf(1024 * 1024);
    while (written < length) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.h, &avail) || avail == 0) {
            CloseHandle(file);
            err = "connection ended before segment completed";
            return false;
        }
        const DWORD want = std::min<DWORD>(avail, (DWORD) buf.size());
        DWORD read = 0;
        if (!WinHttpReadData(req.h, buf.data(), want, &read) || read == 0) {
            CloseHandle(file);
            err = "read failed";
            return false;
        }
        DWORD wrote = 0;
        if (!WriteFile(file, buf.data(), read, &wrote, nullptr) || wrote != read) {
            CloseHandle(file);
            err = "write failed";
            return false;
        }
        written += wrote;
        done += wrote;
        since_sync += wrote;
        if (since_sync >= 4 * 1024 * 1024 || written == length) {
            write_progress(progress, written);
            since_sync = 0;
        }
    }
    CloseHandle(file);
    write_progress(progress, written);
    return true;
}

bool download_file(const std::string & url, const fs::path & target,
                   unsigned long long total, std::string & err) {
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    // Never expose a preallocated target as if it were complete: write to a
    // .download file and rename it into place only after every segment is done.
    const fs::path part_target = fs::path(target.wstring() + L".download");
    HANDLE file = CreateFileW(part_target.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        err = "cannot create " + target.u8string();
        return false;
    }
    // Sparse allocation keeps an interrupted preallocated download small on
    // disk; the final file is fully written before the rename.
    DWORD sparse_bytes = 0;
    DeviceIoControl(file, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0,
                    &sparse_bytes, nullptr);
    LARGE_INTEGER size{};
    GetFileSizeEx(file, &size);
    if (size.QuadPart != (LONGLONG) total) {
        LARGE_INTEGER end{};
        end.QuadPart = (LONGLONG) total;
        SetFilePointerEx(file, end, nullptr, FILE_BEGIN);
        SetEndOfFile(file);
    }
    CloseHandle(file);

    const int parts = total >= 64ull * 1024 * 1024 ? 8 : 1;
    std::atomic<long long> done{0};
    std::atomic<int> active{parts};
    std::atomic<bool> failed{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < parts; ++i) {
        const unsigned long long begin = total * (unsigned long long) i / parts;
        const unsigned long long end = total * (unsigned long long) (i + 1) / parts;
        const fs::path progress = fs::path(part_target.wstring() + L".part" + std::to_wstring(i));
        threads.emplace_back([&, begin, end, progress]() {
            std::string e;
            bool ok = false;
            for (int attempt = 0; attempt < 5 && !failed.load(); ++attempt) {
                if (download_segment(url, part_target, begin, end - begin, progress, done, e)) {
                    ok = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            if (!ok) {
                failed.store(true);
                if (!e.empty()) std::fprintf(stderr, "\n[download] segment failed: %s\n", e.c_str());
            }
            active.fetch_sub(1);
        });
    }

    const auto t0 = std::chrono::steady_clock::now();
    while (active.load() > 0) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const double pct = total ? (100.0 * done.load() / total) : 0.0;
        const double secs = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - t0).count();
        const double mb = done.load() / (1024.0 * 1024.0);
        std::printf("\r[download] %s  %5.1f%%  %.1f/%.1f MB  %.1f MB/s",
                    target.filename().u8string().c_str(), pct, mb,
                    total / (1024.0 * 1024.0), secs > 0 ? mb / secs : 0.0);
        std::fflush(stdout);
    }
    for (auto & t : threads) t.join();
    std::printf("\n");
    if (failed.load()) {
        err = "download did not complete";
        return false;
    }
    for (int i = 0; i < parts; ++i) {
        std::error_code ec2;
        fs::remove(fs::path(part_target.wstring() + L".part" + std::to_wstring(i)), ec2);
    }
    if (!MoveFileExW(part_target.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        err = "cannot move completed download into place";
        return false;
    }
    return true;
}

bool file_ok(const fs::path & p, unsigned long long expected = 0) {
    std::error_code ec;
    if (!fs::exists(p, ec) || !fs::is_regular_file(p, ec)) return false;
    const auto size = fs::file_size(p, ec);
    if (ec) return false;
    if (expected > 0) return size == expected;
    return size > 0;
}

std::string model2_value(const Config & cfg) {
    std::string m2 = value(cfg, "MODEL_SHARD2");
    if (!m2.empty()) return m2;
    std::string m = value(cfg, "MODEL");
    const std::string from = "00001-of-00002";
    const size_t p = m.find(from);
    if (p != std::string::npos) {
        m.replace(p, from.size(), "00002-of-00002");
        return m;
    }
    return {};
}

} // namespace

int main(int argc, char ** argv) {
    std::string config_arg;
    bool check_only = false;
    bool clean_only = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--config" && i + 1 < argc) config_arg = argv[++i];
        else if (a == "--check") check_only = true;
        else if (a == "--clean") clean_only = true;
        else if (a == "--help" || a == "-h") {
            std::printf("model-download --config server/config/common.env [--check|--clean]\n");
            return 0;
        }
    }
    if (config_arg.empty()) {
        std::fprintf(stderr, "model-download: --config is required\n");
        return 2;
    }
    Config cfg;
    std::string err;
    if (!load_config(fs::u8path(config_arg), cfg, err)) {
        std::fprintf(stderr, "model-download: %s\n", err.c_str());
        return 2;
    }
    const std::string base = value(cfg, "DOWNLOAD_BASE", "https://modelscope.cn");
    const std::string repo = value(cfg, "DOWNLOAD_REPO", "unsloth/Qwen4-35B-A3B-GGUF");
    const std::string rev = value(cfg, "DOWNLOAD_REVISION", "master");
    const std::string dir = value(cfg, "DOWNLOAD_DIR", "UD-IQ3_XXS");
    const std::string model = value(cfg, "MODEL");
    const std::string model2 = model2_value(cfg);
    const std::string mmproj = value(cfg, "MMPROJ");
    if (model.empty() || model2.empty() || mmproj.empty()) {
        std::fprintf(stderr, "model-download: MODEL / MODEL_SHARD2 / MMPROJ missing in config\n");
        return 2;
    }
    struct Item {
        fs::path target;
        std::string repo_path;
        unsigned long long expected = 0;
    };
    auto repo_path = [&](const std::string & key, const std::string & fallback) {
        return value(cfg, key, fallback);
    };
    auto expected_size = [&](const std::string & key) -> unsigned long long {
        const std::string v = value(cfg, key);
        return v.empty() ? 0 : std::strtoull(v.c_str(), nullptr, 10);
    };
    const std::vector<Item> items = {
        {local_path(cfg, model),
         repo_path("DOWNLOAD_MODEL_PATH", dir + "/" + fs::u8path(model).filename().u8string()),
         expected_size("MODEL_SIZE")},
        {local_path(cfg, model2),
         repo_path("DOWNLOAD_MODEL2_PATH", dir + "/" + fs::u8path(model2).filename().u8string()),
         expected_size("MODEL2_SIZE")},
        {local_path(cfg, mmproj),
         repo_path("DOWNLOAD_MMPROJ_PATH", fs::u8path(mmproj).filename().u8string()),
         expected_size("MMPROJ_SIZE")},
    };
    if (clean_only) {
        for (const auto & item : items) {
            std::error_code ec;
            const fs::path part = fs::path(item.target.wstring() + L".download");
            fs::remove(part, ec);
            for (int i = 0; i < 16; ++i) {
                std::error_code ec2;
                fs::remove(fs::path(part.wstring() + L".part" + std::to_wstring(i)), ec2);
            }
            std::printf("[model] cleaned partial download for %s\n",
                        item.target.filename().u8string().c_str());
        }
        return 0;
    }
    bool missing = false;
    for (const auto & item : items) {
        if (!file_ok(item.target, item.expected)) {
            missing = true;
            std::printf("[model] missing: %s\n", item.target.u8string().c_str());
        }
    }
    if (check_only) {
        return missing ? 1 : 0;
    }
    if (!missing) {
        std::printf("[model] all model files are present\n");
        return 0;
    }

    std::string base_clean = base;
    while (!base_clean.empty() && base_clean.back() == '/') base_clean.pop_back();
    unsigned long long needed = 0;
    std::vector<unsigned long long> totals;
    for (const auto & item : items) {
        if (file_ok(item.target, item.expected)) {
            totals.push_back(0);
            continue;
        }
        const std::string url = base_clean + "/models/" + repo + "/resolve/" + rev +
                                "/" + item.repo_path + "?download=true";
        unsigned long long total = 0;
        if (!query_total(url, total, err)) {
            std::fprintf(stderr, "[model] size probe failed for %s: %s\n",
                         item.repo_path.c_str(), err.c_str());
            return 1;
        }
        totals.push_back(total);
        needed += total;
    }
    std::error_code ec;
    fs::create_directories(items.front().target.parent_path(), ec);
    ULARGE_INTEGER free_bytes{};
    if (GetDiskFreeSpaceExW(items.front().target.parent_path().c_str(), &free_bytes, nullptr, nullptr)) {
        if (free_bytes.QuadPart < needed + 1024ull * 1024 * 1024) {
            std::fprintf(stderr,
                         "[model] not enough disk space: need %.1f GB, free %.1f GB\n",
                         needed / (1024.0 * 1024 * 1024),
                         free_bytes.QuadPart / (1024.0 * 1024 * 1024));
            return 1;
        }
    }

    for (size_t i = 0; i < items.size(); ++i) {
        if (totals[i] == 0) continue;
        const std::string url = base_clean + "/models/" + repo + "/resolve/" + rev +
                                "/" + items[i].repo_path + "?download=true";
        std::printf("[model] downloading %s (%llu MB) from ModelScope\n",
                    items[i].repo_path.c_str(), totals[i] / (1024ull * 1024ull));
        if (!download_file(url, items[i].target, totals[i], err)) {
            std::fprintf(stderr, "[model] download failed: %s\n", err.c_str());
            return 1;
        }
        if (!file_ok(items[i].target, items[i].expected)) {
            std::fprintf(stderr, "[model] downloaded file is missing or empty: %s\n",
                         items[i].target.u8string().c_str());
            return 1;
        }
    }
    std::printf("[model] all model files downloaded\n");
    return 0;
}

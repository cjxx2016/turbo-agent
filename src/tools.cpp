#include "tools.h"
#include "http.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

namespace tools {

std::string cwd;

namespace {

std::atomic<bool> * g_cancel = nullptr;
CheckpointState g_checkpoint;

bool cancelled(const Context & ctx) {
    return ctx.cancel != nullptr && ctx.cancel->load();
}

bool cancelled_legacy() {
    return g_cancel != nullptr && g_cancel->load();
}

Context & legacy_context() {
    thread_local Context ctx;
    ctx.workspace = cwd;
    ctx.cancel = g_cancel;
    ctx.checkpoint = &g_checkpoint;
    return ctx;
}

} // namespace

void set_cancel_flag(std::atomic<bool> * flag) {
    g_cancel = flag;
}

bool cancel_requested() {
    return cancelled_legacy();
}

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

std::string wu8(const std::wstring & w) {
    if (w.empty()) {
        return {};
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t) n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

bool is_valid_utf8(const std::string & s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t n = 0;
        if ((c & 0xE0) == 0xC0) n = 1;
        else if ((c & 0xF0) == 0xE0) n = 2;
        else if ((c & 0xF8) == 0xF0) n = 3;
        else return false;
        if (i + n >= s.size()) return false;
        for (size_t k = 1; k <= n; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        }
        const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
        if (n == 1 && c < 0xC2) return false;
        if (n == 2) {
            if (c == 0xE0 && c1 < 0xA0) return false;
            if (c == 0xED && c1 >= 0xA0) return false;
        }
        if (n == 3) {
            if (c == 0xF0 && c1 < 0x90) return false;
            if (c > 0xF4) return false;
        }
        i += n + 1;
    }
    return true;
}

// Console programs on Windows emit output in the OEM codepage (e.g. cp936),
// while Node/Python tools usually emit UTF-8. Keep valid UTF-8 output intact
// and only convert OEM bytes when they are not valid UTF-8.
std::string oem_to_utf8(const std::string & s) {
    if (s.empty()) {
        return {};
    }
    bool has_high = false;
    for (unsigned char c : s) {
        if (c >= 0x80) {
            has_high = true;
            break;
        }
    }
    if (has_high && is_valid_utf8(s)) {
        return s;
    }
    int w = MultiByteToWideChar(CP_OEMCP, 0, s.data(), (int) s.size(), nullptr, 0);
    if (w <= 0) {
        return s;
    }
    std::wstring wide((size_t) w, L'\0');
    MultiByteToWideChar(CP_OEMCP, 0, s.data(), (int) s.size(), &wide[0], w);
    return wu8(wide);
}

bool is_absolute_path(const std::string & path) {
    return (path.size() >= 2 && std::isalpha((unsigned char) path[0]) && path[1] == ':') ||
           (path.size() >= 2 && (path[0] == '\\' || path[0] == '/') &&
            (path[1] == '\\' || path[1] == '/'));
}

std::wstring abs_path(const std::string & workspace, const std::string & path) {
    std::string candidate = path;
    if (!workspace.empty() && !path.empty() && !is_absolute_path(path)) {
        candidate = workspace;
        if (candidate.back() != '\\' && candidate.back() != '/') {
            candidate += '\\';
        }
        candidate += path;
    }
    std::wstring w = u8w(candidate);
    wchar_t buf[4096];
    if (GetFullPathNameW(w.c_str(), 4096, buf, nullptr)) {
        return buf;
    }
    return w;
}

std::wstring abs_path(const std::string & path) {
    return abs_path(std::string(), path);
}

bool wpath_within(const std::wstring & path, const std::wstring & root) {
    if (path.empty() || root.empty()) {
        return false;
    }
    std::wstring r = root;
    while (r.size() > 3 && (r.back() == L'\\' || r.back() == L'/')) {
        r.pop_back();
    }
    if (path.size() < r.size()) {
        return false;
    }
    for (size_t i = 0; i < r.size(); ++i) {
        if (towlower(path[i]) != towlower(r[i])) {
            return false;
        }
    }
    if (path.size() == r.size()) {
        return true;
    }
    return path[r.size()] == L'\\' || path[r.size()] == L'/';
}

bool read_whole_file(const std::wstring & wpath, std::string & out) {
    HANDLE f = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER sz{};
    GetFileSizeEx(f, &sz);
    if (sz.QuadPart > 8 * 1024 * 1024) { // 8 MB cap
        CloseHandle(f);
        return false;
    }
    out.resize((size_t) sz.QuadPart);
    DWORD got = 0;
    BOOL ok = TRUE;
    size_t pos = 0;
    while (pos < out.size()) {
        DWORD want = (DWORD) std::min<size_t>(out.size() - pos, 1u << 20);
        ok = ReadFile(f, &out[pos], want, &got, nullptr);
        if (!ok || got == 0) {
            break;
        }
        pos += got;
    }
    out.resize(pos);
    CloseHandle(f);
    return ok != FALSE;
}

bool create_parent_dirs(const std::wstring & wpath) {
    size_t slash = wpath.find_last_of(L"/\\");
    if (slash == std::wstring::npos) {
        return true;
    }
    std::wstring dir = wpath.substr(0, slash);
    std::wstring acc;
    for (size_t i = 0; i < dir.size(); ++i) {
        acc += dir[i];
        if ((dir[i] == L'\\' || dir[i] == L'/') && acc.size() > 3) {
            CreateDirectoryW(acc.c_str(), nullptr);
        }
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return true;
}

// Copy the pre-image of a file once per task checkpoint. This is deliberately
// limited to file-tool writes; run_command side effects are owned by the
// command, not silently snapshotted as the whole workspace.
void backup_before_write(CheckpointState & state, const std::string & workspace,
                         const std::string & path) {
    std::lock_guard<std::mutex> lock(state.mu);
    if (!state.active) {
        return;
    }
    try {
        const std::filesystem::path target(abs_path(workspace, path));
        std::error_code ec;
        std::filesystem::path canonical = std::filesystem::weakly_canonical(target, ec);
        if (ec) {
            canonical = target;
        }
        const std::filesystem::path rel = canonical.lexically_relative(state.workspace);
        if (rel.empty() || rel == L".") {
            return;
        }
        const std::wstring rel_name = rel.native();
        if (rel_name.rfind(L"..", 0) == 0) {
            return;
        }
        if (rel_name.rfind(L".turbo-agent", 0) == 0) {
            return; // do not back up our own metadata/checkpoints
        }
        const std::filesystem::path backup = state.root / L"files" / rel;
        if (std::filesystem::exists(backup, ec)) {
            return; // first pre-image wins
        }
        std::filesystem::create_directories(backup.parent_path(), ec);
        const bool existed = std::filesystem::exists(canonical, ec);
        if (existed) {
            if (!CopyFileW(canonical.c_str(), backup.c_str(), TRUE)) {
                return;
            }
        }
        std::ofstream manifest(state.root / L"manifest.txt",
                               std::ios::app | std::ios::binary);
        if (manifest) {
            manifest << (existed ? "M\t" : "N\t") << rel.u8string() << "\n";
        }
    } catch (...) {
        // A checkpoint failure must never prevent the actual write.
    }
}

std::string to_lower(std::string s) {
    for (auto & c : s) {
        c = (char) tolower((unsigned char) c);
    }
    return s;
}

// case-insensitive wildcard match, supports * and ?
bool wildcard_match(const char * p, const char * s) {
    const char * star = nullptr;
    const char * ss = nullptr;
    while (*s) {
        if (*p == '?' || tolower((unsigned char) *p) == tolower((unsigned char) *s)) {
            ++p;
            ++s;
        } else if (*p == '*') {
            star = p++;
            ss = s;
        } else if (star) {
            p = star + 1;
            s = ++ss;
        } else {
            return false;
        }
    }
    while (*p == '*') {
        ++p;
    }
    return *p == '\0';
}

bool is_binary(const std::string & data) {
    return data.find('\0') != std::string::npos && data.find('\0') < 8192;
}

} // namespace

bool path_allowed(const Context & ctx, const std::string & path, bool write,
                  std::string & err) {
    const std::vector<std::string> & roots = write
        ? ctx.tool_policy.write_roots : ctx.tool_policy.read_roots;
    if (roots.empty()) {
        return true; // legacy unrestricted mode
    }
    const std::string base = ctx.workspace.empty() ? cwd : ctx.workspace;
    const std::wstring resolved = abs_path(base, path.empty() ? std::string(".") : path);
    for (const auto & root : roots) {
        if (root.empty()) {
            continue;
        }
        if (wpath_within(resolved, abs_path(base, root))) {
            err.clear();
            return true;
        }
    }
    err = std::string(write ? "write" : "read") +
          " path is outside the allowed roots: " + path;
    return false;
}

bool write_allowed(const Context & ctx, std::string & err) {
    if (!ctx.tool_policy.allow_write) {
        err = "write tools are disabled for this task";
        return false;
    }
    err.clear();
    return true;
}

bool run_allowed(const Context & ctx, std::string & err) {
    if (!ctx.tool_policy.allow_run) {
        err = "command execution is disabled for this task";
        return false;
    }
    err.clear();
    return true;
}

bool web_allowed(const Context & ctx, std::string & err) {
    if (!ctx.tool_policy.allow_web) {
        err = "web tools are disabled for this task";
        return false;
    }
    err.clear();
    return true;
}

bool git_write_allowed(const Context & ctx, std::string & err) {
    if (!ctx.tool_policy.allow_git_write) {
        err = "git write operations are disabled for this task";
        return false;
    }
    err.clear();
    return true;
}

std::string truncate_middle(const std::string & s, size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return s;
    }
    size_t head = max_bytes * 2 / 3;
    size_t tail = max_bytes - head;
    char marker[128];
    snprintf(marker, sizeof(marker), "\n\n... [%zu bytes skipped] ...\n\n", s.size() - head - tail);
    return s.substr(0, head) + marker + s.substr(s.size() - tail);
}

std::string read_file(Context & ctx, const std::string & path, int offset, int limit,
                      std::string & err) {
    if (!path_allowed(ctx, path, false, err)) {
        return "";
    }
    std::string data;
    if (!read_whole_file(abs_path(ctx.workspace, path), data)) {
        err = "cannot read file: " + path + " (missing, locked, or > 8MB)";
        return "";
    }
    if (is_binary(data)) {
        err = "binary file, not readable as text: " + path;
        return "";
    }
    std::vector<std::pair<size_t, size_t>> lines; // [begin, end) byte ranges
    size_t beg = 0;
    for (size_t i = 0; i <= data.size(); ++i) {
        if (i == data.size() || data[i] == '\n') {
            size_t e = i;
            if (e > beg && data[e - 1] == '\r') {
                --e;
            }
            lines.emplace_back(beg, e);
            beg = i + 1;
        }
    }
    int total = (int) lines.size();
    int from = offset > 0 ? offset : 1;
    int to = limit > 0 ? std::min(total, from + limit - 1) : total;
    from = std::max(1, std::min(from, std::max(1, total)));

    std::string out;
    out += path + " (" + std::to_string(total) + " lines";
    if (from > 1 || to < total) {
        out += ", showing " + std::to_string(from) + "-" + std::to_string(to);
    }
    out += ")\n";
    for (int i = from; i <= to; ++i) {
        char num[16];
        snprintf(num, sizeof(num), "%6d | ", i);
        out += num;
        out.append(data, lines[i - 1].first, lines[i - 1].second - lines[i - 1].first);
        out += '\n';
    }
    const size_t cap = ctx.output_cap_bytes ? ctx.output_cap_bytes : 96 * 1024;
    return truncate_middle(out, cap);
}

bool write_file(Context & ctx, const std::string & path, const std::string & content,
                std::string & err) {
    if (!write_allowed(ctx, err) || !path_allowed(ctx, path, true, err)) {
        return false;
    }
    std::wstring wpath = abs_path(ctx.workspace, path);
    std::string existing;
    if (read_whole_file(wpath, existing) && existing == content) {
        err = "file content unchanged: write_file had no effect; the file already contains this exact content. Do not repeat this write; use edit_file for remaining changes or finish.";
        return false;
    }
    create_parent_dirs(wpath);
    if (ctx.checkpoint) {
        backup_before_write(*ctx.checkpoint, ctx.workspace, path);
    }
    // Write to a sibling, then atomically replace the target. A crash in the
    // middle of a large write can no longer leave a truncated source file.
    const std::wstring tmp = wpath + L".tmp." +
        std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        err = "cannot open for writing: " + path + " (err " + std::to_string(GetLastError()) + ")";
        return false;
    }
    size_t pos = 0;
    bool ok = true;
    while (pos < content.size()) {
        DWORD want = (DWORD) std::min<size_t>(content.size() - pos, 1u << 20);
        DWORD wrote = 0;
        if (!WriteFile(f, content.data() + pos, want, &wrote, nullptr)) {
            ok = false;
            break;
        }
        pos += wrote;
    }
    if (ok && !FlushFileBuffers(f)) {
        ok = false;
    }
    CloseHandle(f);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        err = "write failed: " + path;
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), wpath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        err = "replace failed: " + path + " (err " + std::to_string(GetLastError()) + ")";
        return false;
    }
    return true;
}

bool append_file(Context & ctx, const std::string & path, const std::string & content,
                 std::string & err) {
    if (!ctx.tool_policy.allow_edit) {
        err = "append_file is disabled in this stage; write the complete file with write_file";
        return false;
    }
    if (!write_allowed(ctx, err) || !path_allowed(ctx, path, true, err)) {
        return false;
    }
    std::wstring wpath = abs_path(ctx.workspace, path);
    create_parent_dirs(wpath);
    if (ctx.checkpoint) {
        backup_before_write(*ctx.checkpoint, ctx.workspace, path);
    }
    HANDLE f = CreateFileW(wpath.c_str(), FILE_APPEND_DATA, 0, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        err = "cannot open for append: " + path + " (err " + std::to_string(GetLastError()) + ")";
        return false;
    }
    size_t pos = 0;
    while (pos < content.size()) {
        DWORD want = (DWORD) std::min<size_t>(content.size() - pos, 1u << 20);
        DWORD wrote = 0;
        if (!WriteFile(f, content.data() + pos, want, &wrote, nullptr)) {
            CloseHandle(f);
            err = "append failed: " + path;
            return false;
        }
        pos += wrote;
    }
    CloseHandle(f);
    return true;
}

std::string edit_file(Context & ctx, const std::string & path,
                      const std::string & old_text, const std::string & new_text,
                      bool replace_all, std::string & err) {
    if (!ctx.tool_policy.allow_edit) {
        err = "edit_file is disabled in this stage; write the complete file with write_file";
        return "";
    }
    if (!write_allowed(ctx, err) || !path_allowed(ctx, path, true, err) ||
        !path_allowed(ctx, path, false, err)) {
        return "";
    }
    if (old_text.empty()) {
        err = "old_text must not be empty";
        return "";
    }
    std::string data;
    if (!read_whole_file(abs_path(ctx.workspace, path), data)) {
        err = "cannot read file: " + path;
        return "";
    }
    auto normalize_eol = [](const std::string & s) {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') {
                out += '\n';
                ++i;
            } else if (s[i] == '\r') {
                out += '\n';
            } else {
                out += s[i];
            }
        }
        return out;
    };
    auto to_crlf = [](const std::string & s) {
        std::string out;
        out.reserve(s.size() + s.size() / 16);
        for (size_t i = 0; i < s.size(); ++i) {
            const char c = s[i];
            if (c == '\n' && (i == 0 || s[i - 1] != '\r')) {
                out += "\r\n";
            } else {
                out += c;
            }
        }
        return out;
    };

    const bool data_crlf = data.find("\r\n") != std::string::npos;
    std::string base = data;
    std::string old_s = old_text;
    std::string new_s = new_text;
    bool normalized = false;
    if (base.find(old_s) == std::string::npos && old_s.find('\n') != std::string::npos) {
        // The historical failure: files with CRLF line endings, patches with
        // LF. Retry on an LF-normalized copy and restore the original style.
        std::string nb = normalize_eol(data);
        std::string no = normalize_eol(old_text);
        if (nb.find(no) != std::string::npos) {
            base = std::move(nb);
            old_s = std::move(no);
            new_s = normalize_eol(new_text);
            normalized = true;
        }
    }

    int count = 0;
    size_t pos = 0;
    while ((pos = base.find(old_s, pos)) != std::string::npos) {
        ++count;
        pos += old_s.size();
    }
    if (count == 0) {
        err = "old_text not found in " + path;
        return "";
    }
    if (count > 1 && !replace_all) {
        err = "old_text matches " + std::to_string(count) + " places; be more specific or set replace_all";
        return "";
    }
    std::string out;
    out.reserve(base.size());
    size_t last = 0;
    int replaced = 0;
    while (true) {
        pos = base.find(old_s, last);
        if (pos == std::string::npos || (!replace_all && replaced >= 1)) {
            break;
        }
        out.append(base, last, pos - last);
        out += new_s;
        last = pos + old_s.size();
        ++replaced;
    }
    out.append(base, last, std::string::npos);
    if (data_crlf) {
        out = to_crlf(out);
    }
    if (out == data) {
        err = "edit had no effect: replacement text is identical to existing text; file unchanged. Do not repeat this edit.";
        return "";
    }
    if (!write_file(ctx, path, out, err)) {
        return "";
    }
    return "replaced " + std::to_string(replaced) + " occurrence(s) in " + path +
           (normalized ? " (line endings normalized)" : "");
}

std::string list_dir(Context & ctx, const std::string & path) {
    std::string target = path.empty() ? ctx.workspace : path;
    std::string policy_err;
    if (!path_allowed(ctx, target, false, policy_err)) {
        return "error: " + policy_err;
    }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((abs_path(ctx.workspace, target) + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return "error: cannot list " + target + " (err " + std::to_string(GetLastError()) + ")";
    }
    std::vector<std::string> dirs, files;
    int n = 0;
    do {
        std::string name = wu8(fd.cFileName);
        if (name == "." || name == "..") {
            continue;
        }
        if (++n > 800) {
            break;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            dirs.push_back(name + "/");
        } else {
            uint64_t sz = ((uint64_t) fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            files.push_back(name + "  (" + std::to_string(sz) + " B)");
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(dirs.begin(), dirs.end());
    std::sort(files.begin(), files.end());
    std::string out;
    for (auto & d : dirs)  out += d + "\n";
    for (auto & f : files) out += f + "\n";
    if (out.empty()) {
        out = "(empty directory)";
    }
    return out;
}

std::string search_text(Context & ctx, const std::string & root,
                        const std::string & pattern, int max_results) {
    static const char * skip_dirs[] = {
        ".git", ".svn", ".hg", "node_modules", "__pycache__", ".venv", "venv",
        "dist", "target", ".cache", "vendor",
    };
    std::string start = root.empty() ? ctx.workspace : root;
    std::string policy_err;
    if (!path_allowed(ctx, start, false, policy_err)) {
        return "error: " + policy_err;
    }
    std::string pat = to_lower(pattern);
    if (pat.empty()) {
        return "error: empty pattern";
    }
    // a file path searches that file; the directory walk below would find nothing
    {
        const std::wstring wstart = abs_path(ctx.workspace, start);
        const DWORD attrs = GetFileAttributesW(wstart.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            std::string data;
            if (!read_whole_file(wstart, data) || is_binary(data)) {
                return "no matches";
            }
            std::string found;
            size_t pos = 0;
            int line = 0, hits = 0;
            while (pos <= data.size() && hits < max_results) {
                const size_t eol = data.find('\n', pos);
                const size_t end = eol == std::string::npos ? data.size() : eol;
                std::string row = data.substr(pos, end - pos);
                if (!row.empty() && row.back() == '\r') {
                    row.pop_back();
                }
                ++line;
                if (to_lower(row).find(pat) != std::string::npos) {
                    found += start + ":" + std::to_string(line) + ": " +
                             row.substr(0, 240) + "\n";
                    ++hits;
                }
                if (eol == std::string::npos) {
                    break;
                }
                pos = eol + 1;
            }
            return found.empty() ? "no matches" : found;
        }
    }
    std::vector<std::wstring> stack{ abs_path(ctx.workspace, start) };
    std::string out;
    int results = 0, visited = 0;

    while (!stack.empty() && results < max_results && visited < 4000) {
        std::wstring dir = stack.back();
        stack.pop_back();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }
        do {
            std::string name = wu8(fd.cFileName);
            if (name == "." || name == "..") {
                continue;
            }
            ++visited;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                bool skip = name[0] == '.' || name.rfind("build", 0) == 0;
                if (!skip) {
                    for (auto & sd : skip_dirs) {
                        if (name == sd) {
                            skip = true;
                            break;
                        }
                    }
                }
                if (!skip && visited < 4000) {
                    stack.push_back(dir + L"\\" + fd.cFileName);
                }
            } else {
                uint64_t sz = ((uint64_t) fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                if (sz > 1024 * 1024 || sz == 0) {
                    continue;
                }
                std::string data;
                if (!read_whole_file(dir + L"\\" + fd.cFileName, data)) {
                    continue;
                }
                if (is_binary(data)) {
                    continue;
                }
                std::string low = to_lower(data);
                std::string full = wu8(dir + L"\\" + fd.cFileName);
                int per_file = 0;
                size_t pos = 0;
                while ((pos = low.find(pat, pos)) != std::string::npos && per_file < 5 && results < max_results) {
                    int line = 1;
                    size_t ls = data.rfind('\n', pos == 0 ? 0 : pos - 1);
                    ls = (ls == std::string::npos) ? 0 : ls + 1;
                    for (size_t i = 0; i < pos; ++i) {
                        if (data[i] == '\n') {
                            ++line;
                        }
                    }
                    size_t le = data.find('\n', pos);
                    if (le == std::string::npos) {
                        le = data.size();
                    }
                    std::string ln = data.substr(ls, std::min<size_t>(le - ls, 300));
                    out += full + ":" + std::to_string(line) + " | " + ln + "\n";
                    ++results;
                    ++per_file;
                    pos += pat.size();
                }
            }
        } while (FindNextFileW(h, &fd) && visited < 4000);
        FindClose(h);
    }
    if (out.empty()) {
        out = "no matches";
    } else if (results >= max_results) {
        out += "... (result limit reached)";
    }
    const size_t cap = ctx.output_cap_bytes ? ctx.output_cap_bytes : 48 * 1024;
    return truncate_middle(out, cap);
}

std::string find_files(Context & ctx, const std::string & root,
                       const std::string & pattern, int max_results) {
    static const char * skip_dirs[] = {
        ".git", ".svn", ".hg", "node_modules", "__pycache__", ".venv", "venv",
        "dist", "target", ".cache", "vendor",
    };
    if (pattern.empty()) {
        return "error: empty pattern";
    }
    const std::string start = root.empty() ? ctx.workspace : root;
    std::string policy_err;
    if (!path_allowed(ctx, start, false, policy_err)) {
        return "error: " + policy_err;
    }
    std::vector<std::wstring> stack{abs_path(ctx.workspace, start)};
    std::string out;
    int results = 0, visited = 0;

    while (!stack.empty() && results < max_results && visited < 4000) {
        std::wstring dir = stack.back();
        stack.pop_back();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }
        do {
            std::string name = wu8(fd.cFileName);
            if (name == "." || name == "..") {
                continue;
            }
            ++visited;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                bool skip = name[0] == '.' || name.rfind("build", 0) == 0;
                if (!skip) {
                    for (auto & sd : skip_dirs) {
                        if (name == sd) {
                            skip = true;
                            break;
                        }
                    }
                }
                if (!skip && visited < 4000) {
                    stack.push_back(dir + L"\\" + fd.cFileName);
                }
            } else if (wildcard_match(pattern.c_str(), name.c_str())) {
                uint64_t sz = ((uint64_t) fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                out += wu8(dir + L"\\" + fd.cFileName) + "  (" + std::to_string(sz) + " B)\n";
                ++results;
            }
        } while (FindNextFileW(h, &fd) && visited < 4000);
        FindClose(h);
    }
    if (out.empty()) {
        out = "no matches";
    } else if (results >= max_results) {
        out += "... (result limit reached)";
    }
    const size_t cap = ctx.output_cap_bytes ? ctx.output_cap_bytes : 48 * 1024;
    return truncate_middle(out, cap);
}

namespace {

// Agents may need a real browser for DOM/runtime acceptance checks. Expose the
// installed Edge/Chrome through the normal command environment so a tool call
// can use `msedge` (or `%EDGE%`) without guessing Program Files quoting. This
// only prepares an available tool; the agent still decides whether to use it.
void prepare_browser_env() {
    static std::once_flag once;
    std::call_once(once, [] {
        auto env = [](const wchar_t * name) {
            DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
            if (n == 0) return std::wstring();
            std::wstring value((size_t) n, L'\0');
            GetEnvironmentVariableW(name, &value[0], n);
            while (!value.empty() && value.back() == L'\0') value.pop_back();
            return value;
        };
        auto exists = [](const std::wstring & path) {
            return !path.empty() &&
                   GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
        };
        std::wstring edge = env(L"EDGE");
        if (!exists(edge)) {
            std::vector<std::wstring> candidates;
            const std::wstring pf86 = env(L"ProgramFiles(x86)");
            const std::wstring pf = env(L"ProgramFiles");
            const std::wstring local = env(L"LOCALAPPDATA");
            if (!pf86.empty()) {
                candidates.push_back(pf86 + L"\\Microsoft\\Edge\\Application\\msedge.exe");
                candidates.push_back(pf86 + L"\\Google\\Chrome\\Application\\chrome.exe");
            }
            if (!pf.empty()) {
                candidates.push_back(pf + L"\\Microsoft\\Edge\\Application\\msedge.exe");
                candidates.push_back(pf + L"\\Google\\Chrome\\Application\\chrome.exe");
            }
            if (!local.empty()) {
                candidates.push_back(local + L"\\Microsoft\\Edge\\Application\\msedge.exe");
                candidates.push_back(local + L"\\Google\\Chrome\\Application\\chrome.exe");
            }
            for (const auto & candidate : candidates) {
                if (exists(candidate)) {
                    edge = candidate;
                    break;
                }
            }
        }
        if (edge.empty()) return;
        SetEnvironmentVariableW(L"EDGE", edge.c_str());
        SetEnvironmentVariableW(L"BROWSER", edge.c_str());
        const std::wstring dir =
            std::filesystem::path(edge).parent_path().wstring();
        SetEnvironmentVariableW(L"EDGE_DIR", dir.c_str());
        std::wstring path = env(L"PATH");
        if (path.empty()) {
            path = dir;
        } else if (path.find(dir + L";") == std::wstring::npos) {
            path = dir + L";" + path;
        }
        SetEnvironmentVariableW(L"PATH", path.c_str());
    });
}

} // namespace

std::string run_command(Context & ctx, const std::string & cmd, int timeout_ms) {
    prepare_browser_env();
    const size_t cap = ctx.output_cap_bytes ? ctx.output_cap_bytes : 16384;
    return run_command_cap(ctx, cmd, timeout_ms, cap);
}

std::string run_command_cap(Context & ctx, const std::string & cmd, int timeout_ms,
                           size_t cap) {
    prepare_browser_env();
    std::string policy_err;
    if (!run_allowed(ctx, policy_err)) {
        return "ERROR: " + policy_err;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE out_rd = nullptr, out_wr = nullptr;
    HANDLE in_rd = nullptr, in_wr = nullptr;
    if (!CreatePipe(&out_rd, &out_wr, &sa, 0) || !CreatePipe(&in_rd, &in_wr, &sa, 0)) {
        return "error: CreatePipe failed";
    }
    SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);

    char sysroot[MAX_PATH] = "C:\\Windows";
    GetEnvironmentVariableA("SystemRoot", sysroot, MAX_PATH);
    std::wstring wcmd = u8w(std::string(sysroot) + "\\System32\\cmd.exe /d /c " + cmd);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out_wr;
    si.hStdError = out_wr;
    si.hStdInput = in_rd;

    PROCESS_INFORMATION pi{};
    std::wstring wdir = u8w(ctx.workspace);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    BOOL ok = CreateProcessW(nullptr, &wcmd[0], nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED,
                             nullptr, ctx.workspace.empty() ? nullptr : wdir.c_str(), &si, &pi);
    CloseHandle(out_wr);
    CloseHandle(in_rd);
    CloseHandle(in_wr);
    if (!ok) {
        if (job) {
            CloseHandle(job);
        }
        CloseHandle(out_rd);
        return "error: CreateProcess failed (err " + std::to_string(GetLastError()) + ")";
    }
    // Assign while the process is suspended, then resume. On timeout we can
    // terminate the whole tree, not just cmd.exe; on normal completion the
    // job is closed without KILL_ON_JOB_CLOSE, so a deliberately detached
    // server started by the command can survive.
    if (job) {
        AssignProcessToJobObject(job, pi.hProcess);
    }
    ResumeThread(pi.hThread);

    std::string out;
    char buf[16384];
    ULONGLONG deadline = GetTickCount64() + (ULONGLONG) timeout_ms;
    bool timed_out = false;
    bool canceled = false;
    while (true) {
        if (cancelled(ctx)) {
            if (job) {
                TerminateJobObject(job, 1);
            } else {
                TerminateProcess(pi.hProcess, 1);
            }
            canceled = true;
            break;
        }
        DWORD avail = 0;
        if (!PeekNamedPipe(out_rd, nullptr, 0, nullptr, &avail, nullptr)) {
            break;
        }
        if (avail > 0) {
            DWORD got = 0;
            DWORD want = avail > sizeof(buf) ? sizeof(buf) : avail;
            if (!ReadFile(out_rd, buf, want, &got, nullptr) || got == 0) {
                break;
            }
            if (out.size() < 1024 * 1024) {
                out.append(buf, got);
            }
            continue;
        }
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
            break; // process done, pipe drained
        }
        if (GetTickCount64() > deadline) {
            if (job) {
                TerminateJobObject(job, 1);
            } else {
                TerminateProcess(pi.hProcess, 1);
            }
            timed_out = true;
            break;
        }
        Sleep(5);
    }

    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(out_rd);
    if (job) {
        CloseHandle(job);
    }

    char hdr[128];
    if (canceled) {
        snprintf(hdr, sizeof(hdr), "[CANCELLED by user, process tree killed]\n");
    } else if (timed_out) {
        snprintf(hdr, sizeof(hdr), "[TIMEOUT after %d ms, process tree killed]\n", timeout_ms);
    } else {
        snprintf(hdr, sizeof(hdr), "[exit code %lu]\n", (unsigned long) code);
    }
    if (out.empty()) {
        out = "(no output)";
    }
    return hdr + truncate_middle(oem_to_utf8(out), cap);
}

std::string detect_msvc_env() {
    char pf86[MAX_PATH] = {};
    if (!GetEnvironmentVariableA("ProgramFiles(x86)", pf86, MAX_PATH)) {
        return "";
    }
    std::string vswhere = std::string(pf86) + "\\Microsoft Visual Studio\\Installer\\vswhere.exe";
    if (GetFileAttributesA(vswhere.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return "";
    }
    std::string out = run_command_cap(legacy_context(),
                                      "\"" + vswhere + "\" -latest -products * -property installationPath",
                                      10000, 4096);
    if (out.find("[exit code 0]") == std::string::npos) {
        return "";
    }
    std::string path;
    size_t pos = 0;
    while (pos < out.size()) {
        size_t e = out.find('\n', pos);
        std::string line = out.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        pos = (e == std::string::npos) ? out.size() : e + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line[0] == '[') {
            continue; // skip the exit-code header and blanks
        }
        path = line;
        break;
    }
    if (path.empty()) {
        return "";
    }
    std::string vcvars = path + "\\VC\\Auxiliary\\Build\\vcvars64.bat";
    if (GetFileAttributesA(vcvars.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return "";
    }
    return vcvars;
}

bool read_text_for_diff(Context & ctx, const std::string & path, size_t max_bytes,
                        std::string & out) {
    out.clear();
    std::string policy_err;
    if (!path_allowed(ctx, path, false, policy_err)) {
        return false;
    }
    std::string data;
    if (!read_whole_file(abs_path(ctx.workspace, path), data)) {
        return false;
    }
    if (data.size() > max_bytes || is_binary(data)) {
        return false;
    }
    out = std::move(data);
    return true;
}

bool apply_env_script(const std::string & script) {
    std::string out = run_command_cap(legacy_context(),
                                      "call \"" + script + "\" >nul 2>&1 && set", 60000, 65536);
    if (out.find("[exit code 0]") == std::string::npos) {
        return false;
    }
    int n = 0;
    size_t pos = 0;
    while (pos < out.size()) {
        size_t e = out.find('\n', pos);
        std::string line = out.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        pos = (e == std::string::npos) ? out.size() : e + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.find("bytes skipped") != std::string::npos) {
            continue; // truncation marker, never a real variable
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) {
            continue; // "=C:" style cmd pseudo-variables
        }
        SetEnvironmentVariableW(u8w(line.substr(0, eq)).c_str(), u8w(line.substr(eq + 1)).c_str());
        ++n;
    }
    return n > 0;
}

std::string html_to_text(const std::string & html) {
    auto icontains_at = [&](const char * tag, size_t at) {
        size_t n = strlen(tag);
        if (at + n > html.size()) {
            return false;
        }
        for (size_t i = 0; i < n; ++i) {
            if (tolower((unsigned char) html[at + i]) != tag[i]) {
                return false;
            }
        }
        return true;
    };
    auto find_ci = [&](const char * tag, size_t from) {
        size_t n = strlen(tag);
        for (size_t i = from; i + n <= html.size(); ++i) {
            if (icontains_at(tag, i)) {
                return i;
            }
        }
        return std::string::npos;
    };

    std::string out;
    out.reserve(html.size() / 2);
    size_t i = 0;
    while (i < html.size()) {
        if (html[i] == '<') {
            if (icontains_at("<!--", i)) {
                size_t e = find_ci("-->", i);
                i = (e == std::string::npos) ? html.size() : e + 3;
                continue;
            }
            if (icontains_at("<script", i)) {
                size_t e = find_ci("</script", i);
                i = (e == std::string::npos) ? html.size() : e;
                continue;
            }
            if (icontains_at("<style", i)) {
                size_t e = find_ci("</style", i);
                i = (e == std::string::npos) ? html.size() : e;
                continue;
            }
            static const char * blocks[] = {
                "<p", "<div", "<br", "<li", "<tr", "<h1", "<h2", "<h3", "<h4", "<h5", "<h6",
                "<section", "<article", "<table", "<ul", "<ol", "<pre", "<blockquote",
            };
            for (auto & b : blocks) {
                if (icontains_at(b, i)) {
                    out += '\n';
                    break;
                }
            }
            size_t e = html.find('>', i);
            i = (e == std::string::npos) ? html.size() : e + 1;
            continue;
        }
        if (html[i] == '&') {
            struct { const char * ent; const char * txt; } ents[] = {
                { "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" },
                { "&#39;", "'" }, { "&nbsp;", " " }, { "&mdash;", "-" }, { "&ndash;", "-" },
            };
            bool done = false;
            for (auto & e : ents) {
                if (icontains_at(e.ent, i)) {
                    out += e.txt;
                    i += strlen(e.ent);
                    done = true;
                    break;
                }
            }
            if (!done) {
                if (icontains_at("&#", i)) {
                    size_t e = html.find(';', i);
                    if (e != std::string::npos && e - i <= 8) {
                        std::string num = html.substr(i + 2, e - i - 2);
                        long cp = 0;
                        if (!num.empty() && (num[0] == 'x' || num[0] == 'X')) {
                            cp = strtol(num.c_str() + 1, nullptr, 16);
                        } else {
                            cp = strtol(num.c_str(), nullptr, 10);
                        }
                        if (cp == 0xA0) cp = ' ';
                        if (cp > 0 && cp < 0x10000) {
                            wchar_t wc = (wchar_t) cp;
                            char u8[4]{};
                            int wn = WideCharToMultiByte(CP_UTF8, 0, &wc, 1, u8, 4, nullptr, nullptr);
                            out.append(u8, wn > 0 ? wn : 0);
                        }
                        i = e + 1;
                        done = true;
                    }
                }
                if (!done) {
                    out += html[i++];
                }
            }
            continue;
        }
        out += html[i++];
    }

    // collapse whitespace runs and blank lines
    std::string r;
    r.reserve(out.size());
    int spaces = 0, newlines = 0;
    for (char c : out) {
        if (c == '\n') {
            ++newlines;
            spaces = 0;
            if (newlines <= 2) {
                r += '\n';
            }
        } else if (c == ' ' || c == '\t' || c == '\r') {
            ++spaces;
            newlines = 0;
            if (spaces <= 1 && !r.empty() && r.back() != '\n') {
                r += ' ';
            }
        } else {
            spaces = 0;
            newlines = 0;
            r += c;
        }
    }
    return r;
}

std::string web_text_window(const std::string & text, size_t offset, size_t max_bytes) {
    if (max_bytes == 0) max_bytes = 16384;
    size_t begin = std::min(offset, text.size());
    while (begin < text.size() &&
           (((unsigned char) text[begin] & 0xC0) == 0x80)) {
        ++begin;
    }
    size_t end = begin + std::min(max_bytes, text.size() - begin);
    while (end < text.size() &&
           (((unsigned char) text[end] & 0xC0) == 0x80)) {
        ++end;
    }
    if (begin == 0 && end == text.size()) {
        return text;
    }
    if (begin >= text.size()) {
        return "no more text: offset " + std::to_string(offset) +
               " exceeds total " + std::to_string(text.size()) + " bytes";
    }
    std::string header = "[text bytes " + std::to_string(begin) + "-" +
        std::to_string(end) + " of " + std::to_string(text.size());
    if (end < text.size()) {
        header += "; next_offset=" + std::to_string(end);
    } else {
        header += "; end reached";
    }
    header += "]\n";
    return header + text.substr(begin, end - begin);
}

std::string web_fetch(const std::string & url, size_t offset, size_t max_bytes) {
    HttpResponse res = http_get_url(url, 512 * 1024);
    if (!res.error.empty()) {
        return "error: " + res.error;
    }
    if (res.status < 200 || res.status >= 300) {
        return "error: HTTP " + std::to_string(res.status);
    }
    if (max_bytes == 0) max_bytes = 16384;
    max_bytes = std::min<size_t>(32768, std::max<size_t>(1024, max_bytes));
    // crude html detection: html tags near the start of the body
    const std::string head = res.body.substr(0, std::min<size_t>(res.body.size(), 1024));
    const std::string low = to_lower(head);
    const bool is_html = low.find("<!doctype html") != std::string::npos || low.find("<html") != std::string::npos;
    const std::string text = is_html ? html_to_text(res.body) : res.body;
    return web_text_window(text, offset, max_bytes);
}

std::string git_root(const std::string & cwd) {
    auto safe = [](const std::string & s) {
        return s.find_first_of("\r\n\"%") == std::string::npos;
    };
    if (!safe(cwd)) {
        return {};
    }
    Context run_ctx(cwd);
    const std::string r = run_command_cap(
        run_ctx, "git -C \"" + cwd + "\" rev-parse --show-toplevel", 8000, 4096);
    if (r.find("[exit code 0]") == std::string::npos) {
        return {};
    }
    size_t nl = r.find('\n');
    if (nl == std::string::npos) {
        return {};
    }
    size_t start = nl + 1;
    nl = r.find('\n', start);
    std::string line = r.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
    }
    return line;
}

std::string git_branch(const std::string & cwd) {
    auto safe = [](const std::string & s) {
        return s.find_first_of("\r\n\"%") == std::string::npos;
    };
    if (!safe(cwd)) {
        return {};
    }
    Context run_ctx(cwd);
    const std::string r = run_command_cap(
        run_ctx, "git -C \"" + cwd + "\" branch --show-current", 8000, 4096);
    if (r.find("[exit code 0]") == std::string::npos) {
        return {};
    }
    size_t nl = r.find('\n');
    if (nl == std::string::npos) {
        return {};
    }
    size_t start = nl + 1;
    nl = r.find('\n', start);
    std::string line = r.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
    }
    return line;
}

std::string git_head(const std::string & cwd) {
    auto safe = [](const std::string & s) {
        return s.find_first_of("\r\n\"%") == std::string::npos;
    };
    if (!safe(cwd)) {
        return {};
    }
    Context run_ctx(cwd);
    const std::string r = run_command_cap(
        run_ctx, "git -C \"" + cwd + "\" rev-parse HEAD", 8000, 4096);
    if (r.find("[exit code 0]") == std::string::npos) {
        return {};
    }
    const size_t nl = r.find('\n');
    if (nl == std::string::npos) {
        return {};
    }
    size_t start = nl + 1;
    size_t end = r.find('\n', start);
    std::string line = r.substr(start, end == std::string::npos ? std::string::npos : end - start);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
    }
    return line;
}

std::string git_run(Context & ctx, const std::string & action,
                    const std::string & path, bool staged,
                    const std::string & message,
                    const std::vector<std::string> & paths) {
    auto safe = [](const std::string & s) {
        return s.find_first_of("\r\n\"%") == std::string::npos;
    };
    auto quote = [](const std::string & s) {
        return "\"" + s + "\"";
    };
    const std::string & cwd = ctx.workspace;
    if (cwd.empty() || !safe(cwd)) {
        return "error: invalid git working directory";
    }
    // Git inspection is read-only even when command execution is disabled for
    // a task (for example a reviewer). The git tool still cannot commit unless
    // allow_git_write is set.
    Context run_ctx(ctx.workspace);
    run_ctx.cancel = ctx.cancel;
    run_ctx.checkpoint = ctx.checkpoint;
    run_ctx.tool_policy = ctx.tool_policy;
    run_ctx.tool_policy.allow_run = true;
    std::string err_policy;
    const std::string base = "git -C " + quote(cwd) + " ";
    const std::string act = to_lower(action);
    if (act == "status") {
        return run_command_cap(run_ctx, base + "status --short --branch", 30000, 48 * 1024);
    }
    if (act == "diff") {
        std::string cmd = base + "diff ";
        if (staged) {
            cmd += "--cached ";
        }
        if (!path.empty()) {
            if (!safe(path)) {
                return "error: unsafe path";
            }
            cmd += "-- " + quote(path);
        }
        return run_command_cap(run_ctx, cmd, 30000, 48 * 1024);
    }
    if (act == "log") {
        return run_command_cap(run_ctx, base + "log --oneline -n 20", 30000, 48 * 1024);
    }
    if (act == "commit") {
        if (!git_write_allowed(ctx, err_policy)) {
            return "ERROR: " + err_policy;
        }
        if (message.empty()) {
            return "error: git commit needs a message";
        }
        if (paths.empty()) {
            return "error: git commit needs an explicit paths list";
        }
        if (!safe(message)) {
            return "error: unsafe commit message (quotes/newlines/percent are not allowed)";
        }
        std::string add = base + "add --";
        for (const std::string & p : paths) {
            if (p.empty() || !safe(p)) {
                return "error: unsafe commit path: " + p;
            }
            if (!path_allowed(ctx, p, true, err_policy)) {
                return "ERROR: " + err_policy;
            }
            add += " " + quote(p);
        }
        std::string r = run_command_cap(run_ctx, add, 60000, 16 * 1024);
        if (r.find("[exit code 0]") == std::string::npos) {
            return "git add failed:\n" + r;
        }
        r = run_command_cap(run_ctx, base + "commit -m " + quote(message), 120000, 32 * 1024);
        return r;
    }
    return "error: unknown git action '" + action + "' (use status, diff, log or commit)";
}

std::string web_search(const std::string & query, int max_results) {
    auto trim = [](const std::string & s) {
        size_t b = 0, e = s.size();
        while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
        while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
        return s.substr(b, e - b);
    };
    auto url_encode = [](const std::string & s) {
        static const char * hex = "0123456789ABCDEF";
        std::string out;
        for (unsigned char c : s) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
                out += (char) c;
            } else {
                out += '%';
                out += hex[c >> 4];
                out += hex[c & 15];
            }
        }
        return out;
    };
    auto html_unescape = [](std::string s) {
        struct Ent { const char * a; const char * b; };
        static const Ent ents[] = {
            {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""},
            {"&#39;", "'"}, {"&#x27;", "'"}, {"&nbsp;", " "},
        };
        for (const auto & e : ents) {
            size_t pos = 0;
            while ((pos = s.find(e.a, pos)) != std::string::npos) {
                s.replace(pos, strlen(e.a), e.b);
                pos += strlen(e.b);
            }
        }
        return s;
    };
    auto clean_fragment = [&](std::string s) {
        // strip tags and entities; html_to_text collapses whitespace
        std::string out = html_to_text(s);
        return trim(html_unescape(out));
    };
    auto attr_value = [&](const std::string & tag, const char * name) {
        const std::string low = to_lower(tag);
        const std::string key = std::string(name) + "=";
        size_t p = low.find(key);
        if (p == std::string::npos) return std::string();
        p += key.size();
        if (p >= tag.size()) return std::string();
        const char q = tag[p];
        if (q != '"' && q != '\'') return std::string();
        const size_t end = tag.find(q, p + 1);
        return end == std::string::npos ? std::string() : tag.substr(p + 1, end - p - 1);
    };
    auto b64url_decode = [](std::string s) {
        for (char & c : s) {
            if (c == '-') c = '+';
            else if (c == '_') c = '/';
        }
        while (s.size() % 4) s += '=';
        auto val = [](char c) -> int {
            if (c >= 'A' && c <= 'Z') return c - 'A';
            if (c >= 'a' && c <= 'z') return c - 'a' + 26;
            if (c >= '0' && c <= '9') return c - '0' + 52;
            if (c == '+') return 62;
            if (c == '/') return 63;
            return -1;
        };
        std::string out;
        int bits = 0, acc = 0;
        for (char c : s) {
            const int v = val(c);
            if (v < 0) continue;
            acc = (acc << 6) | v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out += (char) ((acc >> bits) & 0xff);
            }
        }
        return out;
    };
    auto decode_bing_url = [&](std::string href) {
        href = html_unescape(href);
        if (href.rfind("//", 0) == 0) href = "https:" + href;
        const size_t u = href.find("u=a1");
        if (u != std::string::npos) {
            size_t start = u + 4;
            size_t end = href.find('&', start);
            std::string encoded = href.substr(start, end == std::string::npos
                                                     ? std::string::npos : end - start);
            std::string decoded = b64url_decode(encoded);
            if (decoded.rfind("http://", 0) == 0 || decoded.rfind("https://", 0) == 0) {
                return decoded;
            }
        }
        return href;
    };

    const int want = std::max(1, std::min(max_results, 10));
    const std::string url = "https://www.bing.com/search?q=" + url_encode(query) +
                            "&count=" + std::to_string(want) + "&setlang=en";
    HttpResponse res = http_get_url(url, 1024 * 1024);
    if (!res.error.empty()) {
        return "error: " + res.error;
    }
    if (res.status < 200 || res.status >= 300) {
        return "error: HTTP " + std::to_string(res.status);
    }
    const std::string lower = to_lower(res.body);
    std::string out;
    size_t pos = 0;
    int n = 0;
    while (n < want) {
        pos = lower.find("<li class=\"b_algo\"", pos);
        if (pos == std::string::npos) {
            break;
        }
        size_t end = lower.find("</li>", pos);
        if (end == std::string::npos) {
            end = res.body.size();
        }
        const std::string block = res.body.substr(pos, end - pos);
        pos = end + 5;
        const std::string lower_block = to_lower(block);
        const size_t h2 = lower_block.find("<h2");
        if (h2 == std::string::npos) {
            continue;
        }
        const size_t a = lower_block.find("<a", h2);
        if (a == std::string::npos) {
            continue;
        }
        const size_t tag_end = block.find('>', a);
        const size_t a_end = lower_block.find("</a>", tag_end);
        if (tag_end == std::string::npos || a_end == std::string::npos) {
            continue;
        }
        const std::string tag = block.substr(a, tag_end - a + 1);
        const std::string href = decode_bing_url(attr_value(tag, "href"));
        const std::string title = clean_fragment(block.substr(tag_end + 1, a_end - tag_end - 1));
        std::string snippet;
        const size_t cap = lower_block.find("b_caption", a_end);
        if (cap != std::string::npos) {
            const size_t p = lower_block.find("<p", cap);
            if (p != std::string::npos) {
                const size_t p_end = lower_block.find("</p>", p);
                if (p_end != std::string::npos) {
                    const size_t gt = block.find('>', p);
                    if (gt != std::string::npos) {
                        snippet = clean_fragment(block.substr(gt + 1, p_end - gt - 1));
                    }
                }
            }
        }
        if (title.empty() || href.empty()) {
            continue;
        }
        ++n;
        out += std::to_string(n) + ". " + title + "\n";
        out += "   " + href + "\n";
        if (!snippet.empty()) {
            out += "   " + snippet + "\n";
        }
        out += "\n";
    }
    if (out.empty()) {
        return "no search results (Bing HTML layout may have changed or the network is blocked)";
    }
    return truncate_middle(out, 48 * 1024);
}

bool begin_checkpoint_state(CheckpointState & state, const std::string & workspace,
                            std::string & err) {
    try {
        std::filesystem::path ws = std::filesystem::u8path(workspace);
        std::error_code ec;
        std::filesystem::path canonical = std::filesystem::weakly_canonical(ws, ec);
        if (!ec) {
            ws = canonical;
        }
        if (ws.empty()) {
            err = "workspace is empty";
            return false;
        }
        const std::filesystem::path base = ws / ".turbo-agent" / "checkpoints";
        std::filesystem::create_directories(base, ec);
        const std::string name = "ck-" + std::to_string(GetTickCount64()) + "-" +
                                 std::to_string(GetCurrentProcessId());
        const std::filesystem::path root = base / name;
        std::filesystem::create_directories(root / "files", ec);
        if (ec) {
            err = "cannot create checkpoint directory";
            return false;
        }
        std::ofstream latest(base / "LATEST", std::ios::binary | std::ios::trunc);
        latest << name;
        std::lock_guard<std::mutex> lock(state.mu);
        state.active = true;
        state.workspace = ws.u8string();
        state.root = root;
        return true;
    } catch (const std::exception & e) {
        err = std::string("checkpoint failed: ") + e.what();
        return false;
    } catch (...) {
        err = "checkpoint failed";
        return false;
    }
}

bool begin_checkpoint(Context & ctx, std::string & err) {
    if (!ctx.checkpoint) {
        err = "checkpoint state is not bound";
        return false;
    }
    return begin_checkpoint_state(*ctx.checkpoint, ctx.workspace, err);
}

bool begin_checkpoint(const std::string & workspace, std::string & err) {
    return begin_checkpoint_state(g_checkpoint, workspace, err);
}

void end_checkpoint(Context & ctx) {
    if (!ctx.checkpoint) {
        return;
    }
    std::lock_guard<std::mutex> lock(ctx.checkpoint->mu);
    ctx.checkpoint->active = false;
}

void end_checkpoint() {
    std::lock_guard<std::mutex> lock(g_checkpoint.mu);
    g_checkpoint.active = false;
}

bool restore_last_checkpoint_impl(const std::string & workspace, int & restored,
                                  int & removed, std::string & err) {
    restored = 0;
    removed = 0;
    try {
        const std::filesystem::path ws = std::filesystem::u8path(workspace);
        const std::filesystem::path base = ws / ".turbo-agent" / "checkpoints";
        std::filesystem::path root;
        std::ifstream latest(base / "LATEST", std::ios::binary);
        std::string name;
        if (latest && std::getline(latest, name) && !name.empty()) {
            root = base / std::filesystem::u8path(name);
        }
        if (root.empty() || !std::filesystem::exists(root)) {
            // fall back to the newest checkpoint directory
            std::vector<std::filesystem::path> dirs;
            std::error_code ec;
            for (const auto & entry : std::filesystem::directory_iterator(base, ec)) {
                if (!entry.is_directory()) {
                    continue;
                }
                const std::string n = entry.path().filename().u8string();
                if (n.rfind("ck-", 0) == 0 && n.find(".undone") == std::string::npos) {
                    dirs.push_back(entry.path());
                }
            }
            std::sort(dirs.begin(), dirs.end());
            if (dirs.empty()) {
                err = "no checkpoint to restore";
                return false;
            }
            root = dirs.back();
        }
        const std::filesystem::path manifest = root / L"manifest.txt";
        if (!std::filesystem::exists(manifest)) {
            err = "checkpoint has no file changes";
            return false;
        }
        std::ifstream in(manifest, std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
            if (line.size() < 3 || line[1] != '\t') {
                continue;
            }
            const char kind = line[0];
            const std::string rel_text = line.substr(2);
            const std::filesystem::path rel = std::filesystem::u8path(rel_text);
            if (rel.is_absolute() || rel.native().rfind(L"..", 0) == 0) {
                continue;
            }
            const std::filesystem::path target = ws / rel;
            if (kind == 'M') {
                const std::filesystem::path backup = root / L"files" / rel;
                create_parent_dirs(target.native());
                if (std::filesystem::exists(backup) &&
                    CopyFileW(backup.c_str(), target.c_str(), FALSE)) {
                    ++restored;
                } else {
                    err = "some files could not be restored";
                }
            } else if (kind == 'N') {
                std::error_code ec;
                if (std::filesystem::exists(target, ec)) {
                    std::filesystem::remove(target, ec);
                    if (!ec) {
                        ++removed;
                    }
                }
            }
        }
        // consume this checkpoint so /undo twice does not repeat it
        std::error_code ec;
        std::filesystem::rename(root, root.native() + L".undone", ec);
        std::filesystem::remove(base / "LATEST", ec);
        return true;
    } catch (const std::exception & e) {
        err = std::string("restore failed: ") + e.what();
        return false;
    } catch (...) {
        err = "restore failed";
        return false;
    }
}

bool restore_last_checkpoint(Context & ctx, int & restored, int & removed,
                             std::string & err) {
    return restore_last_checkpoint_impl(ctx.workspace, restored, removed, err);
}

bool restore_last_checkpoint(const std::string & workspace, int & restored,
                             int & removed, std::string & err) {
    return restore_last_checkpoint_impl(workspace, restored, removed, err);
}

// ---- legacy context-free overloads ---------------------------------------
std::string read_file(const std::string & path, int offset, int limit, std::string & err) {
    return read_file(legacy_context(), path, offset, limit, err);
}

bool write_file(const std::string & path, const std::string & content, std::string & err) {
    return write_file(legacy_context(), path, content, err);
}

bool append_file(const std::string & path, const std::string & content, std::string & err) {
    return append_file(legacy_context(), path, content, err);
}

std::string edit_file(const std::string & path, const std::string & old_text,
                      const std::string & new_text, bool replace_all, std::string & err) {
    return edit_file(legacy_context(), path, old_text, new_text, replace_all, err);
}

std::string list_dir(const std::string & path) {
    return list_dir(legacy_context(), path);
}

std::string search_text(const std::string & root, const std::string & pattern,
                        int max_results) {
    return search_text(legacy_context(), root, pattern, max_results);
}

std::string find_files(const std::string & root, const std::string & pattern,
                       int max_results) {
    return find_files(legacy_context(), root, pattern, max_results);
}

std::string run_command(const std::string & cmd, int timeout_ms) {
    return run_command(legacy_context(), cmd, timeout_ms);
}

std::string run_command_cap(const std::string & cmd, int timeout_ms, size_t cap) {
    return run_command_cap(legacy_context(), cmd, timeout_ms, cap);
}

bool read_text_for_diff(const std::string & path, size_t max_bytes, std::string & out) {
    return read_text_for_diff(legacy_context(), path, max_bytes, out);
}

std::string git_run(const std::string & action, const std::string & path,
                    bool staged, const std::string & message,
                    const std::vector<std::string> & paths) {
    return git_run(legacy_context(), action, path, staged, message, paths);
}

} // namespace tools

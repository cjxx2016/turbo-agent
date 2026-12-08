#include "version.h"

#include <windows.h>

#include <cctype>
#include <filesystem>
#include <fstream>

namespace app {

namespace {

std::string trim(std::string s) {
    size_t begin = 0;
    size_t end = s.size();
    while (begin < end && std::isspace((unsigned char) s[begin])) ++begin;
    while (end > begin && std::isspace((unsigned char) s[end - 1])) --end;
    return s.substr(begin, end - begin);
}

// Accept the same shape as .NET's [version]: one to four dot-separated
// non-negative Int32 components.
bool valid_version(const std::string & s) {
    if (s.empty()) return false;
    int parts = 1;
    long long part = 0;
    int digits = 0;
    for (char c : s) {
        if (c == '.') {
            if (digits == 0 || ++parts > 4) return false;
            part = 0;
            digits = 0;
        } else if (std::isdigit((unsigned char) c)) {
            part = part * 10 + (c - '0');
            if (part > 2147483647LL) return false;
            ++digits;
        } else {
            return false;
        }
    }
    return digits > 0;
}

} // namespace

std::string current_version() {
    wchar_t exe_buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe_buf, 4096);
    if (n > 0 && n < 4096) {
        std::ifstream in(std::filesystem::path(exe_buf).parent_path() / L"VERSION",
                         std::ios::binary);
        if (in) {
            std::string line;
            std::getline(in, line);
            if (line.size() >= 3 &&
                (unsigned char) line[0] == 0xEF &&
                (unsigned char) line[1] == 0xBB &&
                (unsigned char) line[2] == 0xBF) {
                line.erase(0, 3);
            }
            line = trim(line);
            if (!line.empty() && (line[0] == 'v' || line[0] == 'V')) {
                line.erase(0, 1);
            }
            if (valid_version(line)) return line;
        }
    }
    return TURBO_AGENT_VERSION;
}

} // namespace app

#include "prompts.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iterator>

namespace prompts {
namespace {

std::string read_text(const std::filesystem::path & path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::string data((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    if (data.size() > 64 * 1024) {
        return {};
    }
    return data;
}

std::filesystem::path exe_dir() {
    wchar_t buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    if (n == 0 || n >= 4096) {
        return {};
    }
    return std::filesystem::path(std::wstring(buf, n)).parent_path();
}

} // namespace

std::string load(const std::string & name, const std::string & fallback) {
    if (name.empty()) {
        return fallback;
    }
    wchar_t env[4096]{};
    const DWORD n = GetEnvironmentVariableW(L"TURBO_PROMPTS_DIR", env, 4096);
    if (n > 0 && n < 4096) {
        const std::string text = read_text(std::filesystem::path(std::wstring(env, n)) /
                                           std::filesystem::u8path(name));
        if (!text.empty()) {
            return text;
        }
    }
    const std::filesystem::path dir = exe_dir();
    if (!dir.empty()) {
        const std::string text = read_text(dir / "prompts" / std::filesystem::u8path(name));
        if (!text.empty()) {
            return text;
        }
    }
    return fallback;
}

std::string fill(std::string text, const std::string & key, const std::string & value) {
    const std::string marker = "{{" + key + "}}";
    size_t pos = 0;
    while ((pos = text.find(marker, pos)) != std::string::npos) {
        text.replace(pos, marker.size(), value);
        pos += value.size();
    }
    return text;
}

} // namespace prompts

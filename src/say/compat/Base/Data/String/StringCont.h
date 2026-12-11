#pragma once

// Minimal CStr surface used by the vendored NLSay interpreter. The real CJ
// Base library has a much larger string utility class; NLSay only needs the
// UTF-8/UTF-16 conversions and a few numeric formatting overloads.

#include "Base/Inc/NLBaseInc.h"

#include <windows.h>

class CStr {
public:
    static std::wstring WStr(const std::wstring& value) { return value; }

    static std::wstring WStr(const std::string& value, bool = false) {
        if (value.empty()) return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, value.data(),
                                          (int) value.size(), nullptr, 0);
        if (n <= 0) return {};
        std::wstring out((size_t) n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, value.data(), (int) value.size(),
                            out.data(), n);
        return out;
    }

    static std::wstring WStr(const char* value, bool b = false) {
        return value ? WStr(std::string(value), b) : std::wstring();
    }

    static std::wstring WStr(const wchar_t* value) {
        return value ? std::wstring(value) : std::wstring();
    }

    static std::wstring WStr(bool value) { return value ? L"true" : L"false"; }
    static std::wstring WStr(int value) { return std::to_wstring(value); }
    static std::wstring WStr(int64 value) { return std::to_wstring(value); }
    static std::wstring WStr(double value) { return std::to_wstring(value); }

    static std::string Str(const std::string& value) { return value; }
    static std::string Str(const char* value) { return value ? std::string(value) : std::string(); }
    static std::string Str(bool value) { return value ? "true" : "false"; }
    static std::string Str(int value) { return std::to_string(value); }
    static std::string Str(int64 value) { return std::to_string(value); }
    static std::string Str(double value) { return std::to_string(value); }

    static std::string Str(const std::wstring& value, bool = true) {
        if (value.empty()) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                          (int) value.size(), nullptr, 0,
                                          nullptr, nullptr);
        if (n <= 0) return {};
        std::string out((size_t) n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, value.data(), (int) value.size(),
                            out.data(), n, nullptr, nullptr);
        return out;
    }
};

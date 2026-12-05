#include "screenshot.h"

#include <windows.h>
#include <objidl.h>
#include <propidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

using namespace Gdiplus;

namespace screenshot {
namespace {

std::once_flag g_gdiplus_once;
ULONG_PTR g_gdiplus_token = 0;

void ensure_gdiplus() {
    std::call_once(g_gdiplus_once, [] {
        GdiplusStartupInput input;
        GdiplusStartup(&g_gdiplus_token, &input, nullptr);
    });
}

std::wstring lower_wide(std::wstring s) {
    for (wchar_t & c : s) {
        c = (wchar_t) towlower(c);
    }
    return s;
}

std::wstring utf8_to_wide(const std::string & s) {
    if (s.empty()) {
        return {};
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w((size_t) n, L'\0');
    if (n > 0) {
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), &w[0], n);
    }
    return w;
}

std::string wide_to_utf8(const std::wstring & w) {
    if (w.empty()) {
        return {};
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t) n, '\0');
    if (n > 0) {
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), &s[0], n, nullptr, nullptr);
    }
    return s;
}

bool png_encoder(CLSID & clsid) {
    UINT num = 0;
    UINT size = 0;
    GetImageEncodersSize(&num, &size);
    if (size == 0) {
        return false;
    }
    std::vector<BYTE> buffer(size);
    ImageCodecInfo * codecs = reinterpret_cast<ImageCodecInfo *>(buffer.data());
    if (GetImageEncoders(num, size, codecs) != Ok) {
        return false;
    }
    for (UINT i = 0; i < num; ++i) {
        if (wcscmp(codecs[i].MimeType, L"image/png") == 0) {
            clsid = codecs[i].Clsid;
            return true;
        }
    }
    return false;
}

struct WindowSearch {
    std::wstring needle;
    HWND hwnd = nullptr;
};

BOOL CALLBACK find_window_cb(HWND hwnd, LPARAM lp) {
    auto * search = reinterpret_cast<WindowSearch *>(lp);
    if (!IsWindowVisible(hwnd)) {
        return TRUE;
    }
    wchar_t title[1024]{};
    const int n = GetWindowTextW(hwnd, title, 1024);
    if (n <= 0) {
        return TRUE;
    }
    if (lower_wide(title).find(search->needle) != std::wstring::npos) {
        search->hwnd = hwnd;
        return FALSE;
    }
    return TRUE;
}

std::wstring temp_path() {
    wchar_t dir[MAX_PATH]{};
    DWORD n = GetTempPathW(MAX_PATH, dir);
    if (n == 0 || n >= MAX_PATH) {
        return {};
    }
    wchar_t file[MAX_PATH]{};
    swprintf_s(file, L"%sturbo-shot-%lu-%llu.png", dir,
               (unsigned long) GetCurrentProcessId(),
               (unsigned long long) GetTickCount64());
    return file;
}

} // namespace

std::string list_windows() {
    struct Item {
        std::wstring title;
        DWORD pid;
    };
    std::vector<Item> items;
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto * out = reinterpret_cast<std::vector<Item> *>(lp);
        if (!IsWindowVisible(hwnd)) {
            return TRUE;
        }
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (ex & WS_EX_TOOLWINDOW) {
            return TRUE;
        }
        wchar_t title[1024]{};
        const int n = GetWindowTextW(hwnd, title, 1024);
        if (n <= 0) {
            return TRUE;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        out->push_back({std::wstring(title, n), pid});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&items));

    std::string out;
    int count = 0;
    for (const auto & item : items) {
        if (count++ >= 80) {
            out += "... (window list truncated)\n";
            break;
        }
        out += "[" + std::to_string((unsigned long) item.pid) + "] " +
               wide_to_utf8(item.title) + "\n";
    }
    return out.empty() ? "no visible top-level windows" : out;
}

bool capture(const std::string & target, image::Attachment & out, std::string & err) {
    ensure_gdiplus();
    CLSID png{};
    if (!png_encoder(png)) {
        err = "PNG encoder unavailable";
        return false;
    }

    const std::string low = [&] {
        std::string s = target;
        for (char & c : s) {
            c = (char) std::tolower((unsigned char) c);
        }
        return s;
    }();
    const bool full = target.empty() || low == "screen" || low == "full" ||
                      low == "desktop" || low == "all";

    HDC screen = GetDC(nullptr);
    if (!screen) {
        err = "GetDC failed";
        return false;
    }

    int x = 0, y = 0, w = 0, h = 0;
    HWND window = nullptr;
    if (!full) {
        WindowSearch search;
        search.needle = lower_wide(utf8_to_wide(target));
        EnumWindows(find_window_cb, reinterpret_cast<LPARAM>(&search));
        if (!search.hwnd) {
            ReleaseDC(nullptr, screen);
            err = "window not found (use list_windows to see titles): " + target;
            return false;
        }
        window = search.hwnd;
        RECT rect{};
        if (!GetWindowRect(window, &rect) || rect.right <= rect.left || rect.bottom <= rect.top) {
            ReleaseDC(nullptr, screen);
            err = "cannot read window rectangle";
            return false;
        }
        x = rect.left;
        y = rect.top;
        w = rect.right - rect.left;
        h = rect.bottom - rect.top;
    } else {
        x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    }
    if (w <= 0 || h <= 0) {
        ReleaseDC(nullptr, screen);
        err = "empty capture rectangle";
        return false;
    }

    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateCompatibleBitmap(screen, w, h);
    if (!mem || !bitmap) {
        if (mem) DeleteDC(mem);
        if (bitmap) DeleteObject(bitmap);
        ReleaseDC(nullptr, screen);
        err = "cannot create capture surface";
        return false;
    }
    HGDIOBJ old = SelectObject(mem, bitmap);
    bool ok = false;
    if (window) {
        ok = PrintWindow(window, mem, 2) != FALSE; // PW_RENDERFULLCONTENT
    }
    if (!ok) {
        ok = BitBlt(mem, 0, 0, w, h, screen, x, y, SRCCOPY | CAPTUREBLT) != FALSE;
    }
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    if (!ok) {
        DeleteObject(bitmap);
        err = "screen capture failed (window minimized or protected?)";
        return false;
    }

    const std::wstring tmp = temp_path();
    if (tmp.empty()) {
        DeleteObject(bitmap);
        err = "cannot create temporary file path";
        return false;
    }
    {
        Bitmap image(bitmap, nullptr);
        const Status st = image.Save(tmp.c_str(), &png, nullptr);
        DeleteObject(bitmap);
        if (st != Ok) {
            DeleteFileW(tmp.c_str());
            err = "PNG save failed";
            return false;
        }
    }

    const std::string utf8_tmp = wide_to_utf8(tmp);
    std::string load_err;
    const bool loaded = image::load(utf8_tmp, out, load_err);
    DeleteFileW(tmp.c_str()); // screenshots never persist after encoding
    if (!loaded) {
        err = "captured screenshot could not be encoded: " + load_err;
        return false;
    }
    return true;
}

} // namespace screenshot

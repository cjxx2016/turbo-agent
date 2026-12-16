// C++/WinRT's SDK projection currently pulls the legacy coroutine header when
// compiling as C++17; silence the deprecation static_assert.
#define _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS 1
#define _ALLOW_COROUTINE_ABI_MISMATCH 1
#include "screenshot.h"

#include <windows.h>
#include <objidl.h>
#include <propidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#endif

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <d3d11.h>
#include <dxgi.h>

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

struct WgcFrameState {
    std::mutex mutex;
    std::condition_variable cv;
    bool ready = false;
    std::string error;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels;
};

// Windows Graphics Capture asks DWM for the window's composed surface, so a
// visible window can be captured while covered by other windows (background /
// occluded) without bringing it to the foreground. Minimized windows may not
// produce frames; callers still fall back to PrintWindow and BitBlt.
bool capture_window_wgc(HWND window, const CLSID & png,
                        image::Attachment & out, std::string & err) {
    try {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (...) {
            // A thread already in another apartment can still use COM; the
            // capture frame pool below is free-threaded.
        }
        if (!winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported()) {
            err = "Windows Graphics Capture is not supported";
            return false;
        }
        auto interop = winrt::get_activation_factory<
            winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
            IGraphicsCaptureItemInterop>();
        winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
        winrt::check_hresult(interop->CreateForWindow(
            window,
            winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(),
            winrt::put_abi(item)));

        winrt::com_ptr<ID3D11Device> d3d_device;
        D3D_FEATURE_LEVEL feature = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            d3d_device.put(), &feature, nullptr);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                d3d_device.put(), &feature, nullptr);
        }
        winrt::check_hresult(hr);

        winrt::com_ptr<ID3D11DeviceContext> context;
        d3d_device->GetImmediateContext(context.put());

        winrt::com_ptr<IDXGIDevice> dxgi_device;
        winrt::check_hresult(d3d_device->QueryInterface(
            IID_PPV_ARGS(dxgi_device.put())));
        winrt::com_ptr<IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(
            dxgi_device.get(), inspectable.put()));
        auto direct_device = inspectable.as<
            winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();

        const auto size = item.Size();
        if (size.Width <= 0 || size.Height <= 0) {
            err = "WGC window has empty size";
            return false;
        }
        auto pool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
            direct_device,
            winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            2, size);
        auto session = pool.CreateCaptureSession(item);
        try {
            session.IsCursorCaptureEnabled(false);
        } catch (...) {
        }

        auto state = std::make_shared<WgcFrameState>();
        auto d3d_ref = d3d_device;
        auto ctx_ref = context;
        // FrameArrived passes the pool as sender and an opaque object as args;
        // the actual frame is obtained with TryGetNextFrame().
        auto revoker = pool.FrameArrived(winrt::auto_revoke,
            [state, d3d_ref, ctx_ref](
                winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool const & sender,
                winrt::Windows::Foundation::IInspectable const &) {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->ready || !state->error.empty()) {
                    return;
                }
                try {
                    auto frame = sender.TryGetNextFrame();
                    if (!frame) {
                        throw std::runtime_error("WGC returned a null frame");
                    }
                    auto surface = frame.Surface();
                    winrt::com_ptr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
                    winrt::check_hresult(winrt::get_unknown(surface)->QueryInterface(
                        winrt::guid_of<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>(),
                        access.put_void()));
                    winrt::com_ptr<ID3D11Texture2D> texture;
                    winrt::check_hresult(access->GetInterface(
                        winrt::guid_of<ID3D11Texture2D>(),
                        reinterpret_cast<void **>(texture.put())));
                    D3D11_TEXTURE2D_DESC desc{};
                    texture->GetDesc(&desc);
                    D3D11_TEXTURE2D_DESC staging_desc = desc;
                    staging_desc.Usage = D3D11_USAGE_STAGING;
                    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    staging_desc.BindFlags = 0;
                    staging_desc.MiscFlags = 0;
                    staging_desc.ArraySize = 1;
                    staging_desc.MipLevels = 1;
                    staging_desc.SampleDesc.Count = 1;
                    staging_desc.SampleDesc.Quality = 0;
                    winrt::com_ptr<ID3D11Texture2D> staging;
                    winrt::check_hresult(d3d_ref->CreateTexture2D(
                        &staging_desc, nullptr, staging.put()));
                    ctx_ref->CopyResource(staging.get(), texture.get());
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    winrt::check_hresult(ctx_ref->Map(staging.get(), 0,
                        D3D11_MAP_READ, 0, &mapped));
                    state->width = desc.Width;
                    state->height = desc.Height;
                    state->pixels.resize(
                        static_cast<size_t>(desc.Width) * desc.Height * 4);
                    for (uint32_t y = 0; y < desc.Height; ++y) {
                        std::memcpy(
                            state->pixels.data() + static_cast<size_t>(y) * desc.Width * 4,
                            static_cast<const uint8_t *>(mapped.pData) +
                                static_cast<size_t>(y) * mapped.RowPitch,
                            static_cast<size_t>(desc.Width) * 4);
                    }
                    ctx_ref->Unmap(staging.get(), 0);
                    state->ready = true;
                } catch (const winrt::hresult_error & e) {
                    state->error = winrt::to_string(e.message());
                } catch (const std::exception & e) {
                    state->error = e.what();
                } catch (...) {
                    state->error = "unknown WGC frame error";
                }
                state->cv.notify_all();
            });

        session.StartCapture();
        {
            std::unique_lock<std::mutex> lock(state->mutex);
            state->cv.wait_for(lock, std::chrono::milliseconds(1200),
                [&] { return state->ready || !state->error.empty(); });
        }
        revoker.revoke();
        session.Close();
        pool.Close();

        if (!state->ready) {
            err = state->error.empty() ? "WGC frame timeout" : state->error;
            return false;
        }
        const std::wstring tmp = temp_path();
        if (tmp.empty()) {
            err = "cannot create temporary file path";
            return false;
        }
        {
            Bitmap bitmap(static_cast<INT>(state->width), static_cast<INT>(state->height),
                static_cast<INT>(state->width * 4), PixelFormat32bppARGB,
                state->pixels.data());
            const Status st = bitmap.Save(tmp.c_str(), &png, nullptr);
            if (st != Ok) {
                DeleteFileW(tmp.c_str());
                err = "PNG save failed";
                return false;
            }
        }
        const std::string utf8_tmp = wide_to_utf8(tmp);
        std::string load_err;
        const bool loaded = image::load(utf8_tmp, out, load_err);
        DeleteFileW(tmp.c_str());
        if (!loaded) {
            err = "captured screenshot could not be encoded: " + load_err;
            return false;
        }
        return true;
    } catch (const winrt::hresult_error & e) {
        err = "WGC: " + winrt::to_string(e.message());
        return false;
    } catch (const std::exception & e) {
        err = std::string("WGC: ") + e.what();
        return false;
    } catch (...) {
        err = "WGC: unknown error";
        return false;
    }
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

    int x = 0, y = 0, w = 0, h = 0;
    HWND window = nullptr;
    std::string wgc_err;
    if (!full) {
        WindowSearch search;
        search.needle = lower_wide(utf8_to_wide(target));
        EnumWindows(find_window_cb, reinterpret_cast<LPARAM>(&search));
        if (!search.hwnd) {
            err = "window not found (use list_windows to see titles): " + target;
            return false;
        }
        window = search.hwnd;
        if (capture_window_wgc(window, png, out, wgc_err)) {
            return true;
        }
        RECT rect{};
        if (!GetWindowRect(window, &rect) || rect.right <= rect.left || rect.bottom <= rect.top) {
            err = "cannot read window rectangle" + (wgc_err.empty() ? "" : " (WGC: " + wgc_err + ")");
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
        err = "empty capture rectangle";
        return false;
    }

    HDC screen = GetDC(nullptr);
    if (!screen) {
        err = "GetDC failed";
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
        err = "screen capture failed (window minimized or protected?)" +
              (wgc_err.empty() ? "" : " (WGC: " + wgc_err + ")");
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

// Privacy modes implementation — see Privacy.h.
//
// Runs inside the per-session host process, so overlay windows appear on the
// user's desktop. A dedicated thread owns the overlay windows and the
// low-level input hooks (both need a pumping thread). Commands from the HTTP
// thread are marshalled synchronously through a small request/response queue.

#include "Privacy.h"
#include <windows.h>
#include <objbase.h>
#include <gdiplus.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include "privacy_photo.inc"
#include "VirtualDisplay.h"

namespace privacy {
namespace {

constexpr wchar_t kCtlClass[] = L"Technic RemotePrivacyCtl";
constexpr wchar_t kOverlayClass[] = L"Technic RemotePrivacyOverlay";
constexpr UINT kCmdApply = WM_APP + 0x41;
constexpr UINT kReassertTimerId = 0x5052;

enum class Style { Photo, Black };
enum class Action { Off, Photo, Black };

struct ApplyRequest {
    Action action;
    std::string err;     // filled by the privacy thread
    bool ok = false;
    HANDLE done = nullptr;
};

std::mutex gMutex;                 // guards the request below + state flags
std::atomic<Action> gCurrent{Action::Off};
std::atomic<Action> gPending{Action::Off};
ApplyRequest *gRequest = nullptr;  // only non-null during a synchronous call
HWND gCtl = nullptr;
DWORD gThreadId = 0;

std::vector<HWND> gOverlays;
HHOOK gKeyHook = nullptr;
HHOOK gMouseHook = nullptr;
ULONG_PTR gGdiplusToken = 0;
Gdiplus::Bitmap *gPhoto = nullptr;

bool applyOnThread(Action action, std::string *err);

// --- GDI+ setup -----------------------------------------------------------

bool ensureGdiplus() {
    if (gPhoto) return true;
    Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&gGdiplusToken, &input, nullptr) != Gdiplus::Ok) return false;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, privacy_photo::kPngSize);
    if (!mem) return false;
    void *ptr = GlobalLock(mem);
    if (!ptr) {
        GlobalFree(mem);
        return false;
    }
    memcpy(ptr, privacy_photo::kPng, privacy_photo::kPngSize);
    GlobalUnlock(mem);
    IStream *stream = nullptr;
    if (CreateStreamOnHGlobal(mem, TRUE, &stream) != S_OK) {
        GlobalFree(mem);
        return false;
    }
    gPhoto = Gdiplus::Bitmap::FromStream(stream);
    stream->Release();
    return gPhoto != nullptr;
}

// --- Input hooks ----------------------------------------------------------

LRESULT CALLBACK privacyKeyHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        auto *info = reinterpret_cast<KBDLLHOOKSTRUCT *>(lp);
        if (!(info->flags & LLKHF_INJECTED)) return 1; // swallow physical input
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

LRESULT CALLBACK privacyMouseHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        auto *info = reinterpret_cast<MSLLHOOKSTRUCT *>(lp);
        if (!(info->flags & LLMHF_INJECTED)) return 1;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

bool startInputHooks() {
    if (gKeyHook) return true;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    gKeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, privacyKeyHook, inst, 0);
    gMouseHook = SetWindowsHookExW(WH_MOUSE_LL, privacyMouseHook, inst, 0);
    if (!gKeyHook || !gMouseHook) {
        if (gKeyHook) { UnhookWindowsHookEx(gKeyHook); gKeyHook = nullptr; }
        if (gMouseHook) { UnhookWindowsHookEx(gMouseHook); gMouseHook = nullptr; }
        return false;
    }
    return true;
}

void stopInputHooks() {
    if (gKeyHook) { UnhookWindowsHookEx(gKeyHook); gKeyHook = nullptr; }
    if (gMouseHook) { UnhookWindowsHookEx(gMouseHook); gMouseHook = nullptr; }
}

// --- Overlay windows ------------------------------------------------------

void paintOverlay(HWND w, Style style) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(w, &ps);
    RECT rc{};
    GetClientRect(w, &rc);
    if (style == Style::Black || !gPhoto) {
        HBRUSH br = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(dc, &rc, br);
        DeleteObject(br);
    } else {
        Gdiplus::Graphics gfx(dc);
        gfx.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        // Cover the monitor, preserving the photo's aspect ratio.
        UINT iw = gPhoto->GetWidth(), ih = gPhoto->GetHeight();
        double scale = std::max(static_cast<double>(rc.right) / iw,
                                static_cast<double>(rc.bottom) / ih);
        double dw = iw * scale, dh = ih * scale;
        double dx = (rc.right - dw) / 2.0, dy = (rc.bottom - dh) / 2.0;
        Gdiplus::Status st = gfx.DrawImage(gPhoto, static_cast<INT>(dx), static_cast<INT>(dy),
                                           static_cast<INT>(dw), static_cast<INT>(dh));
        if (st != Gdiplus::Ok) {
            HBRUSH br = CreateSolidBrush(RGB(0, 0, 0));
            FillRect(dc, &rc, br);
            DeleteObject(br);
        }
    }
    EndPaint(w, &ps);
}

LRESULT CALLBACK overlayProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    const Style *style = reinterpret_cast<const Style *>(
        GetWindowLongPtrW(w, GWLP_USERDATA));
    switch (msg) {
    case WM_PAINT:
        paintOverlay(w, style ? *style : Style::Black);
        return 0;
    case WM_ERASEBKGND: {
        HDC dc = (HDC)wp;
        RECT rc{};
        GetClientRect(w, &rc);
        HBRUSH br = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(dc, &rc, br);
        DeleteObject(br);
        return 1;
    }
    case WM_TIMER:
        // Keep the overlays above everything (lock screens, alerts, ...).
        if (wp == kReassertTimerId) SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0,
                                                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return 0;
    case WM_DISPLAYCHANGE:
        InvalidateRect(w, nullptr, FALSE);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

void destroyOverlays() {
    for (HWND w : gOverlays) {
        if (w && IsWindow(w)) {
            KillTimer(w, kReassertTimerId);
            DestroyWindow(w);
        }
    }
    gOverlays.clear();
}

struct MonitorEnumCtx {
    Style style;
    HINSTANCE inst;
};

BOOL CALLBACK monitorEnumProc(HMONITOR, HDC, LPRECT rc, LPARAM lp) {
    auto *ctx = reinterpret_cast<MonitorEnumCtx *>(lp);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    if (!GetClassInfoExW(ctx->inst, kOverlayClass, &wc)) {
        wc = {};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = overlayProc;
        wc.hInstance = ctx->inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kOverlayClass;
        RegisterClassExW(&wc);
    }
    Style *style = new Style(ctx->style);
    HWND w = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kOverlayClass, L"",
                             WS_POPUP | WS_VISIBLE,
                             rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top,
                             nullptr, nullptr, ctx->inst, nullptr);
    if (!w) {
        delete style;
        return TRUE;
    }
    SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(style));
    SetTimer(w, kReassertTimerId, 5000, nullptr);
    SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    // PhotoPrivacy / BlackScreen: keep the overlay out of every screen
    // capture (BitBlt, DXGI duplication, Windows.Graphics.Capture) so the
    // remote viewer keeps seeing the real desktop while the physical
    // monitor shows the image. WDA_EXCLUDEFROMCAPTURE needs Windows 10
    // 2004+; on older systems the overlay simply stays visible in capture.
    if (const auto setAffinity = reinterpret_cast<BOOL(WINAPI*)(HWND, DWORD)>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowDisplayAffinity"))) {
        setAffinity(w, 0x00000011); // WDA_EXCLUDEFROMCAPTURE
    }
    InvalidateRect(w, nullptr, TRUE);
    gOverlays.push_back(w);
    return TRUE;
}

bool coverMonitors(Style style, std::string *err) {
    if (style == Style::Photo && !ensureGdiplus()) {
        if (err) *err = "Could not decode the privacy photo.";
        return false;
    }
    MonitorEnumCtx ctx{style, GetModuleHandleW(nullptr)};
    if (!EnumDisplayMonitors(nullptr, nullptr, monitorEnumProc, (LPARAM)&ctx) || gOverlays.empty()) {
        destroyOverlays();
        if (err) *err = "Could not create the fullscreen overlay.";
        return false;
    }
    return true;
}

// --- Control thread -------------------------------------------------------

LRESULT CALLBACK ctlProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == kCmdApply) {
        ApplyRequest *req = nullptr;
        {
            std::lock_guard<std::mutex> lock(gMutex);
            req = gRequest;
            gRequest = nullptr;
        }
        if (req) {
            req->ok = applyOnThread(req->action, &req->err);
            gCurrent.store(req->ok ? req->action : Action::Off);
            if (req->done) SetEvent(req->done);
        }
        return 0;
    }
    if (msg == WM_TIMER && wp == kReassertTimerId) {
        // Nothing to do; per-window timers re-assert topmost.
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

DWORD WINAPI privacyThread(LPVOID) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = ctlProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kCtlClass;
    RegisterClassExW(&wc);
    gCtl = CreateWindowExW(0, kCtlClass, L"", WS_POPUP, 0, 0, 0, 0,
                           nullptr, nullptr, wc.hInstance, nullptr);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

bool ensureThread() {
    std::lock_guard<std::mutex> lock(gMutex);
    if (gCtl && IsWindow(gCtl)) return true;
    HANDLE t = CreateThread(nullptr, 0, privacyThread, nullptr, 0, &gThreadId);
    if (!t) return false;
    CloseHandle(t);
    for (int i = 0; i < 100 && !(gCtl && IsWindow(gCtl)); ++i) Sleep(20);
    return gCtl && IsWindow(gCtl);
}

bool applyOnThread(Action action, std::string *err) {
    if (action == gCurrent.load()) return true;
    if (gCurrent.load() != Action::Off && action != Action::Off) {
        destroyOverlays();
        stopInputHooks();
        gCurrent.store(Action::Off);
    }
    if (action == Action::Off) {
        destroyOverlays();
        stopInputHooks();
        return true;
    }
    if (action == Action::Black) {
        // The physical screens are about to be covered: make sure a virtual
        // display exists so the technician keeps a working view. The viewer
        // can then switch its stream to the virtual display.
        std::string vErr;
        if (!tv::vdd::setVirtualDisplay(2560, 1440, false, vErr)) {
            if (err) *err = "Virtual Display Driver unavailable: install it from the "
                            "Technic Remote panel (Add Virtual Display) before using "
                            "black mode.";
            return false;
        }
    }
    if (!coverMonitors(action == Action::Photo ? Style::Photo : Style::Black, err))
        return false;
    if (!startInputHooks()) {
        destroyOverlays();
        if (err) *err = "Could not block local input.";
        return false;
    }
    return true;
}

} // namespace

// Marshals the request to the privacy thread (which owns the overlay windows
// and hooks) and waits synchronously for the result.
bool requestApply(Action action, std::string *err) {
    if (action == gCurrent.load()) return true;
    if (!ensureThread()) {
        if (err) *err = "Privacy worker thread unavailable.";
        return false;
    }
    ApplyRequest req;
    req.action = action;
    req.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!req.done) {
        if (err) *err = "Could not create the privacy sync event.";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(gMutex);
        gRequest = &req;
    }
    PostMessageW(gCtl, kCmdApply, 0, 0);
    DWORD wait = WaitForSingleObject(req.done, 10000);
    CloseHandle(req.done);
    {
        std::lock_guard<std::mutex> lock(gMutex);
        gRequest = nullptr;
    }
    if (wait != WAIT_OBJECT_0) {
        if (err) *err = "Privacy operation timed out.";
        return false;
    }
    if (err && !req.err.empty()) *err = req.err;
    return req.ok;
}

bool setPhotoMode(bool enable, std::string *err) {
    return requestApply(enable ? Action::Photo : Action::Off, err);
}

bool setBlackMode(bool enable, std::string *err) {
    return requestApply(enable ? Action::Black : Action::Off, err);
}

bool photoActive() { return gCurrent.load() == Action::Photo; }
bool blackActive() { return gCurrent.load() == Action::Black; }

} // namespace privacy

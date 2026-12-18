#include "capture_window_session.h"
#include "minhook_lite.h"

#include <dxgi1_6.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <sstream>
#include <vector>

namespace uecap {

namespace {

// Dynamic Win32/ComCtl32/Shcore/DXGI bindings (zero new static imports outside kernel32/user32/advapi32).
using PFN_GetDpiForWindow                     = UINT(WINAPI*)(HWND);
using PFN_GetDpiForSystem                     = UINT(WINAPI*)();
using PFN_AdjustWindowRectExForDpi            = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
using PFN_GetWindowDpiAwarenessContext        = void*(WINAPI*)(HWND);
using PFN_GetAwarenessFromDpiAwarenessContext = int(WINAPI*)(void*);
using PFN_AreDpiAwarenessContextsEqual        = BOOL(WINAPI*)(void*, void*);
using PFN_GetDpiForMonitor                    = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
using SUBCLASSPROC_FN                         = LRESULT(CALLBACK*)(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
using PFN_SetWindowSubclass                   = BOOL(WINAPI*)(HWND, SUBCLASSPROC_FN, UINT_PTR, DWORD_PTR);
using PFN_RemoveWindowSubclass                = BOOL(WINAPI*)(HWND, SUBCLASSPROC_FN, UINT_PTR);
using PFN_DefSubclassProc                     = LRESULT(WINAPI*)(HWND, UINT, WPARAM, LPARAM);
using PFN_CreateDXGIFactory1                  = HRESULT(WINAPI*)(REFIID, void**);

struct DynWinApis {
    PFN_GetDpiForWindow                     getDpiForWindow        = nullptr;
    PFN_GetDpiForSystem                     getDpiForSystem        = nullptr;
    PFN_AdjustWindowRectExForDpi            adjustRectExForDpi     = nullptr;
    PFN_GetWindowDpiAwarenessContext        getWinDpiCtx           = nullptr;
    PFN_GetAwarenessFromDpiAwarenessContext getAwarenessFromDpiCtx = nullptr;
    PFN_AreDpiAwarenessContextsEqual        areDpiCtxEqual         = nullptr;
    PFN_GetDpiForMonitor                    getDpiForMonitor       = nullptr;
    PFN_SetWindowSubclass                   setWindowSubclass      = nullptr;
    PFN_RemoveWindowSubclass                removeWindowSubclass   = nullptr;
    PFN_DefSubclassProc                     defSubclassProc        = nullptr;
};

const DynWinApis& WinApis() {
    static const DynWinApis apis = [] {
        DynWinApis a;
        if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
            a.getDpiForWindow        = reinterpret_cast<PFN_GetDpiForWindow>(GetProcAddress(u32, "GetDpiForWindow"));
            a.getDpiForSystem        = reinterpret_cast<PFN_GetDpiForSystem>(GetProcAddress(u32, "GetDpiForSystem"));
            a.adjustRectExForDpi     = reinterpret_cast<PFN_AdjustWindowRectExForDpi>(GetProcAddress(u32, "AdjustWindowRectExForDpi"));
            a.getWinDpiCtx           = reinterpret_cast<PFN_GetWindowDpiAwarenessContext>(GetProcAddress(u32, "GetWindowDpiAwarenessContext"));
            a.getAwarenessFromDpiCtx = reinterpret_cast<PFN_GetAwarenessFromDpiAwarenessContext>(GetProcAddress(u32, "GetAwarenessFromDpiAwarenessContext"));
            a.areDpiCtxEqual         = reinterpret_cast<PFN_AreDpiAwarenessContextsEqual>(GetProcAddress(u32, "AreDpiAwarenessContextsEqual"));
        }
        if (HMODULE shc = hook::LoadSystem32Module(L"shcore.dll")) {
            a.getDpiForMonitor = reinterpret_cast<PFN_GetDpiForMonitor>(GetProcAddress(shc, "GetDpiForMonitor"));
        }
        if (HMODULE cc = hook::LoadSystem32Module(L"comctl32.dll")) {
            a.setWindowSubclass    = reinterpret_cast<PFN_SetWindowSubclass>(GetProcAddress(cc, "SetWindowSubclass"));
            a.removeWindowSubclass = reinterpret_cast<PFN_RemoveWindowSubclass>(GetProcAddress(cc, "RemoveWindowSubclass"));
            a.defSubclassProc      = reinterpret_cast<PFN_DefSubclassProc>(GetProcAddress(cc, "DefSubclassProc"));
        }
        return a;
    }();
    return apis;
}

std::string WideToUtf8Sess(const wchar_t* wstr) {
    if (!wstr || !*wstr) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::string EscapeJsonSess(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\"') out += "\\\"";
        else if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string ToLowerAsciiSess(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return s;
}

UINT QueryWindowDpi(HWND hwnd) {
    if (hwnd && WinApis().getDpiForWindow) {
        const UINT d = WinApis().getDpiForWindow(hwnd);
        if (d > 0) return d;
    }
    return 96u;
}

UINT ResolveEffectiveNcDpi(HWND hwnd, UINT fallbackDpi) {
    const UINT d = fallbackDpi ? fallbackDpi : 96u;
    if (!hwnd || !WinApis().getWinDpiCtx) return d;
    void* ctx = WinApis().getWinDpiCtx(hwnd);
    if (!ctx) return d;
    // Per-Monitor v2 automatically scales non-client chrome to the window's active DPI.
    void* pmv2 = reinterpret_cast<void*>(static_cast<intptr_t>(-4));
    if (WinApis().areDpiCtxEqual && WinApis().areDpiCtxEqual(ctx, pmv2)) {
        return d;
    }
    if (WinApis().getAwarenessFromDpiCtx) {
        const int aw = WinApis().getAwarenessFromDpiCtx(ctx);
        if (aw == 0 /*DPI_AWARENESS_UNAWARE*/) return 96u;
        // System-aware and Per-Monitor v1 (UE4/UE5 default without EnableNonClientDpiScaling)
        // keep the standard non-client frame sized at system DPI even after WM_DPICHANGED
        // updates GetDpiForWindow(hwnd). Hosts that DO enable EnableNonClientDpiScaling or use
        // custom WM_NCCALCSIZE are corrected by the measured-NC cache and pre-WM_SIZE snap.
        if (aw == 1 /*DPI_AWARENESS_SYSTEM_AWARE*/ || aw == 2 /*DPI_AWARENESS_PER_MONITOR_AWARE*/) {
            if (WinApis().getDpiForSystem) {
                const UINT sysDpi = WinApis().getDpiForSystem();
                if (sysDpi > 0) return sysDpi;
            }
        }
    }
    return d;
}

LONG_PTR MaskNcStyle(LONG_PTR style) {
    return style & ~static_cast<LONG_PTR>(WS_VISIBLE | WS_DISABLED | WS_CLIPSIBLINGS | WS_CLIPCHILDREN);
}

LONG_PTR MaskNcExStyle(LONG_PTR exStyle) {
    return exStyle & ~static_cast<LONG_PTR>(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_APPWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT);
}

// Single active session state per process (one active CaptureManager session at a time).
constexpr UINT_PTR kWindowSessionSubclassId = 0x55454331u; // 'UEC1'

struct ActiveWinSessState {
    std::mutex            opMu;
    SRWLOCK               snapLock       = SRWLOCK_INIT;
    HWND                  hwnd           = nullptr;
    DWORD                 ownerTid       = 0;
    bool                  active         = false;
    bool                  modified       = false;
    bool                  subInstalled   = false;
    bool                  hasSavedOrig   = false;
    bool                  resized        = false;
    bool                  usedPopup      = false;
    bool                  restorePending = false;
    bool                  pendingResize  = false;
    bool                  pendingMoveWin = false;
    int                   pendingMoveX   = 0;
    int                   pendingMoveY   = 0;
    LONG_PTR              origStyle      = 0;
    LONG_PTR              origExStyle    = 0;
    RECT                  origWinRect    {};
    RECT                  origClientRect {};
    WINDOWPLACEMENT       origPlacement  {};
    bool                  hasOrigPlacement = false;
    RECT                  origMonitorRect  {};
    wchar_t               origMonitorDevice[CCHDEVICENAME]{};
    bool                  origWasBorderlessMonitorFit = false;
    UINT                  origDpi        = 96u;
    WindowRestoreOverride persistedRestoreOverride{};
    bool                  lastRestoreUsedUserTakeover = false;
    std::string           route          = "unchanged";
    bool                  explicitMonitor= false;
    std::string           requestedMonitorId;
    uint32_t              requestedMonW  = 0;
    uint32_t              requestedMonH  = 0;
    std::string           monitorId;
    bool                  monitorVerified= true;
    bool                  monitorMatched = true;
    std::string           lastError;

    // Owner-thread-only measured non-client inset cache & re-entrancy guard.
    bool                  hasMeasuredNc     = false;
    HWND                  measuredNcHwnd    = nullptr;
    DWORD                 measuredNcTid     = 0;
    LONG_PTR              measuredNcStyle   = 0;
    LONG_PTR              measuredNcExStyle = 0;
    UINT                  measuredNcDpi     = 0;
    int                   measuredNcW       = 0;
    int                   measuredNcH       = 0;
    int                   snapGuardDepth    = 0;

    std::atomic<bool>     relaxMinMax{ false };
    std::atomic<bool>     lockSize{ false };
    std::atomic<bool>     inOwnResize{ false };
    std::atomic<bool>     deferCrossThreadEnd{ false };
    std::atomic<uint64_t> sessionGen{ 1 };
    std::atomic<uint32_t> targetW{ 0 };
    std::atomic<uint32_t> targetH{ 0 };
    std::atomic<uint32_t> currentDpi{ 96 };
    std::atomic<uint64_t> sizeOverrides{ 0 };
    std::atomic<uint64_t> styleOverrides{ 0 };
};

ActiveWinSessState g_ws;

void ResetMeasuredNc() {
    g_ws.hasMeasuredNc     = false;
    g_ws.measuredNcHwnd    = nullptr;
    g_ws.measuredNcTid     = 0;
    g_ws.measuredNcStyle   = 0;
    g_ws.measuredNcExStyle = 0;
    g_ws.measuredNcDpi     = 0;
    g_ws.measuredNcW       = 0;
    g_ws.measuredNcH       = 0;
}

void RecordMeasuredNc(HWND hwnd, LONG_PTR style, LONG_PTR exStyle, UINT dpi, int ncW, int ncH) {
    if (!hwnd || ncW < 0 || ncH < 0 || ncW > 512 || ncH > 512) return;
    g_ws.hasMeasuredNc     = true;
    g_ws.measuredNcHwnd    = hwnd;
    g_ws.measuredNcTid     = GetCurrentThreadId();
    g_ws.measuredNcStyle   = MaskNcStyle(style);
    g_ws.measuredNcExStyle = MaskNcExStyle(exStyle);
    g_ws.measuredNcDpi     = dpi ? dpi : 96u;
    g_ws.measuredNcW       = ncW;
    g_ws.measuredNcH       = ncH;
}

bool TryGetMeasuredNc(HWND hwnd, LONG_PTR style, LONG_PTR exStyle, UINT dpi, int& outNcW, int& outNcH) {
    if (!hwnd || !g_ws.hasMeasuredNc || g_ws.measuredNcHwnd != hwnd || g_ws.measuredNcTid != GetCurrentThreadId()) {
        return false;
    }
    if (IsIconic(hwnd) || IsZoomed(hwnd)) return false;
    const UINT keyDpi = dpi ? dpi : 96u;
    if (g_ws.measuredNcStyle != MaskNcStyle(style) ||
        g_ws.measuredNcExStyle != MaskNcExStyle(exStyle) ||
        g_ws.measuredNcDpi != keyDpi)
    {
        return false;
    }
    outNcW = g_ws.measuredNcW;
    outNcH = g_ws.measuredNcH;
    return true;
}

void ComputeOuterSizeForClient(HWND hwnd, uint32_t clientW, uint32_t clientH, LONG_PTR style, LONG_PTR exStyle, UINT dpi, int& outOuterW, int& outOuterH) {
    int ncW = 0, ncH = 0;
    if (TryGetMeasuredNc(hwnd, style, exStyle, dpi, ncW, ncH)) {
        outOuterW = static_cast<int>(clientW) + ncW;
        outOuterH = static_cast<int>(clientH) + ncH;
        return;
    }
    RECT r{ 0, 0, static_cast<LONG>(clientW), static_cast<LONG>(clientH) };
    const UINT ncDpi = ResolveEffectiveNcDpi(hwnd, dpi);
    bool adjusted = false;
    if (WinApis().adjustRectExForDpi) {
        adjusted = (WinApis().adjustRectExForDpi(&r, static_cast<DWORD>(style), FALSE, static_cast<DWORD>(exStyle), ncDpi) != FALSE);
    }
    if (!adjusted) {
        AdjustWindowRectEx(&r, static_cast<DWORD>(style), FALSE, static_cast<DWORD>(exStyle));
    }
    outOuterW = static_cast<int>(r.right - r.left);
    outOuterH = static_cast<int>(r.bottom - r.top);
}

// Re-snaps outer window dimensions on the owner thread using the live (window - client) delta
// when a DPI change, style mutation, or custom WM_NCCALCSIZE leaves client size off-target.
// Returns true if the window was destroyed or cleanly snapped to exact (tw, th).
bool SnapClientSizeToTarget(HWND hwnd, uint32_t tw, uint32_t th, int& outCorrW, int& outCorrH) {
    outCorrW = 0;
    outCorrH = 0;
    if (!hwnd || tw < 64u || th < 64u || g_ws.snapGuardDepth >= 2) return false;
    if (g_ws.inOwnResize.load(std::memory_order_acquire)) return false;
    if (!IsWindow(hwnd) || IsIconic(hwnd) || IsZoomed(hwnd)) return false;

    RECT cr{}, wr{};
    if (!GetClientRect(hwnd, &cr) || !GetWindowRect(hwnd, &wr)) return false;
    const int cliW = static_cast<int>(cr.right - cr.left);
    const int cliH = static_cast<int>(cr.bottom - cr.top);
    const int winW = static_cast<int>(wr.right - wr.left);
    const int winH = static_cast<int>(wr.bottom - wr.top);
    if (cliW == static_cast<int>(tw) && cliH == static_cast<int>(th)) return false;
    if (cliW <= 0 || cliH <= 0 || winW <= 0 || winH <= 0) return false;

    const int ncW = winW - cliW;
    const int ncH = winH - cliH;
    if (ncW < 0 || ncH < 0 || ncW > 512 || ncH > 512) return false;

    const int corrW = static_cast<int>(tw) + ncW;
    const int corrH = static_cast<int>(th) + ncH;
    if ((corrW == winW && corrH == winH) || corrW < 64 || corrH < 64 || corrW > 16384 || corrH > 16384) return false;

    RecordMeasuredNc(hwnd, GetWindowLongPtrW(hwnd, GWL_STYLE), GetWindowLongPtrW(hwnd, GWL_EXSTYLE), QueryWindowDpi(hwnd), ncW, ncH);
    ++g_ws.snapGuardDepth;
    g_ws.inOwnResize.store(true, std::memory_order_release);
    SetWindowPos(hwnd, nullptr, 0, 0, corrW, corrH, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    g_ws.inOwnResize.store(false, std::memory_order_release);
    --g_ws.snapGuardDepth;

    if (!IsWindow(hwnd)) return true;
    RECT cr2{};
    if (GetClientRect(hwnd, &cr2) &&
        static_cast<int>(cr2.right - cr2.left) == static_cast<int>(tw) &&
        static_cast<int>(cr2.bottom - cr2.top) == static_cast<int>(th))
    {
        g_ws.sizeOverrides.fetch_add(1u, std::memory_order_relaxed);
        outCorrW = corrW;
        outCorrH = corrH;
        return true;
    }
    return false;
}

LRESULT CALLBACK WindowSessionSubclassProc(
    HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/)
{
    if (msg == WM_NCDESTROY) {
        if (WinApis().removeWindowSubclass) {
            WinApis().removeWindowSubclass(hwnd, WindowSessionSubclassProc, uIdSubclass);
        }
        AcquireSRWLockExclusive(&g_ws.snapLock);
        if (g_ws.hwnd == hwnd) {
            g_ws.subInstalled                = false;
            g_ws.hasSavedOrig                = false;
            g_ws.hasOrigPlacement            = false;
            g_ws.origWasBorderlessMonitorFit = false;
            g_ws.origMonitorDevice[0]        = L'\0';
            g_ws.resized                     = false;
            g_ws.active                      = false;
            g_ws.modified       = false;
            g_ws.restorePending = false;
            g_ws.hwnd           = nullptr;
            g_ws.ownerTid       = 0;
            g_ws.relaxMinMax.store(false, std::memory_order_release);
            g_ws.lockSize.store(false, std::memory_order_release);
            ResetMeasuredNc();
        }
        ReleaseSRWLockExclusive(&g_ws.snapLock);
        return WinApis().defSubclassProc ? WinApis().defSubclassProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    if (msg == WM_GETMINMAXINFO && g_ws.relaxMinMax.load(std::memory_order_acquire)) {
        LRESULT res = WinApis().defSubclassProc ? WinApis().defSubclassProc(hwnd, msg, wp, lp) : 0;
        const uint32_t tw = g_ws.targetW.load(std::memory_order_acquire);
        const uint32_t th = g_ws.targetH.load(std::memory_order_acquire);
        if (tw >= 64u && th >= 64u && lp != 0) {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            const LONG_PTR st = GetWindowLongPtrW(hwnd, GWL_STYLE);
            const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            const UINT dpi = QueryWindowDpi(hwnd);
            int needW = static_cast<int>(tw), needH = static_cast<int>(th);
            ComputeOuterSizeForClient(hwnd, tw, th, st, ex, dpi, needW, needH);
            // Minimal relax (`§2.4`): only lift ceiling to max(orig, needed), never hardcoded 16384.
            if (mmi->ptMaxTrackSize.x < needW) mmi->ptMaxTrackSize.x = needW;
            if (mmi->ptMaxTrackSize.y < needH) mmi->ptMaxTrackSize.y = needH;
            if (mmi->ptMaxSize.x < needW)      mmi->ptMaxSize.x      = needW;
            if (mmi->ptMaxSize.y < needH)      mmi->ptMaxSize.y      = needH;
        }
        return res;
    }

    if (msg == WM_NCCALCSIZE && wp != 0 && lp != 0 &&
        (g_ws.relaxMinMax.load(std::memory_order_acquire) || g_ws.lockSize.load(std::memory_order_acquire)))
    {
        auto* ncc = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
        const RECT propOuter = ncc->rgrc[0];
        const LRESULT res = WinApis().defSubclassProc ? WinApis().defSubclassProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
        if (IsWindow(hwnd) && !IsIconic(hwnd) && !IsZoomed(hwnd)) {
            const int propW = static_cast<int>(propOuter.right - propOuter.left);
            const int propH = static_cast<int>(propOuter.bottom - propOuter.top);
            const int cliW  = static_cast<int>(ncc->rgrc[0].right - ncc->rgrc[0].left);
            const int cliH  = static_cast<int>(ncc->rgrc[0].bottom - ncc->rgrc[0].top);
            if (propW >= 64 && propH >= 64 && cliW >= 0 && cliH >= 0 && propW >= cliW && propH >= cliH) {
                RecordMeasuredNc(hwnd, GetWindowLongPtrW(hwnd, GWL_STYLE), GetWindowLongPtrW(hwnd, GWL_EXSTYLE),
                                 QueryWindowDpi(hwnd), propW - cliW, propH - cliH);
            }
        }
        return res;
    }

    if (msg == WM_DISPLAYCHANGE || msg == WM_THEMECHANGED || msg == WM_SETTINGCHANGE) {
        ResetMeasuredNc();
        return WinApis().defSubclassProc ? WinApis().defSubclassProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    if (msg == WM_WINDOWPOSCHANGING && g_ws.lockSize.load(std::memory_order_acquire) &&
        !g_ws.inOwnResize.load(std::memory_order_acquire) && lp != 0)
    {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        const bool isMinimizing   = (IsIconic(hwnd) != FALSE) ||
                                    ((pos->flags & SWP_NOMOVE) == 0 && pos->x <= -30000 && pos->y <= -30000);
        const bool hasSize        = ((pos->flags & SWP_NOSIZE) == 0) && !isMinimizing;
        const bool frameOnlyCheck = !hasSize && !isMinimizing && (pos->flags & SWP_FRAMECHANGED) != 0 && !IsZoomed(hwnd);
        if (hasSize || frameOnlyCheck) {
            const uint32_t tw = g_ws.targetW.load(std::memory_order_acquire);
            const uint32_t th = g_ws.targetH.load(std::memory_order_acquire);
            if (tw >= 64u && th >= 64u) {
                const LONG_PTR st = GetWindowLongPtrW(hwnd, GWL_STYLE);
                const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                const UINT dpi = QueryWindowDpi(hwnd);
                int needW = static_cast<int>(tw), needH = static_cast<int>(th);
                ComputeOuterSizeForClient(hwnd, tw, th, st, ex, dpi, needW, needH);
                if (hasSize) {
                    if (pos->cx != needW || pos->cy != needH) {
                        pos->cx = needW;
                        pos->cy = needH;
                        g_ws.sizeOverrides.fetch_add(1u, std::memory_order_relaxed);
                    }
                } else {
                    RECT wr{};
                    if (GetWindowRect(hwnd, &wr) &&
                        ((wr.right - wr.left) != needW || (wr.bottom - wr.top) != needH))
                    {
                        pos->flags &= ~static_cast<UINT>(SWP_NOSIZE);
                        pos->cx = needW;
                        pos->cy = needH;
                        g_ws.sizeOverrides.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            }
        }
    }

    if (msg == WM_WINDOWPOSCHANGED && g_ws.lockSize.load(std::memory_order_acquire) &&
        !g_ws.inOwnResize.load(std::memory_order_acquire) && lp != 0)
    {
        const auto* pos = reinterpret_cast<const WINDOWPOS*>(lp);
        if (((pos->flags & SWP_NOSIZE) == 0 || (pos->flags & SWP_FRAMECHANGED) != 0) &&
            (pos->flags & SWP_HIDEWINDOW) == 0)
        {
            const uint32_t tw = g_ws.targetW.load(std::memory_order_acquire);
            const uint32_t th = g_ws.targetH.load(std::memory_order_acquire);
            int corrW = 0, corrH = 0;
            if (SnapClientSizeToTarget(hwnd, tw, th, corrW, corrH)) {
                if (!IsWindow(hwnd)) return 0;
                const bool onlySize = (pos->flags & (SWP_NOMOVE | SWP_SHOWWINDOW | SWP_HIDEWINDOW | SWP_FRAMECHANGED)) == SWP_NOMOVE;
                if (onlySize) return 0;
                WINDOWPOS fixedPos = *pos;
                fixedPos.cx = corrW;
                fixedPos.cy = corrH;
                fixedPos.flags |= (SWP_NOSIZE | 0x0800u /*SWP_NOCLIENTSIZE*/);
                return WinApis().defSubclassProc
                    ? WinApis().defSubclassProc(hwnd, msg, wp, reinterpret_cast<LPARAM>(&fixedPos))
                    : DefWindowProcW(hwnd, msg, wp, reinterpret_cast<LPARAM>(&fixedPos));
            }
        }
    }

    if (msg == WM_STYLECHANGING && g_ws.lockSize.load(std::memory_order_acquire) &&
        !g_ws.inOwnResize.load(std::memory_order_acquire) && wp == static_cast<WPARAM>(GWL_STYLE) && lp != 0)
    {
        // Audit-only in Phase 1 MVP (`§2.4`): track style mutations without overriding.
        const auto* ss = reinterpret_cast<const STYLESTRUCT*>(lp);
        if (ss->styleOld != ss->styleNew) {
            g_ws.styleOverrides.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    if (msg == WM_DPICHANGED) {
        const UINT newDpi = static_cast<UINT>(LOWORD(wp));
        if (newDpi > 0) g_ws.currentDpi.store(newDpi, std::memory_order_release);
        const bool locked = g_ws.lockSize.load(std::memory_order_acquire);
        const bool ownResize = g_ws.inOwnResize.load(std::memory_order_acquire);
        const uint32_t tw = g_ws.targetW.load(std::memory_order_acquire);
        const uint32_t th = g_ws.targetH.load(std::memory_order_acquire);
        if ((locked || ownResize) && lp != 0 && tw >= 64u && th >= 64u) {
            auto* suggested = reinterpret_cast<RECT*>(lp);
            const LONG_PTR st = GetWindowLongPtrW(hwnd, GWL_STYLE);
            const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            int needW = static_cast<int>(tw), needH = static_cast<int>(th);
            ComputeOuterSizeForClient(hwnd, tw, th, st, ex, newDpi ? newDpi : 96u, needW, needH);
            suggested->right  = suggested->left + needW;
            suggested->bottom = suggested->top  + needH;
        }
        const LRESULT res = WinApis().defSubclassProc ? WinApis().defSubclassProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
        if (locked && !ownResize && tw >= 64u && th >= 64u && g_ws.lockSize.load(std::memory_order_acquire) && IsWindow(hwnd)) {
            int corrW = 0, corrH = 0;
            (void)SnapClientSizeToTarget(hwnd, tw, th, corrW, corrH);
        }
        return res;
    }

    return WinApis().defSubclassProc ? WinApis().defSubclassProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

enum class GuiOpKind : uint8_t { None = 0, PrepareRelax, LockOnly, ApplyResize, RestoreAndRemove };

struct GuiOpRequest {
    uintptr_t         opToken     = 0;
    uint64_t          sessionGen  = 0;
    GuiOpKind         op          = GuiOpKind::None;
    uint32_t          targetW     = 0;
    uint32_t          targetH     = 0;
    bool              moveWindow  = false;
    int               moveX       = 0;
    int               moveY       = 0;
    bool              preserveUserGeometry = false;
    uint32_t          userClientW = 0;
    uint32_t          userClientH = 0;
    int32_t           userWindowMode = -1;
    std::atomic<bool> abandoned{ false };
    std::atomic<bool> done{ false };
    bool              ok          = false;
    bool              usedPopup   = false;
    uint32_t          actualCliW  = 0;
    uint32_t          actualCliH  = 0;
    uint32_t          dpi         = 96;
};

SRWLOCK                                    g_guiOpLock = SRWLOCK_INIT;
std::atomic<uintptr_t>                     g_nextGuiOpToken{ 1 };
std::vector<std::shared_ptr<GuiOpRequest>> g_pendingGuiOps;

void SaveOrigWindowStateIfNeeded(HWND hwnd) {
    AcquireSRWLockShared(&g_ws.snapLock);
    const bool already = g_ws.hasSavedOrig;
    ReleaseSRWLockShared(&g_ws.snapLock);
    if (already) return;

    const LONG_PTR st  = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex  = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    RECT wr{}, cr{};
    GetWindowRect(hwnd, &wr);
    GetClientRect(hwnd, &cr);
    const UINT dpi = QueryWindowDpi(hwnd);
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(WINDOWPLACEMENT);
    const bool haveWp = (GetWindowPlacement(hwnd, &wp) != FALSE);
    RECT monRect{};
    bool borderlessFit = false;
    wchar_t monDev[CCHDEVICENAME]{};
    if (HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            monRect = mi.rcMonitor;
            std::memcpy(monDev, mi.szDevice, sizeof(monDev));
            monDev[CCHDEVICENAME - 1] = L'\0';
            const bool noFrame = (st & (WS_CAPTION | WS_THICKFRAME)) == 0;
            const auto nearEq = [](LONG a, LONG b) { return (a >= b ? a - b : b - a) <= 2; };
            borderlessFit = noFrame && !IsIconic(hwnd) && !IsZoomed(hwnd) &&
                            nearEq(wr.left, monRect.left) && nearEq(wr.top, monRect.top) &&
                            nearEq(wr.right, monRect.right) && nearEq(wr.bottom, monRect.bottom);
        }
    }

    AcquireSRWLockExclusive(&g_ws.snapLock);
    if (!g_ws.hasSavedOrig) {
        g_ws.origStyle                   = st;
        g_ws.origExStyle                 = ex;
        g_ws.origWinRect                 = wr;
        g_ws.origClientRect              = cr;
        g_ws.origPlacement               = wp;
        g_ws.hasOrigPlacement            = haveWp;
        g_ws.origMonitorRect             = monRect;
        std::memcpy(g_ws.origMonitorDevice, monDev, sizeof(monDev));
        g_ws.origWasBorderlessMonitorFit = borderlessFit;
        g_ws.origDpi                     = dpi;
        g_ws.hasSavedOrig                = true;
    }
    ReleaseSRWLockExclusive(&g_ws.snapLock);
}

bool EnsureSubclassInstalledOnOwner(HWND hwnd) {
    AcquireSRWLockShared(&g_ws.snapLock);
    const bool already = g_ws.subInstalled;
    ReleaseSRWLockShared(&g_ws.snapLock);
    if (already) return true;
    if (!WinApis().setWindowSubclass || !WinApis().defSubclassProc) return false;
    if (!hook::PinModuleForProcessLifetime(reinterpret_cast<void*>(&WindowSessionSubclassProc))) return false;
    if (!WinApis().setWindowSubclass(hwnd, WindowSessionSubclassProc, kWindowSessionSubclassId, 0)) return false;
    AcquireSRWLockExclusive(&g_ws.snapLock);
    g_ws.subInstalled = true;
    ReleaseSRWLockExclusive(&g_ws.snapLock);
    return true;
}

void ExecuteGuiOpOnOwnerThread(HWND hwnd, GuiOpRequest& req) {
    if (!IsWindow(hwnd)) {
        req.ok = false;
        req.done.store(true, std::memory_order_release);
        return;
    }

    if (req.op != GuiOpKind::RestoreAndRemove) {
        if (req.abandoned.load(std::memory_order_acquire) ||
            (req.sessionGen != 0 && req.sessionGen != g_ws.sessionGen.load(std::memory_order_acquire)))
        {
            req.ok = false;
            req.done.store(true, std::memory_order_release);
            return;
        }
    } else if (req.sessionGen != 0 && req.sessionGen != g_ws.sessionGen.load(std::memory_order_acquire)) {
        // Stale restore from an older session superseded by a newer generation.
        req.ok = false;
        req.done.store(true, std::memory_order_release);
        return;
    }

    if (req.op == GuiOpKind::PrepareRelax || req.op == GuiOpKind::LockOnly) {
        SaveOrigWindowStateIfNeeded(hwnd);
        (void)EnsureSubclassInstalledOnOwner(hwnd);
        g_ws.targetW.store(req.targetW, std::memory_order_release);
        g_ws.targetH.store(req.targetH, std::memory_order_release);
        ResetMeasuredNc();
        g_ws.relaxMinMax.store(true, std::memory_order_release);
        if (req.op == GuiOpKind::LockOnly &&
            !req.abandoned.load(std::memory_order_acquire) &&
            (req.sessionGen == 0 || req.sessionGen == g_ws.sessionGen.load(std::memory_order_acquire)))
        {
            g_ws.lockSize.store(true, std::memory_order_release);
        }
        const UINT dpi = QueryWindowDpi(hwnd);
        g_ws.currentDpi.store(dpi, std::memory_order_release);
        RECT cr{};
        GetClientRect(hwnd, &cr);
        req.actualCliW = (cr.right > cr.left) ? static_cast<uint32_t>(cr.right - cr.left) : 0u;
        req.actualCliH = (cr.bottom > cr.top) ? static_cast<uint32_t>(cr.bottom - cr.top) : 0u;
        req.dpi        = dpi;
        req.ok         = true;
        req.done.store(true, std::memory_order_release);
        return;
    }

    if (req.op == GuiOpKind::ApplyResize) {
        SaveOrigWindowStateIfNeeded(hwnd);
        (void)EnsureSubclassInstalledOnOwner(hwnd);

        g_ws.targetW.store(req.targetW, std::memory_order_release);
        g_ws.targetH.store(req.targetH, std::memory_order_release);
        ResetMeasuredNc();
        g_ws.relaxMinMax.store(true, std::memory_order_release);
        g_ws.inOwnResize.store(true, std::memory_order_release);

        // Exit minimized/maximized shell state without activating so oversized sizing & NC probes succeed.
        if (IsIconic(hwnd) || IsZoomed(hwnd)) {
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            if (IsZoomed(hwnd)) {
                const LONG_PTR unzoom = GetWindowLongPtrW(hwnd, GWL_STYLE) & ~static_cast<LONG_PTR>(WS_MAXIMIZE);
                SetWindowLongPtrW(hwnd, GWL_STYLE, unzoom);
            }
        }

        // Attempt 1: Preserve original window style with WM_GETMINMAXINFO minimal relax.
        LONG_PTR st = GetWindowLongPtrW(hwnd, GWL_STYLE);
        LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        UINT dpi = QueryWindowDpi(hwnd);
        g_ws.currentDpi.store(dpi, std::memory_order_release);

        int outerW = static_cast<int>(req.targetW);
        int outerH = static_cast<int>(req.targetH);
        ComputeOuterSizeForClient(hwnd, req.targetW, req.targetH, st, ex, dpi, outerW, outerH);

        const UINT baseFlags = SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED |
                               (req.moveWindow ? 0u : SWP_NOMOVE);
        AcquireSRWLockExclusive(&g_ws.snapLock);
        g_ws.resized = true;
        ReleaseSRWLockExclusive(&g_ws.snapLock);
        SetWindowPos(hwnd, nullptr, req.moveX, req.moveY, outerW, outerH, baseFlags);

        RECT cr{};
        GetClientRect(hwnd, &cr);
        uint32_t cliW = (cr.right > cr.left) ? static_cast<uint32_t>(cr.right - cr.left) : 0u;
        uint32_t cliH = (cr.bottom > cr.top) ? static_cast<uint32_t>(cr.bottom - cr.top) : 0u;

        // Attempt 1b: If the actual non-client delta differed or a cross-DPI move landed off-size,
        // retry once with the measured live (window - client) delta before falling back to WS_POPUP.
        if ((cliW != req.targetW || cliH != req.targetH) && cliW > 0u && cliH > 0u && !IsIconic(hwnd) && !IsZoomed(hwnd)) {
            RECT wr{};
            if (GetWindowRect(hwnd, &wr)) {
                const int curWinW = static_cast<int>(wr.right - wr.left);
                const int curWinH = static_cast<int>(wr.bottom - wr.top);
                const int ncW = curWinW - static_cast<int>(cliW);
                const int ncH = curWinH - static_cast<int>(cliH);
                if (ncW >= 0 && ncH >= 0 && ncW <= 512 && ncH <= 512) {
                    const int retryW = static_cast<int>(req.targetW) + ncW;
                    const int retryH = static_cast<int>(req.targetH) + ncH;
                    if ((retryW != curWinW || retryH != curWinH || req.moveWindow) &&
                        retryW >= 64 && retryH >= 64 && retryW <= 16384 && retryH <= 16384)
                    {
                        st  = GetWindowLongPtrW(hwnd, GWL_STYLE);
                        ex  = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                        dpi = QueryWindowDpi(hwnd);
                        RecordMeasuredNc(hwnd, st, ex, dpi, ncW, ncH);
                        SetWindowPos(hwnd, nullptr, req.moveX, req.moveY, retryW, retryH, baseFlags);
                        GetClientRect(hwnd, &cr);
                        cliW = (cr.right > cr.left) ? static_cast<uint32_t>(cr.right - cr.left) : 0u;
                        cliH = (cr.bottom > cr.top) ? static_cast<uint32_t>(cr.bottom - cr.top) : 0u;
                    }
                }
            }
        }

        // Attempt 2: If clamped with original style, temporarily switch to WS_POPUP (never adding WS_EX_TRANSPARENT!).
        bool usedPopup = false;
        if (cliW != req.targetW || cliH != req.targetH) {
            st  = GetWindowLongPtrW(hwnd, GWL_STYLE);
            ex  = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            dpi = QueryWindowDpi(hwnd);
            LONG_PTR popSt = st;
            popSt &= ~static_cast<LONG_PTR>(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX |
                                            WS_SYSMENU | WS_BORDER | WS_DLGFRAME | WS_MAXIMIZE | WS_MINIMIZE);
            popSt |= WS_POPUP;
            int popOuterW = static_cast<int>(req.targetW);
            int popOuterH = static_cast<int>(req.targetH);
            ComputeOuterSizeForClient(hwnd, req.targetW, req.targetH, popSt, ex, dpi, popOuterW, popOuterH);
            SetWindowLongPtrW(hwnd, GWL_STYLE, popSt);
            SetWindowPos(hwnd, nullptr, req.moveX, req.moveY, popOuterW, popOuterH, baseFlags);
            GetClientRect(hwnd, &cr);
            cliW = (cr.right > cr.left) ? static_cast<uint32_t>(cr.right - cr.left) : 0u;
            cliH = (cr.bottom > cr.top) ? static_cast<uint32_t>(cr.bottom - cr.top) : 0u;
            // Attempt 2b: Account for any residual GWL_EXSTYLE or custom WM_NCCALCSIZE delta.
            if ((cliW != req.targetW || cliH != req.targetH) && cliW > 0u && cliH > 0u) {
                RECT wr{};
                if (GetWindowRect(hwnd, &wr)) {
                    const int ncW = static_cast<int>(wr.right - wr.left) - static_cast<int>(cliW);
                    const int ncH = static_cast<int>(wr.bottom - wr.top) - static_cast<int>(cliH);
                    const int retryW = static_cast<int>(req.targetW) + ncW;
                    const int retryH = static_cast<int>(req.targetH) + ncH;
                    if (ncW >= 0 && ncH >= 0 && ncW <= 512 && ncH <= 512 &&
                        (retryW != popOuterW || retryH != popOuterH) &&
                        retryW >= 64 && retryH >= 64 && retryW <= 16384 && retryH <= 16384)
                    {
                        RecordMeasuredNc(hwnd, popSt, ex, dpi, ncW, ncH);
                        SetWindowPos(hwnd, nullptr, req.moveX, req.moveY, retryW, retryH, baseFlags);
                        GetClientRect(hwnd, &cr);
                        cliW = (cr.right > cr.left) ? static_cast<uint32_t>(cr.right - cr.left) : 0u;
                        cliH = (cr.bottom > cr.top) ? static_cast<uint32_t>(cr.bottom - cr.top) : 0u;
                    }
                }
            }
            usedPopup = true;
        }

        g_ws.inOwnResize.store(false, std::memory_order_release);
        if (!req.abandoned.load(std::memory_order_acquire) &&
            (req.sessionGen == 0 || req.sessionGen == g_ws.sessionGen.load(std::memory_order_acquire)))
        {
            g_ws.lockSize.store(true, std::memory_order_release);
        }

        req.usedPopup  = usedPopup;
        req.actualCliW = cliW;
        req.actualCliH = cliH;
        req.dpi        = QueryWindowDpi(hwnd);
        req.ok         = (cliW == req.targetW && cliH == req.targetH);
        req.done.store(true, std::memory_order_release);
        return;
    }

    if (req.op == GuiOpKind::RestoreAndRemove) {
        g_ws.lockSize.store(false, std::memory_order_release);
        g_ws.relaxMinMax.store(false, std::memory_order_release);
        g_ws.inOwnResize.store(true, std::memory_order_release);
        ResetMeasuredNc();

        bool wasSub = false;
        bool hadOrig = false;
        bool wasResized = false;
        bool wasUsedPopup = false;
        uint32_t prevTargetW = g_ws.targetW.load(std::memory_order_acquire);
        uint32_t prevTargetH = g_ws.targetH.load(std::memory_order_acquire);
        LONG_PTR origStyle = 0;
        RECT origWinRect{};
        RECT origClientRect{};
        UINT origDpi = 96u;
        WINDOWPLACEMENT origWp{};
        bool haveWp = false;
        RECT origMonRect{};
        wchar_t origMonDev[CCHDEVICENAME]{};
        bool borderlessFit = false;
        AcquireSRWLockShared(&g_ws.snapLock);
        wasSub         = g_ws.subInstalled;
        hadOrig        = g_ws.hasSavedOrig;
        wasResized     = g_ws.resized;
        wasUsedPopup   = g_ws.usedPopup;
        origStyle      = g_ws.origStyle;
        origWinRect    = g_ws.origWinRect;
        origClientRect = g_ws.origClientRect;
        origDpi        = g_ws.origDpi;
        origWp         = g_ws.origPlacement;
        haveWp         = g_ws.hasOrigPlacement;
        origMonRect    = g_ws.origMonitorRect;
        std::memcpy(origMonDev, g_ws.origMonitorDevice, sizeof(origMonDev));
        origMonDev[CCHDEVICENAME - 1] = L'\0';
        borderlessFit  = g_ws.origWasBorderlessMonitorFit;
        ReleaseSRWLockShared(&g_ws.snapLock);

        if (wasSub && WinApis().removeWindowSubclass) {
            WinApis().removeWindowSubclass(hwnd, WindowSessionSubclassProc, kWindowSessionSubclassId);
            AcquireSRWLockExclusive(&g_ws.snapLock);
            g_ws.subInstalled = false;
            ReleaseSRWLockExclusive(&g_ws.snapLock);
        }

        bool restoredOk = true;
        if (hadOrig) {
            if (wasResized && req.preserveUserGeometry) {
                // F-P1-01: User selected a third resolution mid-session; NEVER snap back to origWinRect!
                if (wasUsedPopup && req.userWindowMode != 0 && req.userWindowMode != 1) {
                    const LONG_PTR restoreStyle = origStyle & ~static_cast<LONG_PTR>(WS_MINIMIZE | WS_MAXIMIZE);
                    SetWindowLongPtrW(hwnd, GWL_STYLE, restoreStyle);
                    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
                    if ((restoreStyle & WS_POPUP) == 0 && (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_POPUP) != 0) {
                        restoredOk = false;
                    }
                }
                RECT curCr{};
                uint32_t curCliW = 0, curCliH = 0;
                if (GetClientRect(hwnd, &curCr)) {
                    curCliW = (curCr.right > curCr.left) ? static_cast<uint32_t>(curCr.right - curCr.left) : 0u;
                    curCliH = (curCr.bottom > curCr.top) ? static_cast<uint32_t>(curCr.bottom - curCr.top) : 0u;
                }
                const bool stuckAtTemp = (prevTargetW >= 64u && prevTargetH >= 64u && curCliW == prevTargetW && curCliH == prevTargetH);
                const bool shouldApplyUserSize =
                    (req.userClientW >= 64u && req.userClientH >= 64u) &&
                    (curCliW != req.userClientW || curCliH != req.userClientH) &&
                    (req.userWindowMode == 2 || (req.userWindowMode < 0 && stuckAtTemp)) &&
                    !IsIconic(hwnd) && !IsZoomed(hwnd);
                if (shouldApplyUserSize) {
                    const LONG_PTR stNow = GetWindowLongPtrW(hwnd, GWL_STYLE);
                    const LONG_PTR exNow = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                    const UINT dpiNow = QueryWindowDpi(hwnd);
                    int outW = static_cast<int>(req.userClientW);
                    int outH = static_cast<int>(req.userClientH);
                    ComputeOuterSizeForClient(hwnd, req.userClientW, req.userClientH, stNow, exNow, dpiNow, outW, outH);
                    const bool swp1Ok = (SetWindowPos(hwnd, nullptr, 0, 0, outW, outH,
                                               SWP_NOMOVE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED) != FALSE);
                    restoredOk = restoredOk && swp1Ok;
                    if (restoredOk) {
                        if (!GetClientRect(hwnd, &curCr)) {
                            restoredOk = false;
                        } else {
                            curCliW = (curCr.right > curCr.left) ? static_cast<uint32_t>(curCr.right - curCr.left) : 0u;
                            curCliH = (curCr.bottom > curCr.top) ? static_cast<uint32_t>(curCr.bottom - curCr.top) : 0u;
                            if (curCliW != req.userClientW || curCliH != req.userClientH) {
                                RECT wrNow{};
                                if (GetWindowRect(hwnd, &wrNow) && curCliW > 0 && curCliH > 0) {
                                    const int ncW = static_cast<int>(wrNow.right - wrNow.left) - static_cast<int>(curCliW);
                                    const int ncH = static_cast<int>(wrNow.bottom - wrNow.top) - static_cast<int>(curCliH);
                                    if (ncW >= 0 && ncH >= 0 && ncW <= 512 && ncH <= 512) {
                                        restoredOk = (SetWindowPos(hwnd, nullptr, 0, 0,
                                            static_cast<int>(req.userClientW) + ncW, static_cast<int>(req.userClientH) + ncH,
                                            SWP_NOMOVE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED) != FALSE);
                                    } else {
                                        restoredOk = false;
                                    }
                                } else {
                                    restoredOk = false;
                                }
                                // F-P2-08: Verify final client rect AFTER the second corrective pass!
                                if (restoredOk) {
                                    if (!GetClientRect(hwnd, &curCr)) {
                                        restoredOk = false;
                                    } else {
                                        curCliW = (curCr.right > curCr.left) ? static_cast<uint32_t>(curCr.right - curCr.left) : 0u;
                                        curCliH = (curCr.bottom > curCr.top) ? static_cast<uint32_t>(curCr.bottom - curCr.top) : 0u;
                                        if (curCliW != req.userClientW || curCliH != req.userClientH) {
                                            restoredOk = false;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            } else if (wasResized) {
                const LONG_PTR restoreStyle = origStyle & ~static_cast<LONG_PTR>(WS_MINIMIZE | WS_MAXIMIZE);
                SetWindowLongPtrW(hwnd, GWL_STYLE, restoreStyle);
                const bool origMin = haveWp && (origWp.showCmd == SW_SHOWMINIMIZED || origWp.showCmd == SW_MINIMIZE || origWp.showCmd == SW_SHOWMINNOACTIVE);
                const bool origMax = haveWp && (origWp.showCmd == SW_SHOWMAXIMIZED || origWp.showCmd == SW_MAXIMIZE);
                bool hasExpectedRect = false;
                RECT expectedRect{};
                bool checkedMinOrUnmin = false;
                if (origMin || origMax) {
                    WINDOWPLACEMENT wp = origWp;
                    wp.length = sizeof(WINDOWPLACEMENT);
                    wp.showCmd = origMin ? SW_SHOWMINNOACTIVE : SW_SHOWMAXIMIZED;
                    restoredOk = (SetWindowPlacement(hwnd, &wp) != FALSE);
                } else if (borderlessFit) {
                    // Resolve the *original* monitor (by saved szDevice first, then fallback to
                    // MonitorFromRect(&origMonRect)), NEVER MonitorFromWindow(hwnd): on heterogeneous
                    // multi-monitor setups (`--monitor m2`, `secondary_monitor`, or spanning 5K/8K),
                    // `hwnd` is currently on/overlapping a different monitor.
                    RECT targetRect = origWinRect;
                    struct FindMonCtx {
                        const wchar_t* wantDev = nullptr;
                        bool           found   = false;
                        RECT           rect{};
                    } findCtx{ origMonDev, false, {} };
                    if (origMonDev[0] != L'\0') {
                        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hM, HDC, LPRECT, LPARAM lp) -> BOOL {
                            auto* ctx = reinterpret_cast<FindMonCtx*>(lp);
                            MONITORINFOEXW mi{};
                            mi.cbSize = sizeof(mi);
                            if (GetMonitorInfoW(hM, &mi) && _wcsicmp(mi.szDevice, ctx->wantDev) == 0) {
                                ctx->rect  = mi.rcMonitor;
                                ctx->found = true;
                                return FALSE;
                            }
                            return TRUE;
                        }, reinterpret_cast<LPARAM>(&findCtx));
                    }
                    if (!findCtx.found && origMonRect.right > origMonRect.left && origMonRect.bottom > origMonRect.top) {
                        if (HMONITOR hMon = MonitorFromRect(&origMonRect, MONITOR_DEFAULTTONEAREST)) {
                            MONITORINFO mi{};
                            mi.cbSize = sizeof(mi);
                            if (GetMonitorInfoW(hMon, &mi)) {
                                findCtx.rect  = mi.rcMonitor;
                                findCtx.found = true;
                            }
                        }
                    }
                    if (findCtx.found) {
                        const LONG origMW = origMonRect.right - origMonRect.left;
                        const LONG origMH = origMonRect.bottom - origMonRect.top;
                        const LONG curMW  = findCtx.rect.right - findCtx.rect.left;
                        const LONG curMH  = findCtx.rect.bottom - findCtx.rect.top;
                        if (curMW > 0 && curMH > 0 &&
                            (curMW != origMW || curMH != origMH ||
                             findCtx.rect.left != origMonRect.left || findCtx.rect.top != origMonRect.top))
                        {
                            targetRect = findCtx.rect;
                        }
                    }
                    const int tw = targetRect.right - targetRect.left;
                    const int th = targetRect.bottom - targetRect.top;
                    if (tw > 0 && th > 0) {
                        expectedRect = targetRect;
                        hasExpectedRect = true;
                        restoredOk = (SetWindowPos(hwnd, nullptr, targetRect.left, targetRect.top,
                                                   tw, th, SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED) != FALSE);
                    }
                } else if (haveWp && origWinRect.left <= -30000 && origWinRect.top <= -30000) {
                    WINDOWPLACEMENT wp = origWp;
                    wp.length = sizeof(WINDOWPLACEMENT);
                    wp.showCmd = SW_SHOWNOACTIVATE;
                    checkedMinOrUnmin = true;
                    restoredOk = (SetWindowPlacement(hwnd, &wp) != FALSE);
                } else {
                    const int origW = origWinRect.right - origWinRect.left;
                    const int origH = origWinRect.bottom - origWinRect.top;
                    if (origW > 0 && origH > 0) {
                        expectedRect = origWinRect;
                        hasExpectedRect = true;
                        restoredOk = (SetWindowPos(hwnd, nullptr, origWinRect.left, origWinRect.top,
                                                   origW, origH, SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED) != FALSE);
                    }
                }
                // F-P2-08: Read back actual HWND frame style, show state, outer rect, AND client rect on owner thread.
                if (restoredOk && IsWindow(hwnd)) {
                    constexpr LONG_PTR kFrameStyleMask =
                        WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_BORDER | WS_DLGFRAME |
                        WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
                    const LONG_PTR curStyleNow = GetWindowLongPtrW(hwnd, GWL_STYLE);
                    if ((curStyleNow & kFrameStyleMask) != (restoreStyle & kFrameStyleMask)) {
                        restoredOk = false;
                    } else if (origMin) {
                        if (!IsIconic(hwnd)) restoredOk = false;
                    } else if (origMax) {
                        if (!IsZoomed(hwnd)) restoredOk = false;
                    } else if (hasExpectedRect) {
                        if (IsIconic(hwnd) || IsZoomed(hwnd)) {
                            restoredOk = false;
                        } else {
                            RECT curWr{}, curCr{};
                            if (!GetWindowRect(hwnd, &curWr) || !GetClientRect(hwnd, &curCr)) {
                                restoredOk = false;
                            } else {
                                auto near2 = [](LONG a, LONG b) { return (a >= b ? a - b : b - a) <= 2; };
                                const LONG expW = expectedRect.right - expectedRect.left;
                                const LONG expH = expectedRect.bottom - expectedRect.top;
                                const LONG curW = curWr.right - curWr.left;
                                const LONG curH = curWr.bottom - curWr.top;
                                if (!near2(curW, expW) || !near2(curH, expH) ||
                                    !near2(curWr.left, expectedRect.left) || !near2(curWr.top, expectedRect.top))
                                {
                                    restoredOk = false;
                                } else {
                                    const LONG curCliW  = curCr.right - curCr.left;
                                    const LONG curCliH  = curCr.bottom - curCr.top;
                                    const LONG origCliW = origClientRect.right - origClientRect.left;
                                    const LONG origCliH = origClientRect.bottom - origClientRect.top;
                                    const bool monitorResizedBorderless =
                                        borderlessFit &&
                                        ((expectedRect.right - expectedRect.left) != (origWinRect.right - origWinRect.left) ||
                                         (expectedRect.bottom - expectedRect.top) != (origWinRect.bottom - origWinRect.top));
                                    if (monitorResizedBorderless) {
                                        if (!near2(curCliW, expW) || !near2(curCliH, expH)) {
                                            restoredOk = false;
                                        }
                                    } else if (origCliW > 0 && origCliH > 0) {
                                        if (curCliW <= 0 || curCliH <= 0) {
                                            restoredOk = false;
                                        } else if (QueryWindowDpi(hwnd) == origDpi &&
                                                   (!near2(curCliW, origCliW) || !near2(curCliH, origCliH)))
                                        {
                                            restoredOk = false;
                                        }
                                    }
                                }
                            }
                        }
                    } else if (checkedMinOrUnmin) {
                        RECT curWr{};
                        if (IsIconic(hwnd) || (GetWindowRect(hwnd, &curWr) && curWr.left <= -30000 && curWr.top <= -30000)) {
                            restoredOk = false;
                        }
                    }
                }
            }
            if (restoredOk) {
                AcquireSRWLockExclusive(&g_ws.snapLock);
                g_ws.hasSavedOrig                = false;
                g_ws.hasOrigPlacement            = false;
                g_ws.origWasBorderlessMonitorFit = false;
                g_ws.origMonitorDevice[0]        = L'\0';
                g_ws.resized                     = false;
                ReleaseSRWLockExclusive(&g_ws.snapLock);
            }
        }
        g_ws.inOwnResize.store(false, std::memory_order_release);
        req.ok = restoredOk;
        req.done.store(true, std::memory_order_release);
        return;
    }
}

LRESULT CALLBACK CallWndProcDispatch(int code, WPARAM wp, LPARAM lp) {
    if (code >= 0 && lp != 0) {
        const auto* cwp = reinterpret_cast<const CWPSTRUCT*>(lp);
        if (cwp->message == WM_NULL &&
            cwp->wParam == reinterpret_cast<WPARAM>(&CallWndProcDispatch) &&
            cwp->lParam != 0)
        {
            const uintptr_t token = static_cast<uintptr_t>(cwp->lParam);
            std::shared_ptr<GuiOpRequest> req;
            AcquireSRWLockExclusive(&g_guiOpLock);
            for (auto it = g_pendingGuiOps.begin(); it != g_pendingGuiOps.end(); ++it) {
                if (*it && (*it)->opToken == token) {
                    req = std::move(*it);
                    g_pendingGuiOps.erase(it);
                    break;
                }
            }
            ReleaseSRWLockExclusive(&g_guiOpLock);
            if (req && !req->done.load(std::memory_order_acquire)) {
                ExecuteGuiOpOnOwnerThread(cwp->hwnd, *req);
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

bool DispatchOnWindowThread(HWND hwnd, const std::shared_ptr<GuiOpRequest>& req, bool* outClaimed = nullptr) {
    if (outClaimed) *outClaimed = false;
    if (!req || !hwnd || !IsWindow(hwnd)) return false;
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (!tid || pid != GetCurrentProcessId()) return false;

    if (tid == GetCurrentThreadId()) {
        if (outClaimed) *outClaimed = true;
        ExecuteGuiOpOnOwnerThread(hwnd, *req);
        return req->done.load(std::memory_order_acquire);
    }

    if (!hook::PinModuleForProcessLifetime(reinterpret_cast<void*>(&CallWndProcDispatch))) {
        return false;
    }

    uintptr_t token = g_nextGuiOpToken.fetch_add(1u, std::memory_order_relaxed);
    if (token == 0) token = g_nextGuiOpToken.fetch_add(1u, std::memory_order_relaxed);
    req->opToken = token;

    AcquireSRWLockExclusive(&g_guiOpLock);
    g_pendingGuiOps.push_back(req);
    ReleaseSRWLockExclusive(&g_guiOpLock);

    HHOOK hHook = SetWindowsHookExW(WH_CALLWNDPROC, CallWndProcDispatch, nullptr, tid);
    if (!hHook) {
        AcquireSRWLockExclusive(&g_guiOpLock);
        for (auto it = g_pendingGuiOps.begin(); it != g_pendingGuiOps.end(); ++it) {
            if (*it && (*it)->opToken == token) {
                g_pendingGuiOps.erase(it);
                break;
            }
        }
        ReleaseSRWLockExclusive(&g_guiOpLock);
        return false;
    }

    const UINT timeoutMs = 3000u;
    DWORD_PTR res = 0;
    SendMessageTimeoutW(hwnd, WM_NULL, reinterpret_cast<WPARAM>(&CallWndProcDispatch),
                        static_cast<LPARAM>(token), SMTO_ABORTIFHUNG | SMTO_BLOCK, timeoutMs, &res);
    UnhookWindowsHookEx(hHook);

    if (!req->done.load(std::memory_order_acquire)) {
        req->abandoned.store(true, std::memory_order_release);
    }
    bool stillQueued = false;
    AcquireSRWLockExclusive(&g_guiOpLock);
    for (auto it = g_pendingGuiOps.begin(); it != g_pendingGuiOps.end(); ++it) {
        if (*it && (*it)->opToken == token) {
            g_pendingGuiOps.erase(it);
            stillQueued = true;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_guiOpLock);
    if (outClaimed) *outClaimed = !stillQueued;
    return req->done.load(std::memory_order_acquire);
}

std::vector<std::pair<std::wstring, bool>> ProbeDxgiHdrOutputs() {
    std::vector<std::pair<std::wstring, bool>> res;
    HMODULE hDxgi = hook::LoadSystem32Module(L"dxgi.dll");
    if (!hDxgi) return res;
    auto fnCreate = reinterpret_cast<PFN_CreateDXGIFactory1>(GetProcAddress(hDxgi, "CreateDXGIFactory1"));
    if (!fnCreate) return res;
    IDXGIFactory1* fac = nullptr;
    if (FAILED(fnCreate(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac))) || !fac) return res;

    for (UINT ai = 0; ai < 8; ++ai) {
        IDXGIAdapter1* adp = nullptr;
        if (FAILED(fac->EnumAdapters1(ai, &adp)) || !adp) break;
        for (UINT oi = 0; oi < 16; ++oi) {
            IDXGIOutput* out = nullptr;
            if (FAILED(adp->EnumOutputs(oi, &out)) || !out) break;
            IDXGIOutput6* out6 = nullptr;
            if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&out6))) && out6) {
                DXGI_OUTPUT_DESC1 d1{};
                if (SUCCEEDED(out6->GetDesc1(&d1))) {
                    const bool isHdr = (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                    res.emplace_back(d1.DeviceName, isHdr);
                }
                out6->Release();
            }
            out->Release();
        }
        adp->Release();
    }
    fac->Release();
    return res;
}

bool EndSessionLocked(bool forceRestore = false, const WindowRestoreOverride* overrideRestore = nullptr) {
    g_ws.lockSize.store(false, std::memory_order_release);
    g_ws.relaxMinMax.store(false, std::memory_order_release);

    HWND target = nullptr;
    bool needRestore = false;
    WindowRestoreOverride effOvr{};
    AcquireSRWLockExclusive(&g_ws.snapLock);
    target      = g_ws.hwnd;
    needRestore = forceRestore || g_ws.modified || g_ws.subInstalled || g_ws.hasSavedOrig;
    if (overrideRestore && overrideRestore->preserveUserGeometry) {
        g_ws.persistedRestoreOverride = *overrideRestore;
    }
    effOvr = g_ws.persistedRestoreOverride;
    ReleaseSRWLockExclusive(&g_ws.snapLock);

    bool restoredOk = true;
    if (needRestore && target && IsWindow(target)) {
        DWORD pid = 0;
        const DWORD ownerTid = GetWindowThreadProcessId(target, &pid);
        if (g_ws.deferCrossThreadEnd.load(std::memory_order_acquire) && ownerTid != 0 && ownerTid != GetCurrentThreadId()) {
            // Unload owner thread is currently waiting on m_doneEvt; skip cross-thread SendMessageTimeoutW
            // and let the owner thread invoke EndSession() synchronously right after drain returns
            // (preserving `g_ws.persistedRestoreOverride` for the owner thread!).
            restoredOk = false;
        } else {
            auto req = std::make_shared<GuiOpRequest>();
            req->op         = GuiOpKind::RestoreAndRemove;
            req->sessionGen = g_ws.sessionGen.load(std::memory_order_acquire);
            if (effOvr.preserveUserGeometry) {
                req->preserveUserGeometry = true;
                req->userClientW          = effOvr.userClientW;
                req->userClientH          = effOvr.userClientH;
                req->userWindowMode       = effOvr.userWindowMode;
            }
            restoredOk = DispatchOnWindowThread(target, req) && req->ok;
        }
    } else {
        AcquireSRWLockExclusive(&g_ws.snapLock);
        g_ws.hasSavedOrig                = false;
        g_ws.hasOrigPlacement            = false;
        g_ws.origWasBorderlessMonitorFit = false;
        g_ws.origMonitorDevice[0]        = L'\0';
        g_ws.subInstalled                = false;
        g_ws.persistedRestoreOverride    = WindowRestoreOverride{};
        ReleaseSRWLockExclusive(&g_ws.snapLock);
    }

    AcquireSRWLockExclusive(&g_ws.snapLock);
    g_ws.active         = false;
    g_ws.pendingResize  = false;
    g_ws.pendingMoveWin = false;
    g_ws.pendingMoveX   = 0;
    g_ws.pendingMoveY   = 0;
    g_ws.modified       = !restoredOk;
    g_ws.restorePending = !restoredOk;
    if (restoredOk) {
        g_ws.lastRestoreUsedUserTakeover = effOvr.preserveUserGeometry;
        g_ws.persistedRestoreOverride    = WindowRestoreOverride{};
        g_ws.hwnd      = nullptr;
        g_ws.ownerTid  = 0;
        g_ws.resized   = false;
        g_ws.usedPopup = false;
        g_ws.route     = "unchanged";
        g_ws.explicitMonitor = false;
        g_ws.requestedMonitorId.clear();
        g_ws.requestedMonW = 0;
        g_ws.requestedMonH = 0;
        g_ws.monitorId.clear();
        g_ws.monitorVerified = true;
        g_ws.monitorMatched  = true;
        g_ws.lastError.clear();
        g_ws.sessionGen.fetch_add(1u, std::memory_order_acq_rel);
        g_ws.targetW.store(0u, std::memory_order_release);
        g_ws.targetH.store(0u, std::memory_order_release);
        g_ws.sizeOverrides.store(0u, std::memory_order_relaxed);
        g_ws.styleOverrides.store(0u, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_ws.snapLock);
    return restoredOk;
}

} // namespace

CaptureWindowSession::~CaptureWindowSession() {
    EndSession();
}

std::vector<MonitorInfoEntry> CaptureWindowSession::EnumerateMonitors() {
    struct RawMon {
        HMONITOR     hmon = nullptr;
        std::wstring devW;
        bool         primary = false;
        RECT         rect{};
        uint32_t     physicalW = 0;
        uint32_t     physicalH = 0;
        uint32_t     refreshHz = 0;
        uint32_t     dpi = 96;
    };
    std::vector<RawMon> raw;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* vec = reinterpret_cast<std::vector<RawMon>*>(lp);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            RawMon rm{};
            rm.hmon    = hMon;
            rm.devW    = mi.szDevice;
            rm.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            rm.rect    = mi.rcMonitor;
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsExW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm, 0)) {
                rm.physicalW = dm.dmPelsWidth;
                rm.physicalH = dm.dmPelsHeight;
                rm.refreshHz = dm.dmDisplayFrequency;
            }
            UINT dx = 96, dy = 96;
            if (WinApis().getDpiForMonitor && SUCCEEDED(WinApis().getDpiForMonitor(hMon, 0 /*MDT_EFFECTIVE_DPI*/, &dx, &dy)) && dx > 0) {
                rm.dpi = dx;
            }
            const int logW = rm.rect.right - rm.rect.left;
            if (rm.dpi == 96u && rm.physicalW > 0 && logW > 0 && rm.physicalW > static_cast<uint32_t>(logW) + 8u) {
                rm.dpi = static_cast<uint32_t>((static_cast<uint64_t>(rm.physicalW) * 96ull + static_cast<uint64_t>(logW) / 2ull) / static_cast<uint64_t>(logW));
            }
            vec->push_back(std::move(rm));
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&raw));

    std::sort(raw.begin(), raw.end(), [](const RawMon& a, const RawMon& b) {
        if (a.primary != b.primary) return a.primary;
        if (a.rect.left != b.rect.left) return a.rect.left < b.rect.left;
        if (a.rect.top != b.rect.top) return a.rect.top < b.rect.top;
        return a.devW < b.devW;
    });

    const auto hdrMap = ProbeDxgiHdrOutputs();
    std::vector<MonitorInfoEntry> out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        MonitorInfoEntry e{};
        e.id      = "m" + std::to_string(i + 1);
        e.device  = WideToUtf8Sess(raw[i].devW.c_str());
        e.primary = raw[i].primary;
        e.active  = true;
        e.rect      = raw[i].rect;
        e.physicalW = raw[i].physicalW ? raw[i].physicalW : static_cast<uint32_t>(std::max<LONG>(0, raw[i].rect.right - raw[i].rect.left));
        e.physicalH = raw[i].physicalH ? raw[i].physicalH : static_cast<uint32_t>(std::max<LONG>(0, raw[i].rect.bottom - raw[i].rect.top));
        e.refreshHz = raw[i].refreshHz;
        e.dpi       = raw[i].dpi;
        for (const auto& [dn, hdr] : hdrMap) {
            if (_wcsicmp(dn.c_str(), raw[i].devW.c_str()) == 0) {
                e.hdrActive = hdr;
                break;
            }
        }
        out.push_back(std::move(e));
    }
    return out;
}

std::string CaptureWindowSession::BuildMonitorsJson() {
    const auto mons = EnumerateMonitors();
    std::ostringstream oss;
    oss << "{\"ok\":true,\"monitors\":[";
    for (size_t i = 0; i < mons.size(); ++i) {
        const auto& m = mons[i];
        if (i > 0) oss << ",";
        oss << "{\"id\":\"" << EscapeJsonSess(m.id) << "\""
            << ",\"device\":\"" << EscapeJsonSess(m.device) << "\""
            << ",\"primary\":" << (m.primary ? "true" : "false")
            << ",\"active\":" << (m.active ? "true" : "false")
            << ",\"desktop_rect\":[" << m.rect.left << "," << m.rect.top << "," << m.rect.right << "," << m.rect.bottom << "]"
            << ",\"width\":" << m.physicalW
            << ",\"height\":" << m.physicalH
            << ",\"logical_width\":" << (m.rect.right - m.rect.left)
            << ",\"logical_height\":" << (m.rect.bottom - m.rect.top)
            << ",\"refresh_hz\":" << m.refreshHz
            << ",\"dpi\":" << m.dpi
            << ",\"hdr_active\":" << (m.hdrActive ? "true" : "false") << "}";
    }
    oss << "]}";
    return oss.str();
}

bool CaptureWindowSession::PrevalidateMonitorTarget(HWND targetHwnd, const std::string& monitorTarget, std::string& outError) {
    if (!targetHwnd || !IsWindow(targetHwnd)) {
        outError = "window_handle_unavailable";
        return false;
    }
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(targetHwnd, &pid);
    if (!tid || pid != GetCurrentProcessId()) {
        outError = "window_not_owned_by_process";
        return false;
    }
    const std::string monNorm = monitorTarget.empty() ? "auto" : ToLowerAsciiSess(monitorTarget);
    if (monNorm != "auto" && monNorm != "current") {
        const auto mons = EnumerateMonitors();
        for (const auto& m : mons) {
            if (ToLowerAsciiSess(m.id) == monNorm || ToLowerAsciiSess(m.device) == monNorm) {
                return true;
            }
        }
        outError = "monitor_not_found: " + monitorTarget;
        return false;
    }
    return true;
}

bool CaptureWindowSession::BeginSession(
    HWND               targetHwnd,
    uint32_t           targetW,
    uint32_t           targetH,
    const std::string& monitorTarget,
    bool               isBackground,
    uint32_t           liveSwapChainW,
    uint32_t           liveSwapChainH,
    std::string&       outError,
    bool               deferResize)
{
    std::lock_guard opLock(g_ws.opMu);
    {
        AcquireSRWLockShared(&g_ws.snapLock);
        const bool alreadyActive = g_ws.active;
        ReleaseSRWLockShared(&g_ws.snapLock);
        if (alreadyActive) {
            outError = "window_session_already_active";
            return false;
        }
    }

    const std::string monNorm = monitorTarget.empty() ? "auto" : ToLowerAsciiSess(monitorTarget);
    if (targetW == 0 && targetH == 0 && (monNorm == "auto" || monNorm == "current")) {
        return true; // Nothing requested.
    }

    if (!targetHwnd || !IsWindow(targetHwnd)) {
        outError = "window_handle_unavailable";
        return false;
    }
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(targetHwnd, &pid);
    if (!tid || pid != GetCurrentProcessId()) {
        outError = "window_not_owned_by_process";
        return false;
    }

    // Reconcile any lingering restorePending state from a prior failed EndSession (never overwrite a live different HWND!).
    bool hadPendingRestoreOnSameHwnd = false;
    {
        AcquireSRWLockShared(&g_ws.snapLock);
        const HWND prevHwnd = g_ws.hwnd;
        const bool prevDirty = g_ws.restorePending || g_ws.modified || g_ws.hasSavedOrig || g_ws.subInstalled;
        ReleaseSRWLockShared(&g_ws.snapLock);
        if (prevDirty) {
            if (prevHwnd && prevHwnd != targetHwnd) {
                if (!EndSessionLocked() && IsWindow(prevHwnd)) {
                    outError = "previous_window_restore_pending";
                    return false;
                }
            } else if (prevHwnd == targetHwnd) {
                hadPendingRestoreOnSameHwnd = true;
            }
        }
    }

    const auto mons = EnumerateMonitors();
    // Identify current monitor containing targetHwnd
    std::string curMonId;
    RECT curMonRect{};
    HMONITOR hCurMon = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW curMi{};
    curMi.cbSize = sizeof(curMi);
    if (hCurMon && GetMonitorInfoW(hCurMon, &curMi)) {
        curMonRect = curMi.rcMonitor;
        const std::string curDev = WideToUtf8Sess(curMi.szDevice);
        for (const auto& m : mons) {
            if (ToLowerAsciiSess(m.device) == ToLowerAsciiSess(curDev)) {
                curMonId = m.id;
                break;
            }
        }
    }

    bool moveWin = false;
    int  moveX   = 0;
    int  moveY   = 0;
    bool explicitMonitor = false;
    uint32_t reqMonW = 0, reqMonH = 0;
    std::string chosenMonId = curMonId;
    std::string route       = "oversized_windowed";

    // Explicit monitor selection (`--monitor m2` or `\\.\DISPLAY2`)
    if (monNorm != "auto" && monNorm != "current") {
        const MonitorInfoEntry* matched = nullptr;
        for (const auto& m : mons) {
            if (ToLowerAsciiSess(m.id) == monNorm || ToLowerAsciiSess(m.device) == monNorm) {
                matched = &m;
                break;
            }
        }
        if (!matched) {
            outError = "monitor_not_found: " + monitorTarget;
            return false;
        }
        explicitMonitor = true;
        chosenMonId = matched->id;
        reqMonW = std::max(static_cast<uint32_t>(std::max<LONG>(0, matched->rect.right - matched->rect.left)), matched->physicalW);
        reqMonH = std::max(static_cast<uint32_t>(std::max<LONG>(0, matched->rect.bottom - matched->rect.top)), matched->physicalH);
        if (matched->id != curMonId) {
            moveWin = true;
            moveX   = matched->rect.left;
            moveY   = matched->rect.top;
            route   = "secondary_monitor";
        }
    } else if (monNorm == "auto" && targetW > 0 && targetH > 0) {
        // 1. If current SwapChain AND live client rect already match (and not minimized/dirty), keep geometry without resizing,
        //    but still install the subclass size lock so mid-session DPI/resize changes cannot drift the client area.
        RECT liveCr{};
        const bool clientMatches = !IsIconic(targetHwnd) && GetClientRect(targetHwnd, &liveCr) &&
                                   static_cast<uint32_t>(std::max<LONG>(0, liveCr.right - liveCr.left)) == targetW &&
                                   static_cast<uint32_t>(std::max<LONG>(0, liveCr.bottom - liveCr.top)) == targetH;
        if (liveSwapChainW == targetW && liveSwapChainH == targetH && clientMatches) {
            const uint64_t curGen = g_ws.sessionGen.load(std::memory_order_acquire);
            auto lockReq = std::make_shared<GuiOpRequest>();
            lockReq->op         = GuiOpKind::LockOnly;
            lockReq->sessionGen = curGen;
            lockReq->targetW    = targetW;
            lockReq->targetH    = targetH;
            AcquireSRWLockExclusive(&g_ws.snapLock);
            g_ws.hwnd     = targetHwnd;
            g_ws.ownerTid = tid;
            ReleaseSRWLockExclusive(&g_ws.snapLock);
            bool lockClaimed = false;
            const bool lockDispatched = DispatchOnWindowThread(targetHwnd, lockReq, &lockClaimed);
            if (!lockDispatched || !lockReq->ok) {
                outError = "window_gui_dispatch_timeout";
                if (!hadPendingRestoreOnSameHwnd) {
                    EndSessionLocked(lockClaimed);
                } else {
                    g_ws.lockSize.store(false, std::memory_order_release);
                    g_ws.relaxMinMax.store(false, std::memory_order_release);
                }
                return false;
            }
            AcquireSRWLockExclusive(&g_ws.snapLock);
            g_ws.hwnd           = targetHwnd;
            g_ws.ownerTid       = tid;
            g_ws.active         = true;
            g_ws.modified       = hadPendingRestoreOnSameHwnd || g_ws.hasSavedOrig || g_ws.subInstalled;
            g_ws.restorePending = g_ws.modified;
            g_ws.pendingResize  = false;
            g_ws.route          = "already_matched";
            g_ws.monitorId      = chosenMonId;
            g_ws.lastError.clear();
            g_ws.currentDpi.store(lockReq->dpi, std::memory_order_release);
            g_ws.sizeOverrides.store(0, std::memory_order_relaxed);
            g_ws.styleOverrides.store(0, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&g_ws.snapLock);
            return true;
        }
        // 2. In background mode, prefer an existing active monitor that natively fits `targetW x targetH` (solves `c_run3`).
        uint32_t curPhysW = static_cast<uint32_t>(std::max<LONG>(0, curMonRect.right - curMonRect.left));
        uint32_t curPhysH = static_cast<uint32_t>(std::max<LONG>(0, curMonRect.bottom - curMonRect.top));
        for (const auto& m : mons) {
            if (m.id == curMonId) {
                curPhysW = std::max(curPhysW, m.physicalW);
                curPhysH = std::max(curPhysH, m.physicalH);
                break;
            }
        }
        if (isBackground && (curPhysW < targetW || curPhysH < targetH)) {
            const MonitorInfoEntry* bestSecondary = nullptr;
            for (const auto& m : mons) {
                const uint32_t mw = std::max(static_cast<uint32_t>(std::max<LONG>(0, m.rect.right - m.rect.left)), m.physicalW);
                const uint32_t mh = std::max(static_cast<uint32_t>(std::max<LONG>(0, m.rect.bottom - m.rect.top)), m.physicalH);
                if (m.id != curMonId && mw >= targetW && mh >= targetH) {
                    if (!bestSecondary || (!bestSecondary->hdrActive && m.hdrActive)) {
                        bestSecondary = &m;
                    }
                }
            }
            if (bestSecondary) {
                chosenMonId = bestSecondary->id;
                moveWin     = true;
                moveX       = bestSecondary->rect.left;
                moveY       = bestSecondary->rect.top;
                route       = "secondary_monitor";
            }
        }
    }

    // If only `--monitor` was requested with no `source_size`, preserve current client size.
    uint32_t effW = targetW;
    uint32_t effH = targetH;
    if (effW == 0 || effH == 0) {
        RECT cr{};
        GetClientRect(targetHwnd, &cr);
        effW = (cr.right > cr.left) ? static_cast<uint32_t>(cr.right - cr.left) : liveSwapChainW;
        effH = (cr.bottom > cr.top) ? static_cast<uint32_t>(cr.bottom - cr.top) : liveSwapChainH;
        if (effW < 64u || effH < 64u) {
            outError = "window_client_size_unavailable";
            return false;
        }
    }

    g_ws.sizeOverrides.store(0, std::memory_order_relaxed);
    g_ws.styleOverrides.store(0, std::memory_order_relaxed);

    const uint64_t curGen = g_ws.sessionGen.load(std::memory_order_acquire);
    auto req = std::make_shared<GuiOpRequest>();
    req->op         = deferResize ? GuiOpKind::PrepareRelax : GuiOpKind::ApplyResize;
    req->sessionGen = curGen;
    req->targetW    = effW;
    req->targetH    = effH;
    req->moveWindow = moveWin;
    req->moveX      = moveX;
    req->moveY      = moveY;

    AcquireSRWLockExclusive(&g_ws.snapLock);
    g_ws.hwnd     = targetHwnd;
    g_ws.ownerTid = tid;
    if (!hadPendingRestoreOnSameHwnd) {
        g_ws.persistedRestoreOverride = WindowRestoreOverride{};
    }
    g_ws.lastRestoreUsedUserTakeover = false;
    ReleaseSRWLockExclusive(&g_ws.snapLock);
    bool claimed = false;
    const bool dispatched = DispatchOnWindowThread(targetHwnd, req, &claimed);

    std::string actualMonId;
    bool monVerified = false;
    bool monMatched = true;
    bool monFailClosed = false;
    std::string monErr;
    if (dispatched && req->ok && !deferResize) {
        if (HMONITOR hAct = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST)) {
            MONITORINFOEXW actMi{};
            actMi.cbSize = sizeof(actMi);
            if (GetMonitorInfoW(hAct, &actMi)) {
                const std::string actDev = ToLowerAsciiSess(WideToUtf8Sess(actMi.szDevice));
                for (const auto& m : mons) {
                    if (ToLowerAsciiSess(m.device) == actDev) {
                        actualMonId = m.id;
                        monVerified = true;
                        break;
                    }
                }
            }
        }
        if (explicitMonitor) {
            if (!monVerified) {
                monMatched = false;
                monFailClosed = true;
                monErr = "monitor_readback_unverified: requested " + chosenMonId;
            } else if (ToLowerAsciiSess(actualMonId) != ToLowerAsciiSess(chosenMonId)) {
                monMatched = false;
                const bool fitsRequested = (reqMonW > 0u && reqMonH > 0u && effW <= reqMonW && effH <= reqMonH);
                if (fitsRequested) {
                    monFailClosed = true;
                    monErr = "monitor_target_mismatch: requested " + chosenMonId + ", got " + actualMonId;
                } else {
                    route += "_overlap_degraded";
                    monErr = "monitor_overlap_degraded: requested " + chosenMonId + ", dominant " + actualMonId;
                }
            }
        }
    } else if (deferResize) {
        actualMonId = curMonId;
        monVerified = !curMonId.empty();
    }
    std::string errCopy;
    AcquireSRWLockExclusive(&g_ws.snapLock);
    g_ws.hwnd           = targetHwnd;
    g_ws.ownerTid       = tid;
    g_ws.active         = true;
    g_ws.modified       = hadPendingRestoreOnSameHwnd || g_ws.hasSavedOrig || g_ws.subInstalled;
    if (dispatched) {
        g_ws.usedPopup  = req->usedPopup;
        g_ws.currentDpi.store(req->dpi, std::memory_order_release);
    }
    g_ws.restorePending = g_ws.modified;
    g_ws.pendingResize  = deferResize && dispatched && req->ok;
    g_ws.pendingMoveWin = moveWin;
    g_ws.pendingMoveX   = moveX;
    g_ws.pendingMoveY   = moveY;
    g_ws.route          = route;
    g_ws.explicitMonitor    = explicitMonitor;
    g_ws.requestedMonitorId = explicitMonitor ? chosenMonId : "";
    g_ws.requestedMonW      = reqMonW;
    g_ws.requestedMonH      = reqMonH;
    g_ws.monitorId          = actualMonId;
    g_ws.monitorVerified    = monVerified;
    g_ws.monitorMatched     = monMatched;
    if (!dispatched) {
        g_ws.lastError = "window_gui_dispatch_timeout";
    } else if (!req->ok) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "window_client_clamped: requested %ux%u, got %ux%u",
            effW, effH, req->actualCliW, req->actualCliH);
        g_ws.lastError = buf;
    } else if (!monErr.empty()) {
        g_ws.lastError = monErr;
    } else {
        g_ws.lastError.clear();
    }
    errCopy = g_ws.lastError;
    ReleaseSRWLockExclusive(&g_ws.snapLock);

    if (!dispatched || !req->ok || monFailClosed) {
        outError = std::move(errCopy);
        // Fail closed & immediately roll back any partial window modification (already holding opMu!).
        if (!EndSessionLocked(claimed)) {
            AcquireSRWLockExclusive(&g_ws.snapLock);
            if (g_ws.lastError.empty()) g_ws.lastError = outError;
            ReleaseSRWLockExclusive(&g_ws.snapLock);
        }
        return false;
    }
    return true;
}

bool CaptureWindowSession::HasPendingResize() const {
    AcquireSRWLockShared(&g_ws.snapLock);
    const bool p = g_ws.active && g_ws.pendingResize;
    ReleaseSRWLockShared(&g_ws.snapLock);
    return p;
}

bool CaptureWindowSession::ApplyPendingResize(std::string& outError) {
    outError.clear();
    // Avoid blocking the window owner thread if teardown (`EndSession`) already holds `opMu`
    // while waiting on `SendMessageTimeoutW` back to this thread.
    std::unique_lock opLock(g_ws.opMu, std::try_to_lock);
    if (!opLock.owns_lock()) {
        outError = "window_session_busy";
        return false;
    }

    HWND targetHwnd = nullptr;
    auto req = std::make_shared<GuiOpRequest>();
    {
        AcquireSRWLockShared(&g_ws.snapLock);
        if (!g_ws.active || !g_ws.pendingResize) {
            ReleaseSRWLockShared(&g_ws.snapLock);
            return true;
        }
        targetHwnd      = g_ws.hwnd;
        req->op         = GuiOpKind::ApplyResize;
        req->sessionGen = g_ws.sessionGen.load(std::memory_order_acquire);
        req->targetW    = g_ws.targetW.load(std::memory_order_acquire);
        req->targetH    = g_ws.targetH.load(std::memory_order_acquire);
        req->moveWindow = g_ws.pendingMoveWin;
        req->moveX      = g_ws.pendingMoveX;
        req->moveY      = g_ws.pendingMoveY;
        ReleaseSRWLockShared(&g_ws.snapLock);
    }

    bool claimed = false;
    const bool dispatched = DispatchOnWindowThread(targetHwnd, req, &claimed);

    std::string actualMonIdAfter;
    bool monVerifiedAfter = false;
    bool monMatchedAfter = true;
    bool monFailClosedAfter = false;
    std::string monErrAfter;
    bool expMon = false;
    std::string expMonId;
    uint32_t expMonW = 0, expMonH = 0;
    {
        AcquireSRWLockShared(&g_ws.snapLock);
        expMon   = g_ws.explicitMonitor;
        expMonId = g_ws.requestedMonitorId;
        expMonW  = g_ws.requestedMonW;
        expMonH  = g_ws.requestedMonH;
        ReleaseSRWLockShared(&g_ws.snapLock);
    }
    if (dispatched && req->ok && targetHwnd && IsWindow(targetHwnd)) {
        if (HMONITOR hAct = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST)) {
            MONITORINFOEXW actMi{};
            actMi.cbSize = sizeof(actMi);
            if (GetMonitorInfoW(hAct, &actMi)) {
                const std::string actDev = ToLowerAsciiSess(WideToUtf8Sess(actMi.szDevice));
                for (const auto& m : EnumerateMonitors()) {
                    if (ToLowerAsciiSess(m.device) == actDev) {
                        actualMonIdAfter = m.id;
                        monVerifiedAfter = true;
                        break;
                    }
                }
            }
        }
        if (expMon) {
            if (!monVerifiedAfter) {
                monMatchedAfter = false;
                monFailClosedAfter = true;
                monErrAfter = "monitor_readback_unverified: requested " + expMonId;
            } else if (ToLowerAsciiSess(actualMonIdAfter) != ToLowerAsciiSess(expMonId)) {
                monMatchedAfter = false;
                const bool fitsRequested = (expMonW > 0u && expMonH > 0u && req->targetW <= expMonW && req->targetH <= expMonH);
                if (fitsRequested) {
                    monFailClosedAfter = true;
                    monErrAfter = "monitor_target_mismatch: requested " + expMonId + ", got " + actualMonIdAfter;
                } else {
                    monErrAfter = "monitor_overlap_degraded: requested " + expMonId + ", dominant " + actualMonIdAfter;
                }
            }
        }
    }
    std::string errCopy;
    AcquireSRWLockExclusive(&g_ws.snapLock);
    g_ws.pendingResize  = false;
    g_ws.modified       = g_ws.modified || g_ws.hasSavedOrig || g_ws.subInstalled;
    if (dispatched) {
        g_ws.usedPopup  = req->usedPopup;
        g_ws.currentDpi.store(req->dpi, std::memory_order_release);
        g_ws.monitorId       = actualMonIdAfter;
        g_ws.monitorVerified = monVerifiedAfter;
        g_ws.monitorMatched  = monMatchedAfter;
        if (!monMatchedAfter && !monFailClosedAfter && g_ws.route.find("_overlap_degraded") == std::string::npos) {
            g_ws.route += "_overlap_degraded";
        }
    }
    g_ws.restorePending = g_ws.modified;
    if (!dispatched) {
        g_ws.lastError = "window_gui_dispatch_timeout";
    } else if (!req->ok) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "window_client_clamped: requested %ux%u, got %ux%u",
            req->targetW, req->targetH, req->actualCliW, req->actualCliH);
        g_ws.lastError = buf;
    } else if (!monErrAfter.empty()) {
        g_ws.lastError = monErrAfter;
    } else {
        g_ws.lastError.clear();
    }
    errCopy = g_ws.lastError;
    ReleaseSRWLockExclusive(&g_ws.snapLock);

    if (!dispatched || !req->ok || monFailClosedAfter) {
        outError = std::move(errCopy);
        EndSessionLocked(claimed);
        return false;
    }
    return true;
}

void CaptureWindowSession::DisarmSizeLock() {
    g_ws.lockSize.store(false, std::memory_order_release);
}

bool CaptureWindowSession::EndSession(const WindowRestoreOverride* overrideRestore) {
    std::lock_guard opLock(g_ws.opMu);
    return EndSessionLocked(false, overrideRestore);
}

bool CaptureWindowSession::IsWindowOwnerCurrentThread() const {
    AcquireSRWLockShared(&g_ws.snapLock);
    const DWORD tid = g_ws.ownerTid;
    const HWND hwnd = g_ws.hwnd;
    ReleaseSRWLockShared(&g_ws.snapLock);
    if (tid != 0) return tid == GetCurrentThreadId();
    if (hwnd && IsWindow(hwnd)) {
        DWORD pid = 0;
        const DWORD liveTid = GetWindowThreadProcessId(hwnd, &pid);
        return pid == GetCurrentProcessId() && liveTid == GetCurrentThreadId();
    }
    return false;
}

HWND CaptureWindowSession::GetTrackedHwnd() const {
    AcquireSRWLockShared(&g_ws.snapLock);
    const HWND h = g_ws.hwnd;
    ReleaseSRWLockShared(&g_ws.snapLock);
    return h;
}

void CaptureWindowSession::SetDeferCrossThreadEndSession(bool defer) {
    g_ws.deferCrossThreadEnd.store(defer, std::memory_order_release);
}

bool CaptureWindowSession::HasActiveModification() const {
    AcquireSRWLockShared(&g_ws.snapLock);
    const bool m = g_ws.modified || g_ws.restorePending;
    ReleaseSRWLockShared(&g_ws.snapLock);
    return m;
}

WindowSessionSnapshot CaptureWindowSession::GetSnapshot() const {
    WindowSessionSnapshot snap{};
    AcquireSRWLockShared(&g_ws.snapLock);
    snap.active            = g_ws.active;
    snap.modified          = g_ws.modified;
    snap.lockArmed         = g_ws.lockSize.load(std::memory_order_acquire);
    snap.restorePending    = g_ws.restorePending;
    snap.usedPopupFallback = g_ws.usedPopup;
    snap.targetW           = g_ws.targetW.load(std::memory_order_acquire);
    snap.targetH           = g_ws.targetH.load(std::memory_order_acquire);
    snap.dpi               = g_ws.currentDpi.load(std::memory_order_acquire);
    snap.route              = g_ws.route;
    snap.requestedMonitorId = g_ws.requestedMonitorId;
    snap.monitorId          = g_ws.monitorId;
    snap.monitorVerified    = g_ws.monitorVerified;
    snap.monitorMatched     = g_ws.monitorMatched;
    snap.usedUserTakeover   = g_ws.persistedRestoreOverride.preserveUserGeometry || g_ws.lastRestoreUsedUserTakeover;
    snap.sizeOverrides     = g_ws.sizeOverrides.load(std::memory_order_relaxed);
    snap.styleOverrides    = g_ws.styleOverrides.load(std::memory_order_relaxed);
    snap.lastError         = g_ws.lastError;
    HWND hwnd              = g_ws.hwnd;
    ReleaseSRWLockShared(&g_ws.snapLock);

    if (hwnd && IsWindow(hwnd)) {
        RECT cr{};
        if (GetClientRect(hwnd, &cr)) {
            snap.clientW = (cr.right > cr.left) ? static_cast<uint32_t>(cr.right - cr.left) : 0u;
            snap.clientH = (cr.bottom > cr.top) ? static_cast<uint32_t>(cr.bottom - cr.top) : 0u;
        }
    }
    return snap;
}

} // namespace uecap

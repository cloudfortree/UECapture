#include "window_guard.h"
#include "background_input_guard.h"
#include "minhook_lite.h"
#include <dwmapi.h>
#include <shobjidl.h>
#include <algorithm>

#include <cstring>
#include <cwchar>
#include <vector>

namespace uecap {

namespace {

std::string WideToUtf8Win(const wchar_t* wstr) {
    if (!wstr || !*wstr) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

struct EnumWinCtx {
    DWORD targetPid = 0;
    HWND  bestHwnd  = nullptr;
    int   bestScore = -1;
};

HWND PrecedingWindowGroup(HWND hwnd) {
    // Owned popups (including Win32's IME window) travel with their owner.
    // The first independent predecessor is a stable insertion point for that group.
    for (HWND prev = GetWindow(hwnd, GW_HWNDPREV); prev; prev = GetWindow(prev, GW_HWNDPREV)) {
        HWND owner = GetWindow(prev, GW_OWNER);
        while (owner && owner != hwnd) owner = GetWindow(owner, GW_OWNER);
        if (!owner) return prev;
    }
    return nullptr;
}

// Some loaders are themselves named dwmapi.dll. Resolve the system copy once,
// outside the control lock and outside any WinEvent / CBT callback.
struct DwmApi {
    decltype(&DwmGetWindowAttribute) get = nullptr;
    decltype(&DwmSetWindowAttribute) set = nullptr;
};
const DwmApi& Dwm() {
    static const DwmApi api = [] {
        DwmApi resolved;
        if (HMODULE dwm = hook::LoadSystem32Module(L"dwmapi.dll")) {
            resolved.get = reinterpret_cast<decltype(resolved.get)>(GetProcAddress(dwm, "DwmGetWindowAttribute"));
            resolved.set = reinterpret_cast<decltype(resolved.set)>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
        }
        return resolved;
    }();
    return api;
}

DWORD CloakFlags(HWND hwnd) {
    DWORD flags = 0;
    if (!Dwm().get || FAILED(Dwm().get(hwnd, DWMWA_CLOAKED, &flags, sizeof(flags))))
        return 0;
    return flags;
}

bool IsWindowCloaked(HWND hwnd) {
    return CloakFlags(hwnd) != 0;
}

bool IsIgnoredSystemOrAuxClass(const wchar_t* cls) {
    return std::wcscmp(cls, L"Progman") == 0 ||
           std::wcscmp(cls, L"WorkerW") == 0 ||
           std::wcscmp(cls, L"Shell_TrayWnd") == 0 ||
           std::wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           std::wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
           std::wcscmp(cls, L"Button") == 0 ||
           std::wcscmp(cls, L"IME") == 0 ||
           std::wcscmp(cls, L"MSCTFIME UI") == 0 ||
           std::wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
           std::wcscmp(cls, L"UECapDummyWndCls") == 0;
}

bool IsNormalExternalWindow(HWND w, DWORD selfPid) {
    if (!w || !IsWindow(w) || !IsWindowVisible(w) || IsIconic(w)) return false;
    if (GetWindow(w, GW_OWNER) != nullptr) return false;
    DWORD wpid = 0;
    GetWindowThreadProcessId(w, &wpid);
    if (wpid == 0 || wpid == selfPid) return false;
    const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0 || (ex & WS_EX_NOACTIVATE) != 0) return false;
    wchar_t cls[128]{};
    if (GetClassNameW(w, cls, 127) <= 0 || IsIgnoredSystemOrAuxClass(cls)) return false;
    RECT rc{};
    if (!GetWindowRect(w, &rc) || (rc.right - rc.left) < 32 || (rc.bottom - rc.top) < 32) return false;
    if (MonitorFromRect(&rc, MONITOR_DEFAULTTONULL) == nullptr) return false;
    if ((ex & WS_EX_LAYERED) != 0) {
        BYTE alpha = 255;
        DWORD lwaFlags = 0;
        if (GetLayeredWindowAttributes(w, nullptr, &alpha, &lwaFlags) && (lwaFlags & LWA_ALPHA) != 0 && alpha == 0) {
            return false;
        }
    }
    if (IsWindowCloaked(w)) return false;
    return true;
}

struct FindExternalCtx {
    DWORD selfPid = 0;
    HWND  found   = nullptr;
};

BOOL CALLBACK FindFirstExternalProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<FindExternalCtx*>(lParam);
    if (IsNormalExternalWindow(hwnd, ctx->selfPid)) {
        ctx->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

HWND FindFirstNormalExternalWindow(DWORD selfPid) {
    FindExternalCtx ctx{};
    ctx.selfPid = selfPid;
    EnumWindows(FindFirstExternalProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

// One capture manager per process. The WinEvent callback runs on the creating
// GUI thread. It never takes capture/session locks or sends window messages.
// A property follows the lifetime of the actual window, including HWND reuse.
constexpr wchar_t kMaskProp[] = L"UECapture.BackgroundMask";
constexpr wchar_t kTabStyle[] = L"UECapture.TaskbarStyle";
constexpr wchar_t kTabRemoved[] = L"UECapture.TaskbarRemoved";
constexpr LONG kTabBits = WS_EX_NOACTIVATE | WS_EX_APPWINDOW;
enum MaskKind : LONG_PTR { ExistingCloak = 1, OurCloak, HiddenConsole };
struct ActivationHook {
    DWORD tid;
    HHOOK hook;
};
struct MaskState {
    SRWLOCK lock = SRWLOCK_INIT;
    HWND main = nullptr;
    bool siblings = false;
    std::vector<ActivationHook> hooks;
};
MaskState g_mask;

// A CBT veto alone can arrive after Windows has already deactivated the
// foreground application. Suppress explicit activation at the caller during
// a background launch. These entry points are local to this process.
std::atomic<bool> g_bootBackground{false};
bool IsBootWindow(HWND hwnd) {
    if (!hwnd || !g_bootBackground.load(std::memory_order_acquire)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    return pid == GetCurrentProcessId() && !(GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD);
}

struct BootHook {
    hook::DetourSlot slot;
    std::atomic<void*> original{nullptr};
    template<typename Fn>
    void Install(Fn target, Fn replacement) {
        hook::InstallDetour(reinterpret_cast<void*>(target), reinterpret_cast<void*>(replacement), slot, &original);
    }
    void Remove() {
        if (slot.installed.load()) hook::RemoveDetour(slot);
    }
};
BootHook g_foreground, g_raise, g_show, g_position, g_style, g_stylePtr;

// Prevent shell registration *before* the first show. NOACTIVATE retains
// caption metrics, unlike changing a game window into a tool window.
bool WantsTab(HWND hwnd, LONG ex) {
    if (ex & WS_EX_APPWINDOW) return true;
    return !(ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) && !GetWindow(hwnd, GW_OWNER);
}

LONG Tabless(LONG ex) {
    return (ex & ~WS_EX_APPWINDOW) | WS_EX_NOACTIVATE;
}

void PrepareFirstShow(HWND hwnd) {
    if (!IsBootWindow(hwnd) || GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId() ||
        !GetPropW(hwnd, kMaskProp)) return;
    const LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if (!WantsTab(hwnd, ex)) return;
    // A nonzero sentinel also represents the ordinary unowned ex-style 0.
    if (!GetPropW(hwnd, kTabStyle) &&
        !SetPropW(hwnd, kTabStyle, reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(ex & kTabBits) | 1))) return;
    SetWindowLongW(hwnd, GWL_EXSTYLE, Tabless(ex));
}

template<typename T>
T FilterExStyle(HWND hwnd, int index, T value) {
    if (index != GWL_EXSTYLE || !IsBootWindow(hwnd) || !GetPropW(hwnd, kTabStyle)) return value;
    // UE can replace the entire extended style on a borderless/HDR switch.
    // Keep every unrelated bit, including the game's new window edges.
    return static_cast<T>(Tabless(static_cast<LONG>(value)));
}

LONG WINAPI BackgroundStyle(HWND hwnd, int index, LONG value) {
    return reinterpret_cast<decltype(&SetWindowLongW)>(g_style.original.load())(
        hwnd, index, FilterExStyle(hwnd, index, value));
}

LONG_PTR WINAPI BackgroundStylePtr(HWND hwnd, int index, LONG_PTR value) {
    return reinterpret_cast<decltype(&SetWindowLongPtrW)>(g_stylePtr.original.load())(
        hwnd, index, FilterExStyle(hwnd, index, value));
}

BOOL WINAPI BackgroundForeground(HWND hwnd) {
    if (IsBootWindow(hwnd)) return FALSE;
    return reinterpret_cast<decltype(&SetForegroundWindow)>(g_foreground.original.load())(hwnd);
}

BOOL WINAPI BackgroundRaise(HWND hwnd) {
    if (IsBootWindow(hwnd)) return FALSE;
    return reinterpret_cast<decltype(&BringWindowToTop)>(g_raise.original.load())(hwnd);
}

BOOL WINAPI BackgroundShow(HWND hwnd, int cmd) {
    if (IsBootWindow(hwnd)) {
        if (GetConsoleWindow() == hwnd && cmd != SW_HIDE) {
            // Keep an explicitly opened private console hidden until restore.
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == GetCurrentProcessId() && !IsWindowVisible(hwnd) &&
                SetPropW(hwnd, kMaskProp, reinterpret_cast<HANDLE>(HiddenConsole))) return FALSE;
        }
        if (cmd != SW_HIDE) PrepareFirstShow(hwnd);
        if (cmd == SW_SHOW || cmd == SW_NORMAL || cmd == SW_RESTORE ||
            cmd == SW_SHOWMAXIMIZED || cmd == SW_SHOWDEFAULT)
        {
            cmd = SW_SHOWNOACTIVATE;
        }
        if (cmd == SW_MINIMIZE || cmd == SW_SHOWMINIMIZED) cmd = SW_SHOWMINNOACTIVE;
    }
    return reinterpret_cast<decltype(&ShowWindow)>(g_show.original.load())(hwnd, cmd);
}

BOOL WINAPI BackgroundWindowPos(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags) {
    if (flags & SWP_SHOWWINDOW) PrepareFirstShow(hwnd);
    if (IsBootWindow(hwnd)) flags |= SWP_NOACTIVATE;
    return reinterpret_cast<decltype(&SetWindowPos)>(g_position.original.load())(hwnd, after, x, y, cx, cy, flags);
}

void GuardBootActivation() {
    if (!hook::PinModuleForProcessLifetime(reinterpret_cast<void*>(&BackgroundForeground))) return;
    g_bootBackground.store(true, std::memory_order_release);
    BackgroundInputGuard::Instance().SetActive(true);
    g_style.Install(&SetWindowLongW, &BackgroundStyle);
    g_stylePtr.Install(&SetWindowLongPtrW, &BackgroundStylePtr);
    g_foreground.Install(&SetForegroundWindow, &BackgroundForeground);
    g_raise.Install(&BringWindowToTop, &BackgroundRaise);
    g_show.Install(&ShowWindow, &BackgroundShow);
    g_position.Install(&SetWindowPos, &BackgroundWindowPos);
}

LRESULT CALLBACK RejectActivation(int code, WPARAM wp, LPARAM lp) {
    if ((code == HCBT_ACTIVATE || code == HCBT_SETFOCUS) &&
        (IsBootWindow(reinterpret_cast<HWND>(wp)) || GetPropW(reinterpret_cast<HWND>(wp), kMaskProp))) return 1;
    return CallNextHookEx(nullptr, code, wp, lp);
}

bool SetCloak(HWND hwnd, BOOL value) {
    return Dwm().set && SUCCEEDED(Dwm().set(hwnd, DWMWA_CLOAK, &value, sizeof(value)));
}

bool MaskWindowLocked(HWND hwnd) {
    if (!hwnd || (hwnd != g_mask.main && !g_mask.siblings)) return false;
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (!tid || pid != GetCurrentProcessId() || GetAncestor(hwnd, GA_ROOT) != hwnd) return false;
    wchar_t cls[128]{};
    if (!GetClassNameW(hwnd, cls, _countof(cls)) || IsIgnoredSystemOrAuxClass(cls) ||
        wcscmp(cls, L"PseudoConsoleWindow") == 0) return false;
    const bool console = wcscmp(cls, L"ConsoleWindowClass") == 0;
    if (console && GetConsoleWindow() != hwnd) return false;
    // CREATE precedes WS_VISIBLE. Even a temporary, immediately hidden
    // top-level window can take foreground during engine initialization.
    if (console && !IsWindowVisible(hwnd)) return false;
    if (!console && std::none_of(g_mask.hooks.begin(), g_mask.hooks.end(),
                                [tid](const auto& h){ return h.tid == tid; })) {
        if (auto hook = SetWindowsHookExW(WH_CBT, RejectActivation, nullptr, tid))
            g_mask.hooks.push_back({tid, hook});
    }

    auto kind = reinterpret_cast<LONG_PTR>(GetPropW(hwnd, kMaskProp));
    if (kind == HiddenConsole) {
        if (IsWindowVisible(hwnd)) ShowWindowAsync(hwnd, SW_HIDE);
        return true;
    }
    const bool appCloaked = (CloakFlags(hwnd) & DWM_CLOAKED_APP) != 0;
    if (!kind) {
        kind = appCloaked ? ExistingCloak : OurCloak;
        if (!SetPropW(hwnd, kMaskProp, reinterpret_cast<HANDLE>(kind))) return false;
    }
    if (!appCloaked && !SetCloak(hwnd, TRUE)) {
        RemovePropW(hwnd, kMaskProp);
        // Console windows may be managed by a different GUI process.
        if (!console || !IsWindowVisible(hwnd) ||
            !SetPropW(hwnd, kMaskProp, reinterpret_cast<HANDLE>(HiddenConsole))) return false;
        if (ShowWindowAsync(hwnd, SW_HIDE)) return true;
        RemovePropW(hwnd, kMaskProp);
        return false;
    }
    return true;
}

void CALLBACK OnWindowEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG obj, LONG child, DWORD, DWORD) {
    if (!hwnd || obj != OBJID_WINDOW || child != CHILDID_SELF || event == EVENT_OBJECT_DESTROY) return;
    AcquireSRWLockExclusive(&g_mask.lock);
    const bool masked = MaskWindowLocked(hwnd);
    ReleaseSRWLockExclusive(&g_mask.lock);
    // Changing style can synchronously re-enter the window procedure.
    if (masked && event == EVENT_OBJECT_CREATE) PrepareFirstShow(hwnd);
}

BOOL CALLBACK MaskSibling(HWND hwnd, LPARAM includeHidden) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && (includeHidden || IsWindowVisible(hwnd)) && !IsIconic(hwnd)) {
        AcquireSRWLockExclusive(&g_mask.lock);
        MaskWindowLocked(hwnd);
        ReleaseSRWLockExclusive(&g_mask.lock);
    }
    return TRUE;
}

bool ArmMask(HWND main, bool siblings, bool includeHidden = false) {
    AcquireSRWLockExclusive(&g_mask.lock);
    g_mask.main = main;
    g_mask.siblings |= siblings;
    bool ok = !main || MaskWindowLocked(main);
    const bool scan = g_mask.siblings;
    ReleaseSRWLockExclusive(&g_mask.lock);
    if (scan) EnumWindows(MaskSibling, includeHidden);
    return ok;
}

// For an already visible window (attach) a style change alone cannot
// retract an existing button. Defer this work to maintenance or explicit
// restore. Do not initialize COM from WinEvent or CBT callbacks.
bool ChangeTaskbarButton(HWND hwnd, bool add) {
    if (!FindWindowW(L"Shell_TrayWnd", nullptr)) return true;
    static HMODULE ole = hook::LoadSystem32Module(L"ole32.dll");
    if (!ole) return false;
    static auto init = reinterpret_cast<decltype(&CoInitializeEx)>(GetProcAddress(ole, "CoInitializeEx"));
    static auto create = reinterpret_cast<decltype(&CoCreateInstance)>(GetProcAddress(ole, "CoCreateInstance"));
    static auto uninit = reinterpret_cast<decltype(&CoUninitialize)>(GetProcAddress(ole, "CoUninitialize"));
    if (!init || !create || !uninit) return false;
    const auto hr = init(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return false;
    ITaskbarList* list = nullptr;
    bool ok = false;
    if (SUCCEEDED(create(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&list)))) {
        if (SUCCEEDED(list->HrInit())) ok = SUCCEEDED(add ? list->AddTab(hwnd) : list->DeleteTab(hwnd));
        list->Release();
    }
    if (SUCCEEDED(hr)) uninit();
    return ok;
}

BOOL CALLBACK RemoveExistingTab(HWND hwnd, LPARAM) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd) && GetPropW(hwnd, kMaskProp) &&
        !GetPropW(hwnd, kTabRemoved) && WantsTab(hwnd, GetWindowLongW(hwnd, GWL_EXSTYLE)) &&
        SetPropW(hwnd, kTabRemoved, reinterpret_cast<HANDLE>(1))) {
        if (!ChangeTaskbarButton(hwnd, false)) RemovePropW(hwnd, kTabRemoved);
    }
    return TRUE;
}

// SetWindowLong sends WM_STYLECHANGING synchronously. Restore on the owner
// thread with a bounded wait, so a stopped GUI cannot hang the pipe or worker.
LRESULT CALLBACK RestoreStyleOnOwner(int code, WPARAM wp, LPARAM lp) {
    if (code >= 0) {
        const auto* msg = reinterpret_cast<const CWPSTRUCT*>(lp);
        if (msg->message == WM_NULL && msg->wParam == reinterpret_cast<WPARAM>(&RestoreStyleOnOwner)) {
            const auto saved = reinterpret_cast<LONG_PTR>(GetPropW(msg->hwnd, kTabStyle));
            if (saved && !g_bootBackground.load(std::memory_order_acquire)) {
                const LONG ex = GetWindowLongW(msg->hwnd, GWL_EXSTYLE);
                SetWindowLongW(msg->hwnd, GWL_EXSTYLE, (ex & ~kTabBits) | (static_cast<LONG>(saved) & kTabBits));
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

bool RestoreTab(HWND hwnd) {
    const auto saved = reinterpret_cast<LONG_PTR>(GetPropW(hwnd, kTabStyle));
    if (!saved && !GetPropW(hwnd, kTabRemoved)) return true;
    LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if (saved) {
        const DWORD tid = GetWindowThreadProcessId(hwnd, nullptr);
        if (!tid) return false;
        HHOOK h = SetWindowsHookExW(WH_CALLWNDPROC, RestoreStyleOnOwner, nullptr, tid);
        if (!h) return false;
        SendMessageTimeoutW(hwnd, WM_NULL, reinterpret_cast<WPARAM>(&RestoreStyleOnOwner), 0,
                            SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, nullptr);
        UnhookWindowsHookEx(h);
        ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
        if ((ex & kTabBits) != (static_cast<LONG>(saved) & kTabBits)) return false;
    }
    if (IsWindowVisible(hwnd) && WantsTab(hwnd, ex) && !ChangeTaskbarButton(hwnd, true)) return false;
    RemovePropW(hwnd, kTabStyle);
    RemovePropW(hwnd, kTabRemoved);
    return true;
}

struct UnmaskCtx {
    bool ok         = true;
    bool lowerFirst = false;
};

BOOL CALLBACK UnmaskWindow(HWND hwnd, LPARAM result) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    const auto kind = reinterpret_cast<LONG_PTR>(GetPropW(hwnd, kMaskProp));
    if (!kind) return TRUE;
    auto* ctx = reinterpret_cast<UnmaskCtx*>(result);
    if (ctx->lowerFirst) {
        constexpr UINT kAsyncFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
        if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
            SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, kAsyncFlags);
        }
        SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, kAsyncFlags);
    }
    if (!RestoreTab(hwnd) || (kind == OurCloak && !SetCloak(hwnd, FALSE)) ||
        (kind == HiddenConsole && !ShowWindowAsync(hwnd, SW_SHOWNOACTIVATE))) {
        if (IsWindow(hwnd)) ctx->ok = false;
    } else {
        RemovePropW(hwnd, kMaskProp);
    }
    return TRUE;
}

bool DisarmMask(bool lowerMaskedBeforeUnmask = false) {
    BackgroundInputGuard::Instance().SetActive(false);
    if (g_bootBackground.exchange(false)) {
        g_stylePtr.Remove();
        g_style.Remove();
        g_position.Remove();
        g_show.Remove();
        g_raise.Remove();
        g_foreground.Remove();
    }
    AcquireSRWLockExclusive(&g_mask.lock);
    g_mask.main = nullptr;
    g_mask.siblings = false;
    for (const auto& h : g_mask.hooks) UnhookWindowsHookEx(h.hook);
    g_mask.hooks.clear();
    ReleaseSRWLockExclusive(&g_mask.lock);
    UnmaskCtx ctx{};
    ctx.lowerFirst = lowerMaskedBeforeUnmask;
    EnumWindows(UnmaskWindow, reinterpret_cast<LPARAM>(&ctx));
    return ctx.ok;
}

bool NeedsBottomReassert(HWND target, DWORD selfPid, HWND fgHwnd) {
    if (!target || !IsWindow(target) || !IsWindowVisible(target) || IsIconic(target)) return false;
    if (target == fgHwnd) return true;
    if ((GetWindowLongPtrW(target, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) return true;

    if (fgHwnd && fgHwnd != target && !IsWindowCloaked(target) &&
        IsWindow(fgHwnd) && IsWindowVisible(fgHwnd) && !IsIconic(fgHwnd)) {
        DWORD fgPid = 0;
        GetWindowThreadProcessId(fgHwnd, &fgPid);
        if (fgPid != 0 && fgPid != selfPid) {
            HWND prev = fgHwnd;
            for (int step = 0; step < 256; ++step) {
                prev = GetWindow(prev, GW_HWNDPREV);
                if (!prev) break;
                if (prev == target) return true;
            }
        }
    }

    HWND next = target;
    for (int step = 0; step < 256; ++step) {
        next = GetWindow(next, GW_HWNDNEXT);
        if (!next) break;
        if (IsNormalExternalWindow(next, selfPid)) return true;
    }
    return false;
}

bool PushWindowToBottomAsync(HWND target) {
    if (!target || !IsWindow(target) || !IsWindowVisible(target) || IsIconic(target)) return false;
    constexpr UINT kAsyncFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
    if ((GetWindowLongPtrW(target, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
        SetWindowPos(target, HWND_NOTOPMOST, 0, 0, 0, 0, kAsyncFlags);
    }
    return SetWindowPos(target, HWND_BOTTOM, 0, 0, 0, 0, kAsyncFlags) != FALSE;
}

BOOL CALLBACK EnumGameWinProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumWinCtx*>(lParam);
    DWORD winPid = 0;
    GetWindowThreadProcessId(hwnd, &winPid);
    if (winPid != ctx->targetPid) return TRUE;

    wchar_t cls[128]{};
    GetClassNameW(hwnd, cls, 127);

    // Exclude console, IME, DDE, and internal dummy probe windows
    if (std::wcscmp(cls, L"ConsoleWindowClass") == 0 ||
        std::wcscmp(cls, L"PseudoConsoleWindow") == 0 ||
        std::wcscmp(cls, L"IME") == 0 ||
        std::wcscmp(cls, L"MSCTFIME UI") == 0 ||
        std::wcscmp(cls, L"UECapDummyWndCls") == 0) {
        return TRUE;
    }

    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;

    int score = 0;
    if (std::wcscmp(cls, L"UnrealWindow") == 0) {
        score += 1000000;
    } else if (std::wcsstr(cls, L"Unreal") != nullptr || std::wcsstr(cls, L"SDL_app") != nullptr) {
        score += 500000;
    }
    if (GetWindow(hwnd, GW_OWNER) == nullptr) {
        score += 10000;
    }
    if (IsWindowVisible(hwnd)) {
        score += 2000;
    }
    if (w >= 64 && h >= 64) {
        score += (w * h) / 1000;
    }

    if (score > ctx->bestScore) {
        ctx->bestScore = score;
        ctx->bestHwnd  = hwnd;
    }
    return TRUE;
}

WindowStatus PopulateWindowStatus(HWND hwnd, const std::string& appliedMode, bool stickyBottom) {
    WindowStatus st{};
    st.appliedMode  = appliedMode;
    st.stickyBottom = stickyBottom;
    if (!hwnd || !IsWindow(hwnd)) return st;

    st.found      = true;
    st.cloaked    = (CloakFlags(hwnd) & DWM_CLOAKED_APP) != 0;
    st.hwnd       = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    st.visible    = (IsWindowVisible(hwnd) != FALSE);
    st.iconic     = (IsIconic(hwnd) != FALSE);
    st.foreground = (GetForegroundWindow() == hwnd);

    RECT rc{};
    if (GetClientRect(hwnd, &rc)) {
        st.width  = rc.right - rc.left;
        st.height = rc.bottom - rc.top;
    }

    wchar_t cls[128]{};
    GetClassNameW(hwnd, cls, 127);
    st.className = WideToUtf8Win(cls);

    wchar_t title[256]{};
    // GetWindowTextW sends WM_GETTEXT synchronously for in-process windows. The
    // window owner can itself be the RPC client waiting for this status reply.
    using CachedCaption = int (WINAPI*)(HWND, LPWSTR, int);
    static const auto cachedCaption = reinterpret_cast<CachedCaption>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "InternalGetWindowText"));
    if (cachedCaption && cachedCaption(hwnd, title, _countof(title)) > 0)
        st.title = WideToUtf8Win(title);
    return st;
}

} // namespace

HWND WindowGuard::ResolveTargetWindow(HWND preferredHwnd, uint32_t pid) const {
    const DWORD targetPid = (pid == 0) ? GetCurrentProcessId() : pid;
    if (preferredHwnd && IsWindow(preferredHwnd)) {
        DWORD wpid = 0;
        GetWindowThreadProcessId(preferredHwnd, &wpid);
        if (wpid == targetPid) {
            HWND root = GetAncestor(preferredHwnd, GA_ROOT);
            return (root && IsWindow(root)) ? root : preferredHwnd;
        }
    }
    EnumWinCtx ctx{};
    ctx.targetPid = targetPid;
    EnumWindows(EnumGameWinProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.bestHwnd;
}

namespace {
bool BackgroundRequested() {
    wchar_t value[4]{};
    return GetEnvironmentVariableW(L"UECAP_BACKGROUND", value, _countof(value)) == 1 && value[0] == L'1';
}

bool UnfocusedGuardRequested() {
    wchar_t value[4]{};
    return GetEnvironmentVariableW(L"UECAP_UNFOCUSED_GUARD", value, _countof(value)) == 1 && value[0] == L'1';
}

HWINEVENTHOOK WatchProcessWindows() {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&OnWindowEvent), &mod)) return nullptr;
    return SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW, mod, OnWindowEvent,
                           GetCurrentProcessId(), 0, WINEVENT_INCONTEXT);
}
} // namespace

// The host can show its GUI while start_mod is still verifying the host ABI.
// Cover that interval without doing any work in DllMain.
LaunchWindowScope::LaunchWindowScope() {
    if (BackgroundRequested()) {
        Dwm();
        m_watch = WatchProcessWindows();
        ArmMask(nullptr, true, true);
        GuardBootActivation();
        m_pending = true;
    }
    if (UnfocusedGuardRequested()) {
        BackgroundInputGuard::Instance().SetUnfocusedGuard(true);
        m_pendingUnfocused = true;
    }
}

LaunchWindowScope::~LaunchWindowScope() {
    if (m_watch) UnhookWinEvent(m_watch);
    if (m_pending && BackgroundRequested()) DisarmMask(); // rejected before Initialize
    if (m_pendingUnfocused && UnfocusedGuardRequested()) {
        BackgroundInputGuard::Instance().SetUnfocusedGuard(false); // rejected before Initialize
    }
}

void WindowGuard::Initialize() {
    Dwm();
    if (BackgroundRequested()) {
        // Direct initialization by a custom loader has no UE4SS start_mod scope.
        if (!g_bootBackground.load(std::memory_order_acquire)) GuardBootActivation();
        SetEnvironmentVariableW(L"UECAP_BACKGROUND", nullptr);
        m_launchedInBackground = true;
        m_stickyIncludeSiblings = true;
        m_stickyBottomActive.store(true, std::memory_order_release);
        BackgroundInputGuard::Instance().SetActive(true);
        ArmMask(nullptr, true, true);
    }
    if (UnfocusedGuardRequested()) {
        SetEnvironmentVariableW(L"UECAP_UNFOCUSED_GUARD", nullptr);
        BackgroundInputGuard::Instance().SetUnfocusedGuard(true);
    }
}

void WindowGuard::UpdateEventHookOnWorker(bool shutdown) {
    // Installation and removal must happen on the same thread.
    if (shutdown || !IsStickyBottomActive()) {
        if (m_windowEvents) UnhookWinEvent(m_windowEvents);
        m_windowEvents = nullptr;
    } else if (!m_windowEvents) {
        m_windowEvents = WatchProcessWindows();
    }
}

bool WindowGuard::DisarmStickyBottom() {
    std::lock_guard guard(m_operations);
    return DisarmLocked();
}

bool WindowGuard::DisarmLocked(bool lowerMaskedBeforeUnmask) {
    const bool lower = lowerMaskedBeforeUnmask || m_launchedInBackground;
    m_launchedInBackground  = false;
    m_stickyBottomActive.store(false, std::memory_order_release);
    m_stickyPreferredHwnd   = nullptr;
    m_stickyRestoreFgHwnd   = nullptr;
    m_stickyIncludeSiblings = false;
    m_stickyLastCheckMs     = 0;
    return DisarmMask(lower);
}

WindowStatus WindowGuard::Query(HWND preferredSwapChainHwnd, uint32_t pid) const {
    HWND hwnd = ResolveTargetWindow(preferredSwapChainHwnd, pid);
    return PopulateWindowStatus(hwnd, "query", IsStickyBottomActive());
}

WindowStatus WindowGuard::ApplyMode(
    const std::string& mode,
    HWND preferredSwapChainHwnd,
    bool forceEvenIfForeground,
    bool enableStickyBottom,
    HWND restoreForegroundHwnd,
    bool includeSiblingWindows,
    bool disarmStickyOnKeep)
{
    std::lock_guard guard(m_operations);
    const std::string effMode = mode.empty() ? "keep" : mode;
    const bool kept = effMode != "keep" || !disarmStickyOnKeep || DisarmLocked();
    HWND hwnd = ResolveTargetWindow(preferredSwapChainHwnd, GetCurrentProcessId());
    if (effMode != "restore" && (!hwnd || !IsWindow(hwnd) || effMode == "keep" || effMode == "query")) {
        auto st = PopulateWindowStatus(hwnd, effMode, IsStickyBottomActive());
        st.actionOk = kept;
        return st;
    }

    if (effMode == "restore") {
        // Disarm sticky-bottom BEFORE restoring z-order so the worker never fights restore.
        // Background-launched windows have no pre-session foreground placement, so avoid
        // lifting them onto HWND_TOP (and lower masked windows before uncloaking).
        const bool wasBgLaunch = m_launchedInBackground || m_savedFromBackground;
        const bool clean = DisarmLocked(wasBgLaunch);
        bool doIconic = false;
        bool doHide   = false;
        HWND saved = nullptr, previous = nullptr;
        bool restoreOrder = false, wasTopmost = false;
        DWORD ownerPid = 0;
        if (m_savedHwnd) GetWindowThreadProcessId(m_savedHwnd, &ownerPid);
        if (m_hasSavedState && ownerPid == GetCurrentProcessId()) {
            saved = m_savedHwnd;
            previous = m_precedingWindow;
            restoreOrder = m_changedZOrder;
            wasTopmost = m_wasTopmost;
            doIconic        = m_wasIconic;
            doHide          = !m_wasVisible && !m_wasIconic;
        }
        m_changedZOrder = false;
        m_changedZOrderAtomic.store(false, std::memory_order_release);
        m_hasSavedState = false;
        m_hasSavedStateAtomic.store(false, std::memory_order_release);
        m_savedFromBackground = false;
        m_savedHwnd = nullptr;

        if (saved) {
            if (restoreOrder && !wasBgLaunch) {
                constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
                if (wasTopmost) SetWindowPos(saved, HWND_TOPMOST, 0, 0, 0, 0, flags);
                const bool sameBand = IsWindow(previous) &&
                    ((GetWindowLongPtrW(previous, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) == wasTopmost;
                SetWindowPos(saved, sameBand ? previous : (wasTopmost ? HWND_TOPMOST : HWND_TOP), 0, 0, 0, 0, flags);
            }
            if (doIconic) {
                ShowWindowAsync(saved, SW_SHOWMINNOACTIVE);
            } else if (doHide) {
                ShowWindowAsync(saved, SW_HIDE);
            }
            hwnd = saved;
        }
        auto st = PopulateWindowStatus(hwnd, "restore", false);
        st.actionOk = clean;
        return st;
    }

    bool actionOk      = true;
    bool modifiedAny   = false;
    bool zorderApplied = false;
    if (effMode == "unocclude_bottom" || effMode == "unocclude_noactivate") {
        const DWORD selfPid   = GetCurrentProcessId();
        const bool curIconic  = (IsIconic(hwnd) != FALSE);
        const bool curVisible = (IsWindowVisible(hwnd) != FALSE);
        const HWND curFg      = GetForegroundWindow();
        const bool isFg       = (curFg == hwnd);

        if (!m_hasSavedState) {
            m_savedHwnd = hwnd;
            m_wasIconic     = curIconic;
            m_wasVisible    = curVisible;
            m_hasSavedState = true;
            m_hasSavedStateAtomic.store(true, std::memory_order_release);
            m_savedFromBackground = m_launchedInBackground;
        }
        if (effMode == "unocclude_bottom" && (!isFg || forceEvenIfForeground) && !m_changedZOrder) {
            m_precedingWindow = PrecedingWindowGroup(hwnd);
            m_wasTopmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
            m_changedZOrder = true;
            m_changedZOrderAtomic.store(true, std::memory_order_release);
        }

        if (effMode == "unocclude_bottom" && enableStickyBottom && (!isFg || forceEvenIfForeground)) {
            actionOk = ArmMask(hwnd, includeSiblingWindows);
            if (actionOk) modifiedAny = true;
        }
        const bool sameThread = (GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId());
        if (curIconic || !curVisible) {
            modifiedAny = true;
            if (sameThread) {
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            } else {
                ShowWindowAsync(hwnd, SW_SHOWNOACTIVATE);
            }
        }
        if (effMode == "unocclude_bottom" && (!isFg || forceEvenIfForeground)) {
            const UINT swpFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW |
                                  (sameThread ? 0u : SWP_ASYNCWINDOWPOS);
            if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
                if (SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, swpFlags)) modifiedAny = true;
            }
            const BOOL swpOk = SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, swpFlags);
            if (swpOk) modifiedAny = true;
            if (swpOk && !sameThread) {
                for (int i = 0; i < 30; ++i) {
                    if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) break;
                    Sleep(5);
                }
            }
            const bool visibleNow = (IsWindowVisible(hwnd) != FALSE) && (IsIconic(hwnd) == FALSE);
            const bool notTopmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;
            actionOk      = actionOk && (swpOk != FALSE) && visibleNow;
            // SWP_ASYNCWINDOWPOS only posts cross-thread; never report synchronous zorder completion unless confirmed on thread.
            zorderApplied = sameThread && actionOk && notTopmost;

            if (actionOk && enableStickyBottom) {
                HWND chosenRestoreFg = nullptr;
                if (IsNormalExternalWindow(restoreForegroundHwnd, selfPid)) {
                    chosenRestoreFg = restoreForegroundHwnd;
                } else if (IsNormalExternalWindow(curFg, selfPid)) {
                    chosenRestoreFg = curFg;
                }
                m_stickyPreferredHwnd = hwnd;
                if (chosenRestoreFg) {
                    m_stickyRestoreFgHwnd = chosenRestoreFg;
                }
                if (includeSiblingWindows) {
                    m_stickyIncludeSiblings = true;
                }
                m_stickyLastCheckMs = 0;
                m_stickyBottomActive.store(true, std::memory_order_release);
                BackgroundInputGuard::Instance().SetActive(true);
            }
        } else if (curIconic || !curVisible) {
            if (!sameThread) {
                for (int i = 0; i < 30; ++i) {
                    if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) break;
                    Sleep(5);
                }
            }
            actionOk = (IsWindowVisible(hwnd) != FALSE) && (IsIconic(hwnd) == FALSE);
        }
    }

    if (!actionOk && enableStickyBottom && !IsStickyBottomActive()) DisarmMask();
    WindowStatus st = PopulateWindowStatus(hwnd, effMode, IsStickyBottomActive());
    st.actionOk      = actionOk;
    st.modifiedAny   = modifiedAny;
    st.zorderApplied = zorderApplied;
    return st;
}

WindowStatus WindowGuard::RollbackSessionOverlay(bool disarmSticky, bool undoZOrderIfAdded) {
    std::lock_guard guard(m_operations);
    const bool wasBgLaunch = m_launchedInBackground || m_savedFromBackground;
    bool clean = true;
    if (disarmSticky) {
        clean = DisarmLocked(wasBgLaunch);
    }
    HWND saved = nullptr;
    DWORD ownerPid = 0;
    if (m_savedHwnd) GetWindowThreadProcessId(m_savedHwnd, &ownerPid);
    if (m_hasSavedState && ownerPid == GetCurrentProcessId()) {
        saved = m_savedHwnd;
    }
    if (undoZOrderIfAdded && m_changedZOrder) {
        const HWND previous = m_precedingWindow;
        const bool wasTopmost = m_wasTopmost;
        m_changedZOrder = false;
        m_changedZOrderAtomic.store(false, std::memory_order_release);
        if (saved && IsWindow(saved) && !wasBgLaunch) {
            constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
            if (wasTopmost) SetWindowPos(saved, HWND_TOPMOST, 0, 0, 0, 0, flags);
            const bool sameBand = IsWindow(previous) &&
                ((GetWindowLongPtrW(previous, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) == wasTopmost;
            SetWindowPos(saved, sameBand ? previous : (wasTopmost ? HWND_TOPMOST : HWND_TOP), 0, 0, 0, 0, flags);
        }
    }
    HWND queryHwnd = saved ? saved : ResolveTargetWindow(nullptr, 0);
    auto st = PopulateWindowStatus(queryHwnd, "rollback_overlay", IsStickyBottomActive());
    st.actionOk = clean;
    return st;
}

bool WindowGuard::MaintainStickyBottom(HWND preferredSwapChainHwnd, bool forceNow) {
    if (!m_stickyBottomActive.load(std::memory_order_acquire)) return false;

    std::lock_guard guard(m_operations);
    if (!IsStickyBottomActive()) return false;
    const uint64_t nowMs = GetTickCount64();
    if (!forceNow && m_stickyLastCheckMs && nowMs - m_stickyLastCheckMs < 100) return false;
    m_stickyLastCheckMs = nowMs;
    const DWORD selfPid = GetCurrentProcessId();
    const HWND curFg = GetForegroundWindow();
    if (IsNormalExternalWindow(curFg, selfPid)) m_stickyRestoreFgHwnd = curFg;
    HWND hint = IsWindow(preferredSwapChainHwnd) ? preferredSwapChainHwnd : m_stickyPreferredHwnd;
    HWND mainHwnd = hint ? ResolveTargetWindow(hint, selfPid) : nullptr;
    m_stickyPreferredHwnd = mainHwnd;

    // Until the swap chain exists there is no reliable main window. Never
    // promote a splash or GUI console to main during the early boot scan.
    ArmMask(mainHwnd, m_stickyIncludeSiblings);
    EnumWindows(RemoveExistingTab, 0);
    bool enforcedAny = false;
    if (mainHwnd && NeedsBottomReassert(mainHwnd, selfPid, curFg))
        enforcedAny = PushWindowToBottomAsync(mainHwnd);
    if (m_stickyIncludeSiblings && m_launchedInBackground) {
        struct SiblingLowerCtx { DWORD selfPid; HWND mainHwnd; HWND curFg; bool* enforced; };
        SiblingLowerCtx sctx{ selfPid, mainHwnd, curFg, &enforcedAny };
        EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<SiblingLowerCtx*>(lp);
            if (hwnd == c->mainHwnd) return TRUE;
            DWORD wpid = 0;
            GetWindowThreadProcessId(hwnd, &wpid);
            if (wpid == c->selfPid && reinterpret_cast<LONG_PTR>(GetPropW(hwnd, kMaskProp)) == OurCloak &&
                NeedsBottomReassert(hwnd, c->selfPid, c->curFg))
            {
                if (PushWindowToBottomAsync(hwnd)) *c->enforced = true;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&sctx));
    }

    // If THIS process owns the foreground lock (e.g., UE5 switched to WindowedFullscreen / HDR or
    // raised its window after boot/WM_DISPLAYCHANGE), hand focus immediately back to the user's window.
    HWND fgAfter = GetForegroundWindow();
    DWORD fgAfterPid = 0;
    if (fgAfter) GetWindowThreadProcessId(fgAfter, &fgAfterPid);
    if (fgAfterPid == selfPid) {
        HWND restoreTarget = IsNormalExternalWindow(m_stickyRestoreFgHwnd, selfPid)
            ? m_stickyRestoreFgHwnd
            : FindFirstNormalExternalWindow(selfPid);
        if (!restoreTarget) {
            HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (tray && IsWindow(tray)) restoreTarget = tray;
        }
        if (restoreTarget && SetForegroundWindow(restoreTarget)) {
            enforcedAny = true;
        }
    }

    return enforcedAny;
}

} // namespace uecap

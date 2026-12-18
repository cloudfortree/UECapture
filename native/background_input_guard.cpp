#include "background_input_guard.h"
#include "minhook_lite.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <sstream>
#include <vector>

namespace uecap {

namespace {

enum class InputApiKind : uint8_t {
    SetCursorPos = 0,
    SetPhysicalCursorPos,
    ClipCursor,
    SetCapture,
    ReleaseCapture,
    SendInput,
    MouseEvent,
    SetForegroundWindow,
    BringWindowToTop,
    SetActiveWindow,
    SetFocus,
    ShowWindow,
    ShowWindowAsync,
    SetWindowPos,
    CreateWindowExW,
    Count
};

constexpr size_t kApiCount = static_cast<size_t>(InputApiKind::Count);

const char* ApiName(InputApiKind k) noexcept {
    switch (k) {
        case InputApiKind::SetCursorPos:         return "SetCursorPos";
        case InputApiKind::SetPhysicalCursorPos: return "SetPhysicalCursorPos";
        case InputApiKind::ClipCursor:           return "ClipCursor";
        case InputApiKind::SetCapture:           return "SetCapture";
        case InputApiKind::ReleaseCapture:       return "ReleaseCapture";
        case InputApiKind::SendInput:            return "SendInput";
        case InputApiKind::MouseEvent:           return "mouse_event";
        case InputApiKind::SetForegroundWindow:  return "SetForegroundWindow";
        case InputApiKind::BringWindowToTop:     return "BringWindowToTop";
        case InputApiKind::SetActiveWindow:      return "SetActiveWindow";
        case InputApiKind::SetFocus:             return "SetFocus";
        case InputApiKind::ShowWindow:           return "ShowWindow";
        case InputApiKind::ShowWindowAsync:      return "ShowWindowAsync";
        case InputApiKind::SetWindowPos:         return "SetWindowPos";
        case InputApiKind::CreateWindowExW:      return "CreateWindowExW";
        default:                                 return "";
    }
}

struct PatchedIatSlot {
    void**       slotAddr = nullptr;
    void*        origFn   = nullptr;
    void*        ourThunk = nullptr;
    InputApiKind kind     = InputApiKind::SetCursorPos;
};

SRWLOCK                     g_guardLock    = SRWLOCK_INIT;
SRWLOCK                     g_clipRectLock = SRWLOCK_INIT;
bool                        g_installed    = false;
std::vector<PatchedIatSlot> g_slots;
bool                        g_apiInstalled[kApiCount]{};
std::atomic<void*>          g_origFn[kApiCount]{};

std::atomic<bool>           g_active{ false };
std::atomic<bool>           g_unfocusedGuard{ false };
std::atomic<bool>           g_sessionUnfocusedGuard{ false };
std::atomic<bool>           g_virtualClipHeld{ false };
std::atomic<bool>           g_realClipHeldBySelf{ false };
RECT                        g_lastSelfClipRect{};
std::atomic<uint32_t>       g_inFlight{ 0 };

std::atomic<uint64_t>       g_blockedCursorMoves{ 0 };
std::atomic<uint64_t>       g_blockedClipRequests{ 0 };
std::atomic<uint64_t>       g_blockedCaptureRequests{ 0 };
std::atomic<uint64_t>       g_blockedMouseEvents{ 0 };
std::atomic<uint64_t>       g_blockedOtherInputs{ 0 };
std::atomic<uint64_t>       g_blockedFocusSteals{ 0 };

struct ScopedInFlight {
    ScopedInFlight() noexcept { g_inFlight.fetch_add(1u, std::memory_order_acq_rel); }
    ~ScopedInFlight() noexcept { g_inFlight.fetch_sub(1u, std::memory_order_acq_rel); }
};

bool IsSelfForeground() noexcept {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

bool IsSelfWindow(HWND hwnd) noexcept {
    if (!hwnd) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    return pid == GetCurrentProcessId();
}

bool IsSelfTopLevelWindow(HWND hwnd) noexcept {
    if (!IsSelfWindow(hwnd)) return false;
    return (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) == 0;
}

bool IsUnfocusedGuardEffective() noexcept {
    return g_unfocusedGuard.load(std::memory_order_acquire) ||
           g_sessionUnfocusedGuard.load(std::memory_order_acquire);
}

bool ShouldBlockInput() noexcept {
    if (g_active.load(std::memory_order_acquire)) return true;
    return IsUnfocusedGuardEffective() && !IsSelfForeground();
}

bool ShouldBlockFocusSteal() noexcept {
    return (g_active.load(std::memory_order_acquire) || IsUnfocusedGuardEffective()) && !IsSelfForeground();
}

void ReleaseStaleSelfClipIfNeeded() noexcept {
    if (!g_realClipHeldBySelf.load(std::memory_order_acquire)) return;
    RECT saved{};
    AcquireSRWLockShared(&g_clipRectLock);
    saved = g_lastSelfClipRect;
    ReleaseSRWLockShared(&g_clipRectLock);

    RECT cur{};
    if (GetClipCursor(&cur) &&
        cur.left == saved.left && cur.top == saved.top &&
        cur.right == saved.right && cur.bottom == saved.bottom)
    {
        if (g_realClipHeldBySelf.exchange(false, std::memory_order_acq_rel)) {
            auto fn = reinterpret_cast<decltype(&ClipCursor)>(
                g_origFn[static_cast<size_t>(InputApiKind::ClipCursor)].load(std::memory_order_acquire));
            if (fn) fn(nullptr);
            else ::ClipCursor(nullptr);
        }
    } else {
        // System or another foreground app already replaced the clip rect; do not touch it.
        g_realClipHeldBySelf.store(false, std::memory_order_release);
    }
}

bool AsciiEqualsIgnoreCase(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        unsigned char ca = static_cast<unsigned char>(*a++);
        unsigned char cb = static_cast<unsigned char>(*b++);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

bool AsciiStartsWithIgnoreCase(const char* str, const char* prefix) noexcept {
    if (!str || !prefix) return false;
    while (*prefix) {
        unsigned char cs = static_cast<unsigned char>(*str++);
        unsigned char cp = static_cast<unsigned char>(*prefix++);
        if (cs == '\0') return false;
        if (cs >= 'A' && cs <= 'Z') cs = static_cast<unsigned char>(cs + ('a' - 'A'));
        if (cp >= 'A' && cp <= 'Z') cp = static_cast<unsigned char>(cp + ('a' - 'A'));
        if (cs != cp) return false;
    }
    return true;
}

bool IsTargetInputDll(const char* dllName) noexcept {
    return AsciiEqualsIgnoreCase(dllName, "user32.dll") ||
           AsciiStartsWithIgnoreCase(dllName, "api-ms-win-ntuser-") ||
           AsciiStartsWithIgnoreCase(dllName, "ext-ms-win-ntuser-");
}

BOOL WINAPI ThunkSetCursorPos(int x, int y) {
    ScopedInFlight guard;
    if (ShouldBlockInput()) {
        ReleaseStaleSelfClipIfNeeded();
        g_blockedCursorMoves.fetch_add(1u, std::memory_order_relaxed);
        return TRUE;
    }
    auto fn = reinterpret_cast<decltype(&SetCursorPos)>(
        g_origFn[static_cast<size_t>(InputApiKind::SetCursorPos)].load(std::memory_order_acquire));
    return fn ? fn(x, y) : FALSE;
}

BOOL WINAPI ThunkSetPhysicalCursorPos(int x, int y) {
    ScopedInFlight guard;
    if (ShouldBlockInput()) {
        ReleaseStaleSelfClipIfNeeded();
        g_blockedCursorMoves.fetch_add(1u, std::memory_order_relaxed);
        return TRUE;
    }
    auto fn = reinterpret_cast<decltype(&SetPhysicalCursorPos)>(
        g_origFn[static_cast<size_t>(InputApiKind::SetPhysicalCursorPos)].load(std::memory_order_acquire));
    return fn ? fn(x, y) : FALSE;
}

BOOL WINAPI ThunkClipCursor(const RECT* lpRect) {
    ScopedInFlight guard;
    auto fn = reinterpret_cast<decltype(&ClipCursor)>(
        g_origFn[static_cast<size_t>(InputApiKind::ClipCursor)].load(std::memory_order_acquire));
    if (ShouldBlockInput()) {
        if (lpRect != nullptr) {
            ReleaseStaleSelfClipIfNeeded();
            g_virtualClipHeld.store(true, std::memory_order_release);
            g_blockedClipRequests.fetch_add(1u, std::memory_order_relaxed);
            return TRUE;
        }
        // `ClipCursor(NULL)` ownership check:
        // - If this process previously applied a real clip rect that is still active, release ONLY our own clip.
        // - Otherwise if releasing a virtualized clip or unfocused, absorb without disturbing the user's app.
        if (g_realClipHeldBySelf.load(std::memory_order_acquire)) {
            ReleaseStaleSelfClipIfNeeded();
            g_virtualClipHeld.store(false, std::memory_order_release);
            return TRUE;
        }
        if (g_virtualClipHeld.exchange(false, std::memory_order_acq_rel) || !IsSelfForeground()) {
            return TRUE;
        }
    }
    const BOOL ok = fn ? fn(lpRect) : FALSE;
    if (ok) {
        if (lpRect != nullptr) {
            RECT actual = *lpRect;
            (void)GetClipCursor(&actual);
            AcquireSRWLockExclusive(&g_clipRectLock);
            g_lastSelfClipRect = actual;
            ReleaseSRWLockExclusive(&g_clipRectLock);
            g_realClipHeldBySelf.store(true, std::memory_order_release);
            g_virtualClipHeld.store(false, std::memory_order_release);
        } else {
            g_realClipHeldBySelf.store(false, std::memory_order_release);
            g_virtualClipHeld.store(false, std::memory_order_release);
        }
    }
    return ok;
}

HWND WINAPI ThunkSetCapture(HWND hwnd) {
    ScopedInFlight guard;
    if (ShouldBlockInput()) {
        g_blockedCaptureRequests.fetch_add(1u, std::memory_order_relaxed);
        return nullptr;
    }
    auto fn = reinterpret_cast<decltype(&SetCapture)>(
        g_origFn[static_cast<size_t>(InputApiKind::SetCapture)].load(std::memory_order_acquire));
    return fn ? fn(hwnd) : nullptr;
}

BOOL WINAPI ThunkReleaseCapture() {
    ScopedInFlight guard;
    if (ShouldBlockInput()) {
        // Only release if the calling thread actually owns a Win32 capture acquired pre-isolation.
        if (GetCapture() == nullptr) {
            return TRUE;
        }
    }
    auto fn = reinterpret_cast<decltype(&ReleaseCapture)>(
        g_origFn[static_cast<size_t>(InputApiKind::ReleaseCapture)].load(std::memory_order_acquire));
    return fn ? fn() : FALSE;
}

UINT WINAPI ThunkSendInput(UINT cInputs, LPINPUT pInputs, int cbSize) {
    ScopedInFlight guard;
    auto fn = reinterpret_cast<decltype(&SendInput)>(
        g_origFn[static_cast<size_t>(InputApiKind::SendInput)].load(std::memory_order_acquire));
    if (ShouldBlockInput() && pInputs != nullptr && cInputs > 0 &&
        cbSize == static_cast<int>(sizeof(INPUT)))
    {
        UINT mouseCount = 0;
        UINT otherCount = 0;
        for (UINT i = 0; i < cInputs; ++i) {
            if (pInputs[i].type == INPUT_MOUSE) ++mouseCount;
            else ++otherCount;
        }
        if (otherCount == 0) {
            g_blockedMouseEvents.fetch_add(mouseCount, std::memory_order_relaxed);
            return cInputs;
        }
        if (!IsSelfForeground()) {
            // While unfocused/backgrounded, SendInput targets the global foreground window; isolate both mouse
            // and stray simulated keystrokes rather than leaking them into the user's active app.
            if (mouseCount > 0) g_blockedMouseEvents.fetch_add(mouseCount, std::memory_order_relaxed);
            g_blockedOtherInputs.fetch_add(otherCount, std::memory_order_relaxed);
            return cInputs;
        }
        if (mouseCount > 0) {
            // Preserve exact non-mouse input ordering in mixed batches when self is foreground under strict mode.
            g_blockedMouseEvents.fetch_add(mouseCount, std::memory_order_relaxed);
            INPUT stackBuf[16]{};
            if (otherCount <= 16u) {
                UINT outIdx = 0;
                for (UINT i = 0; i < cInputs; ++i) {
                    if (pInputs[i].type != INPUT_MOUSE) {
                        stackBuf[outIdx++] = pInputs[i];
                    }
                }
                const UINT sent = (fn && outIdx > 0) ? fn(outIdx, stackBuf, cbSize) : 0u;
                return mouseCount + sent;
            }
            std::vector<INPUT> heapBuf;
            bool allocOk = false;
            try {
                heapBuf.resize(otherCount);
                allocOk = true;
            } catch (const std::bad_alloc&) {
                allocOk = false;
            }
            if (allocOk) {
                UINT outIdx = 0;
                for (UINT i = 0; i < cInputs; ++i) {
                    if (pInputs[i].type != INPUT_MOUSE) {
                        heapBuf[outIdx++] = pInputs[i];
                    }
                }
                const UINT sent = (fn && outIdx > 0) ? fn(outIdx, heapBuf.data(), cbSize) : 0u;
                return mouseCount + sent;
            }
            // Low-commit fallback: forward non-mouse entries in bounded stack chunks without throwing/terminating.
            UINT totalSent = 0;
            UINT chunk = 0;
            for (UINT i = 0; i < cInputs; ++i) {
                if (pInputs[i].type != INPUT_MOUSE) {
                    stackBuf[chunk++] = pInputs[i];
                    if (chunk == 16u) {
                        if (fn) totalSent += fn(chunk, stackBuf, cbSize);
                        chunk = 0;
                    }
                }
            }
            if (chunk > 0 && fn) totalSent += fn(chunk, stackBuf, cbSize);
            return mouseCount + totalSent;
        }
    }
    return fn ? fn(cInputs, pInputs, cbSize) : 0u;
}

VOID WINAPI ThunkMouseEvent(DWORD dwFlags, DWORD dx, DWORD dy, DWORD dwData, ULONG_PTR dwExtraInfo) {
    ScopedInFlight guard;
    if (ShouldBlockInput()) {
        g_blockedMouseEvents.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    auto fn = reinterpret_cast<decltype(&mouse_event)>(
        g_origFn[static_cast<size_t>(InputApiKind::MouseEvent)].load(std::memory_order_acquire));
    if (fn) fn(dwFlags, dx, dy, dwData, dwExtraInfo);
}

BOOL WINAPI ThunkSetForegroundWindow(HWND hwnd) {
    ScopedInFlight guard;
    if (ShouldBlockFocusSteal() && IsSelfWindow(hwnd)) {
        g_blockedFocusSteals.fetch_add(1u, std::memory_order_relaxed);
        return FALSE;
    }
    auto fn = reinterpret_cast<decltype(&SetForegroundWindow)>(
        g_origFn[static_cast<size_t>(InputApiKind::SetForegroundWindow)].load(std::memory_order_acquire));
    return fn ? fn(hwnd) : FALSE;
}

BOOL WINAPI ThunkBringWindowToTop(HWND hwnd) {
    ScopedInFlight guard;
    if (ShouldBlockFocusSteal() && IsSelfWindow(hwnd)) {
        g_blockedFocusSteals.fetch_add(1u, std::memory_order_relaxed);
        return FALSE;
    }
    auto fn = reinterpret_cast<decltype(&BringWindowToTop)>(
        g_origFn[static_cast<size_t>(InputApiKind::BringWindowToTop)].load(std::memory_order_acquire));
    return fn ? fn(hwnd) : FALSE;
}

HWND WINAPI ThunkSetActiveWindow(HWND hwnd) {
    ScopedInFlight guard;
    if (ShouldBlockFocusSteal() && IsSelfWindow(hwnd)) {
        g_blockedFocusSteals.fetch_add(1u, std::memory_order_relaxed);
        return nullptr;
    }
    auto fn = reinterpret_cast<decltype(&SetActiveWindow)>(
        g_origFn[static_cast<size_t>(InputApiKind::SetActiveWindow)].load(std::memory_order_acquire));
    return fn ? fn(hwnd) : nullptr;
}

HWND WINAPI ThunkSetFocus(HWND hwnd) {
    ScopedInFlight guard;
    if (ShouldBlockFocusSteal() && IsSelfWindow(hwnd)) {
        g_blockedFocusSteals.fetch_add(1u, std::memory_order_relaxed);
        return nullptr;
    }
    auto fn = reinterpret_cast<decltype(&SetFocus)>(
        g_origFn[static_cast<size_t>(InputApiKind::SetFocus)].load(std::memory_order_acquire));
    return fn ? fn(hwnd) : nullptr;
}

BOOL WINAPI ThunkShowWindow(HWND hwnd, int cmd) {
    ScopedInFlight guard;
    bool wasVisible = true;
    bool downgraded = false;
    if (ShouldBlockFocusSteal() && IsSelfTopLevelWindow(hwnd)) {
        wasVisible = (IsWindowVisible(hwnd) != FALSE);
        if (cmd == SW_SHOWNORMAL || cmd == SW_SHOWMAXIMIZED || cmd == SW_SHOW ||
            cmd == SW_RESTORE || cmd == SW_SHOWDEFAULT)
        {
            cmd = SW_SHOWNOACTIVATE;
            downgraded = true;
        } else if (cmd == SW_SHOWMINIMIZED || cmd == SW_MINIMIZE) {
            cmd = SW_SHOWMINNOACTIVE;
            downgraded = true;
        }
        if (downgraded) {
            g_blockedFocusSteals.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    auto fn = reinterpret_cast<decltype(&ShowWindow)>(
        g_origFn[static_cast<size_t>(InputApiKind::ShowWindow)].load(std::memory_order_acquire));
    const BOOL res = fn ? fn(hwnd, cmd) : FALSE;
    if (downgraded && !wasVisible && cmd == SW_SHOWNOACTIVATE && !g_active.load(std::memory_order_acquire)) {
        // Keep newly shown unfocused windows behind the user's active window while keeping their taskbar tab clickable.
        ::SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    return res;
}

BOOL WINAPI ThunkShowWindowAsync(HWND hwnd, int cmd) {
    ScopedInFlight guard;
    bool wasVisible = true;
    bool downgraded = false;
    if (ShouldBlockFocusSteal() && IsSelfTopLevelWindow(hwnd)) {
        wasVisible = (IsWindowVisible(hwnd) != FALSE);
        if (cmd == SW_SHOWNORMAL || cmd == SW_SHOWMAXIMIZED || cmd == SW_SHOW ||
            cmd == SW_RESTORE || cmd == SW_SHOWDEFAULT)
        {
            cmd = SW_SHOWNOACTIVATE;
            downgraded = true;
        } else if (cmd == SW_SHOWMINIMIZED || cmd == SW_MINIMIZE) {
            cmd = SW_SHOWMINNOACTIVE;
            downgraded = true;
        }
        if (downgraded) {
            g_blockedFocusSteals.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    auto fn = reinterpret_cast<decltype(&ShowWindowAsync)>(
        g_origFn[static_cast<size_t>(InputApiKind::ShowWindowAsync)].load(std::memory_order_acquire));
    const BOOL res = fn ? fn(hwnd, cmd) : FALSE;
    if (downgraded && !wasVisible && cmd == SW_SHOWNOACTIVATE && !g_active.load(std::memory_order_acquire)) {
        ::SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    }
    return res;
}

BOOL WINAPI ThunkSetWindowPos(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags) {
    ScopedInFlight guard;
    if (ShouldBlockFocusSteal() && IsSelfTopLevelWindow(hwnd)) {
        bool modified = false;
        const bool wantedActivate = (flags & SWP_NOACTIVATE) == 0;
        if (wantedActivate) {
            flags |= SWP_NOACTIVATE;
            modified = true;
        }
        if ((flags & SWP_NOZORDER) == 0 &&
            (after == HWND_TOPMOST || after == HWND_TOP))
        {
            after = HWND_BOTTOM;
            modified = true;
        }
        if (modified) {
            g_blockedFocusSteals.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    auto fn = reinterpret_cast<decltype(&SetWindowPos)>(
        g_origFn[static_cast<size_t>(InputApiKind::SetWindowPos)].load(std::memory_order_acquire));
    return fn ? fn(hwnd, after, x, y, cx, cy, flags) : FALSE;
}

HWND WINAPI ThunkCreateWindowExW(
    DWORD dwExStyle, LPCWSTR lpClassName, LPCWSTR lpWindowName, DWORD dwStyle,
    int X, int Y, int nWidth, int nHeight, HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam)
{
    ScopedInFlight guard;
    auto fn = reinterpret_cast<decltype(&CreateWindowExW)>(
        g_origFn[static_cast<size_t>(InputApiKind::CreateWindowExW)].load(std::memory_order_acquire));
    if (!fn) return nullptr;

    if (ShouldBlockFocusSteal() && (dwStyle & WS_CHILD) == 0) {
        if ((dwExStyle & WS_EX_TOPMOST) != 0) {
            dwExStyle &= ~WS_EX_TOPMOST;
            if ((dwStyle & WS_VISIBLE) == 0) {
                g_blockedFocusSteals.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        if ((dwStyle & WS_VISIBLE) != 0) {
            HWND hwnd = fn(dwExStyle, lpClassName, lpWindowName, dwStyle & ~WS_VISIBLE,
                           X, Y, nWidth, nHeight, hWndParent, hMenu, hInstance, lpParam);
            if (hwnd) {
                g_blockedFocusSteals.fetch_add(1u, std::memory_order_relaxed);
                ::ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                if (!g_active.load(std::memory_order_acquire)) {
                    ::SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
            }
            return hwnd;
        }
    }
    return fn(dwExStyle, lpClassName, lpWindowName, dwStyle, X, Y, nWidth, nHeight, hWndParent, hMenu, hInstance, lpParam);
}

void* ThunkForKind(InputApiKind k) noexcept {
    switch (k) {
        case InputApiKind::SetCursorPos:         return reinterpret_cast<void*>(&ThunkSetCursorPos);
        case InputApiKind::SetPhysicalCursorPos: return reinterpret_cast<void*>(&ThunkSetPhysicalCursorPos);
        case InputApiKind::ClipCursor:           return reinterpret_cast<void*>(&ThunkClipCursor);
        case InputApiKind::SetCapture:           return reinterpret_cast<void*>(&ThunkSetCapture);
        case InputApiKind::ReleaseCapture:       return reinterpret_cast<void*>(&ThunkReleaseCapture);
        case InputApiKind::SendInput:            return reinterpret_cast<void*>(&ThunkSendInput);
        case InputApiKind::MouseEvent:           return reinterpret_cast<void*>(&ThunkMouseEvent);
        case InputApiKind::SetForegroundWindow:  return reinterpret_cast<void*>(&ThunkSetForegroundWindow);
        case InputApiKind::BringWindowToTop:     return reinterpret_cast<void*>(&ThunkBringWindowToTop);
        case InputApiKind::SetActiveWindow:      return reinterpret_cast<void*>(&ThunkSetActiveWindow);
        case InputApiKind::SetFocus:             return reinterpret_cast<void*>(&ThunkSetFocus);
        case InputApiKind::ShowWindow:           return reinterpret_cast<void*>(&ThunkShowWindow);
        case InputApiKind::ShowWindowAsync:      return reinterpret_cast<void*>(&ThunkShowWindowAsync);
        case InputApiKind::SetWindowPos:         return reinterpret_cast<void*>(&ThunkSetWindowPos);
        case InputApiKind::CreateWindowExW:      return reinterpret_cast<void*>(&ThunkCreateWindowExW);
        default:                                 return nullptr;
    }
}

bool MatchApiName(const char* name, InputApiKind& outKind) noexcept {
    if (!name) return false;
    for (size_t i = 0; i < kApiCount; ++i) {
        const auto kind = static_cast<InputApiKind>(i);
        if (std::strcmp(name, ApiName(kind)) == 0) {
            outKind = kind;
            return true;
        }
    }
    return false;
}

bool PatchSingleIatSlot(void** slotAddr, void* newTarget, void*& outPrev) {
    DWORD oldProt = 0;
    if (!VirtualProtect(slotAddr, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        return false;
    }
    void* prev = InterlockedExchangePointer(slotAddr, newTarget);
    DWORD dummy = 0;
    VirtualProtect(slotAddr, sizeof(void*), oldProt, &dummy);
    outPrev = prev;
    return true;
}

} // namespace

BackgroundInputGuard& BackgroundInputGuard::Instance() {
    static BackgroundInputGuard inst;
    return inst;
}

void BackgroundInputGuard::EnsureInstalledLocked() {
    if (g_installed) return;
    g_installed = true;

    HMODULE mainMod = GetModuleHandleW(nullptr);
    if (!mainMod) return;

    auto* base = reinterpret_cast<uint8_t*>(mainMod);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    const auto& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!impDir.VirtualAddress || !impDir.Size) return;

    // Pin module before writing any IAT thunk so chained third-party hooks remain safe on unload.
    if (!hook::PinModuleForProcessLifetime(reinterpret_cast<void*>(&ThunkSetCursorPos))) {
        return;
    }

    const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (!IsTargetInputDll(dllName)) continue;
        if (!desc->OriginalFirstThunk || !desc->FirstThunk) continue;

        const auto* origThunk = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + desc->OriginalFirstThunk);
        auto*       iatThunk  = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
        for (; origThunk->u1.AddressOfData != 0 && iatThunk->u1.Function != 0; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            InputApiKind kind = InputApiKind::SetCursorPos;
            if (!MatchApiName(reinterpret_cast<const char*>(ibn->Name), kind)) continue;

            void* ourThunk = ThunkForKind(kind);
            void** slotAddr = reinterpret_cast<void**>(&iatThunk->u1.Function);
            void* curTarget = *slotAddr;
            if (!ourThunk || !curTarget || curTarget == ourThunk) continue;

            // Skip IAT slots retained from an earlier Shutdown() because a third-party overlay
            // chained our thunk (`slot -> thirdParty -> ourThunk`): re-patching would recurse infinitely!
            // If the third-party later unhooked back to our saved origFn, drop the stale record and re-patch.
            bool stillChained = false;
            for (auto it = g_slots.begin(); it != g_slots.end(); ) {
                if (it->slotAddr == slotAddr) {
                    if (curTarget == it->origFn) {
                        it = g_slots.erase(it);
                        continue;
                    }
                    stillChained = true;
                    break;
                }
                ++it;
            }
            const size_t kIdx = static_cast<size_t>(kind);
            if (stillChained) {
                g_apiInstalled[kIdx] = true;
                continue;
            }

            void* expectedOrig = nullptr;
            const bool installedFirstOrig =
                g_origFn[kIdx].compare_exchange_strong(expectedOrig, curTarget, std::memory_order_acq_rel);

            void* prev = nullptr;
            if (PatchSingleIatSlot(slotAddr, ourThunk, prev)) {
                // Only update g_origFn on the first descriptor so a second IAT descriptor for the same
                // API (or a concurrently chained third-party slot) cannot clobber the established target.
                if (installedFirstOrig && prev && prev != ourThunk) {
                    g_origFn[kIdx].store(prev, std::memory_order_release);
                }
                g_slots.push_back(PatchedIatSlot{ slotAddr, prev ? prev : curTarget, ourThunk, kind });
                g_apiInstalled[kIdx] = true;
            }
        }
    }
}

void BackgroundInputGuard::SetActive(bool active) {
    if (active) {
        AcquireSRWLockExclusive(&g_guardLock);
        EnsureInstalledLocked();
        ReleaseSRWLockExclusive(&g_guardLock);
        g_virtualClipHeld.store(false, std::memory_order_release);
        g_active.store(true, std::memory_order_release);
        ReleaseStaleSelfClipIfNeeded();
    } else {
        g_active.store(false, std::memory_order_release);
        g_virtualClipHeld.store(false, std::memory_order_release);
    }
}

bool BackgroundInputGuard::IsActive() const {
    return g_active.load(std::memory_order_acquire);
}

void BackgroundInputGuard::SetUnfocusedGuard(bool enabled) {
    if (enabled) {
        AcquireSRWLockExclusive(&g_guardLock);
        EnsureInstalledLocked();
        ReleaseSRWLockExclusive(&g_guardLock);
        g_unfocusedGuard.store(true, std::memory_order_release);
    } else {
        g_unfocusedGuard.store(false, std::memory_order_release);
        if (!g_active.load(std::memory_order_acquire) &&
            !g_sessionUnfocusedGuard.load(std::memory_order_acquire))
        {
            g_virtualClipHeld.store(false, std::memory_order_release);
        }
    }
}

void BackgroundInputGuard::SetSessionUnfocusedGuard(bool enabled) {
    if (enabled) {
        AcquireSRWLockExclusive(&g_guardLock);
        EnsureInstalledLocked();
        ReleaseSRWLockExclusive(&g_guardLock);
        g_sessionUnfocusedGuard.store(true, std::memory_order_release);
    } else {
        g_sessionUnfocusedGuard.store(false, std::memory_order_release);
        if (!g_active.load(std::memory_order_acquire) &&
            !g_unfocusedGuard.load(std::memory_order_acquire))
        {
            g_virtualClipHeld.store(false, std::memory_order_release);
        }
    }
}

bool BackgroundInputGuard::IsUnfocusedGuardActive() const {
    return IsUnfocusedGuardEffective();
}

bool BackgroundInputGuard::IsPersistentUnfocusedGuardActive() const {
    return g_unfocusedGuard.load(std::memory_order_acquire);
}

void BackgroundInputGuard::Shutdown() {
    g_active.store(false, std::memory_order_release);
    g_unfocusedGuard.store(false, std::memory_order_release);
    g_sessionUnfocusedGuard.store(false, std::memory_order_release);
    g_virtualClipHeld.store(false, std::memory_order_release);
    g_realClipHeldBySelf.store(false, std::memory_order_release);

    for (int i = 0; i < 100 && g_inFlight.load(std::memory_order_acquire) != 0; ++i) {
        Sleep(2);
    }

    AcquireSRWLockExclusive(&g_guardLock);
    std::vector<PatchedIatSlot> retained;
    bool apiRetained[kApiCount]{};
    for (auto it = g_slots.rbegin(); it != g_slots.rend(); ++it) {
        if (!it->slotAddr || !it->origFn || !it->ourThunk) continue;
        // Preserve third-party chains: only restore if the slot still points directly to our thunk!
        if (*it->slotAddr != it->ourThunk) {
            retained.push_back(*it);
            apiRetained[static_cast<size_t>(it->kind)] = true;
            continue;
        }
        bool restored = false;
        DWORD oldProt = 0;
        if (VirtualProtect(it->slotAddr, sizeof(void*), PAGE_READWRITE, &oldProt)) {
            restored = (InterlockedCompareExchangePointer(it->slotAddr, it->origFn, it->ourThunk) == it->ourThunk);
            DWORD dummy = 0;
            VirtualProtect(it->slotAddr, sizeof(void*), oldProt, &dummy);
        }
        if (!restored) {
            retained.push_back(*it);
            apiRetained[static_cast<size_t>(it->kind)] = true;
        }
    }
    g_slots = std::move(retained);
    for (size_t i = 0; i < kApiCount; ++i) {
        g_apiInstalled[i] = apiRetained[i];
    }
    g_installed = false;
    ReleaseSRWLockExclusive(&g_guardLock);
}

BackgroundInputSnapshot BackgroundInputGuard::GetSnapshot() const {
    BackgroundInputSnapshot snap{};
    snap.active                  = g_active.load(std::memory_order_acquire);
    snap.unfocusedGuardPersistent= g_unfocusedGuard.load(std::memory_order_acquire);
    snap.unfocusedGuardSession   = g_sessionUnfocusedGuard.load(std::memory_order_acquire);
    snap.unfocusedGuardRequested = snap.unfocusedGuardPersistent || snap.unfocusedGuardSession;
    snap.unfocusedGuard          = snap.unfocusedGuardRequested;
    snap.blockedCursorMoves     = g_blockedCursorMoves.load(std::memory_order_relaxed);
    snap.blockedClipRequests    = g_blockedClipRequests.load(std::memory_order_relaxed);
    snap.blockedCaptureRequests = g_blockedCaptureRequests.load(std::memory_order_relaxed);
    snap.blockedMouseEvents     = g_blockedMouseEvents.load(std::memory_order_relaxed);
    snap.blockedOtherInputs     = g_blockedOtherInputs.load(std::memory_order_relaxed);
    snap.blockedFocusSteals     = g_blockedFocusSteals.load(std::memory_order_relaxed);

    AcquireSRWLockShared(&g_guardLock);
    for (size_t i = 0; i < kApiCount; ++i) {
        if (g_apiInstalled[i]) {
            snap.installed.emplace_back(ApiName(static_cast<InputApiKind>(i)));
        }
    }
    ReleaseSRWLockShared(&g_guardLock);
    snap.coverage                = snap.installed.empty() ? "none" : "partial";
    snap.activeEffective         = snap.active && !snap.installed.empty();
    snap.unfocusedGuardEffective = snap.unfocusedGuardRequested && !snap.installed.empty();
    return snap;
}

std::string BackgroundInputGuard::BuildStatusJson() const {
    const BackgroundInputSnapshot s = GetSnapshot();
    std::ostringstream oss;
    // Keep `"active"` as the first field for strict backward compatibility with existing consumers.
    oss << "{\"active\":" << (s.active ? "true" : "false")
        << ",\"active_effective\":" << (s.activeEffective ? "true" : "false")
        << ",\"unfocused_guard\":" << (s.unfocusedGuard ? "true" : "false")
        << ",\"unfocused_guard_requested\":" << (s.unfocusedGuardRequested ? "true" : "false")
        << ",\"unfocused_guard_effective\":" << (s.unfocusedGuardEffective ? "true" : "false")
        << ",\"unfocused_guard_persistent\":" << (s.unfocusedGuardPersistent ? "true" : "false")
        << ",\"unfocused_guard_session\":" << (s.unfocusedGuardSession ? "true" : "false")
        << ",\"scope\":\"" << s.scope << "\""
        << ",\"installed\":[";
    for (size_t i = 0; i < s.installed.size(); ++i) {
        if (i > 0) oss << ",";
        oss << "\"" << s.installed[i] << "\"";
    }
    oss << "],\"blocked_cursor_moves\":" << s.blockedCursorMoves
        << ",\"blocked_clip_requests\":" << s.blockedClipRequests
        << ",\"blocked_capture_requests\":" << s.blockedCaptureRequests
        << ",\"blocked_mouse_events\":" << s.blockedMouseEvents
        << ",\"blocked_other_inputs\":" << s.blockedOtherInputs
        << ",\"blocked_focus_steals\":" << s.blockedFocusSteals
        << ",\"coverage\":\"" << s.coverage << "\"}";
    return oss.str();
}

} // namespace uecap

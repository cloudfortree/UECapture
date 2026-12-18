#pragma once

#include <windows.h>
#include <stdint.h>
#include <atomic>
#include <mutex>
#include <string>

namespace uecap {

class LaunchWindowScope {
public:
    LaunchWindowScope();
    ~LaunchWindowScope();
private:
    HWINEVENTHOOK m_watch = nullptr;
    bool m_pending = false;
    bool m_pendingUnfocused = false;
};

struct WindowStatus {
    bool        found         = false;
    bool        actionOk      = true;
    bool        modifiedAny   = false;
    bool        zorderApplied = false;
    bool        stickyBottom  = false;
    bool        cloaked       = false;
    uint64_t    hwnd          = 0;
    bool        visible    = false;
    bool        iconic     = false;
    bool        foreground = false;
    int         width      = 0;
    int         height     = 0;
    std::string className;
    std::string title;
    std::string appliedMode = "keep";
};

// Window control is opt-in. In background mode, DWM hides the surface without
// changing its client area, region, layered attributes or swap-chain visibility.
//   - "keep" / "query": inspect window state only without touching visibility or z-order.
//   - "unocclude_noactivate": un-minimize / show hidden game window via `SW_SHOWNOACTIVATE` without stealing focus.
//   - "unocclude_bottom": un-minimize without activation and lower the window.
//     Sticky requests additionally protect against later shows and activation.
//   - "restore": disarm sticky-bottom and restore pre-session iconic/hidden/z-order state if modified in this process.
class WindowGuard {
public:
    WindowStatus Query(HWND preferredSwapChainHwnd = nullptr, uint32_t pid = 0) const;
    WindowStatus ApplyMode(
        const std::string& mode,
        HWND preferredSwapChainHwnd = nullptr,
        bool forceEvenIfForeground = false,
        bool enableStickyBottom = false,
        HWND restoreForegroundHwnd = nullptr,
        bool includeSiblingWindows = false,
        bool disarmStickyOnKeep = false);

    bool IsStickyBottomActive() const { return m_stickyBottomActive.load(std::memory_order_acquire); }
    bool HasSavedState() const { return m_hasSavedStateAtomic.load(std::memory_order_acquire); }
    bool HasChangedZOrder() const { return m_changedZOrderAtomic.load(std::memory_order_acquire); }
    WindowStatus RollbackSessionOverlay(bool disarmSticky, bool undoZOrderIfAdded);
    void Initialize();
    void UpdateEventHookOnWorker(bool shutdown = false);
    bool DisarmStickyBottom();
    // Non-blocking (cross-thread `SWP_ASYNCWINDOWPOS`) periodic & post-resize enforcement while sticky-bottom is armed.
    // Returns true if any target window was re-pushed or yielded foreground.
    bool MaintainStickyBottom(HWND preferredSwapChainHwnd = nullptr, bool forceNow = false);

private:
    HWND ResolveTargetWindow(HWND preferredHwnd, uint32_t pid) const;

    bool DisarmLocked(bool lowerMaskedBeforeUnmask = false);
    std::mutex            m_operations;
    HWND                  m_savedHwnd             = nullptr;
    bool                  m_hasSavedState         = false;
    std::atomic<bool>     m_hasSavedStateAtomic{ false };
    bool                  m_savedFromBackground   = false;
    bool                  m_launchedInBackground  = false;
    HWND                  m_precedingWindow       = nullptr;
    bool                  m_wasTopmost            = false;
    bool                  m_changedZOrder         = false;
    std::atomic<bool>     m_changedZOrderAtomic{ false };
    bool                  m_wasIconic             = false;
    bool                  m_wasVisible            = true;

    std::atomic<bool>     m_stickyBottomActive{ false };
    HWND                  m_stickyPreferredHwnd   = nullptr;
    HWND                  m_stickyRestoreFgHwnd   = nullptr;
    bool                  m_stickyIncludeSiblings = false;
    uint64_t              m_stickyLastCheckMs     = 0;
    HWINEVENTHOOK         m_windowEvents          = nullptr; // worker thread only
};

} // namespace uecap

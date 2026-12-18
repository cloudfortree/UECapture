#pragma once

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace uecap {

struct MonitorInfoEntry {
    std::string id;                 // Stable-within-topology id, e.g. "m1", "m2"
    std::string device;             // e.g. "\\.\DISPLAY1"
    bool        primary      = false;
    bool        active       = true;
    RECT        rect         {};    // Process-coordinate virtual desktop rect
    uint32_t    physicalW    = 0;   // Physical display mode width (EnumDisplaySettingsExW)
    uint32_t    physicalH    = 0;   // Physical display mode height (EnumDisplaySettingsExW)
    uint32_t    refreshHz    = 0;
    uint32_t    dpi          = 96;
    bool        hdrActive    = false;
};

struct WindowSessionSnapshot {
    bool        active         = false;
    bool        modified       = false;
    bool        lockArmed      = false;
    bool        restorePending = false;
    bool        usedPopupFallback = false;
    uint32_t    targetW        = 0;
    uint32_t    targetH        = 0;
    uint32_t    clientW        = 0;
    uint32_t    clientH        = 0;
    uint32_t    dpi            = 96;
    std::string route          = "unchanged"; // "already_matched" | "secondary_monitor" | "oversized_windowed" | "unchanged"
    std::string requestedMonitorId;
    std::string monitorId;
    bool        monitorVerified = true;
    bool        monitorMatched  = true;
    bool        usedUserTakeover = false;
    uint64_t    sizeOverrides  = 0;
    uint64_t    styleOverrides = 0;
    std::string lastError;
};

struct WindowRestoreOverride {
    bool     preserveUserGeometry = false;
    uint32_t userClientW          = 0;
    uint32_t userClientH          = 0;
    int32_t  userWindowMode       = -1; // 0=f, 1=wf, 2=w
};

// Manages per-session oversized windowed / monitor routing (`Stage B3` / Phase 1.2):
// - Executes window inspection, WM_GETMINMAXINFO minimal relax, on-demand WS_POPUP fallback,
//   WM_WINDOWPOSCHANGING session lock, and full style/geometry restoration strictly on the window's owning GUI thread.
// - Never adds WS_EX_TRANSPARENT, never calls ChangeDisplaySettings, and never links comctl32/shcore/dxgi statically.
class CaptureWindowSession {
public:
    CaptureWindowSession() = default;
    ~CaptureWindowSession();

    static std::vector<MonitorInfoEntry> EnumerateMonitors();
    static std::string BuildMonitorsJson();
    static bool PrevalidateMonitorTarget(HWND targetHwnd, const std::string& monitorTarget, std::string& outError);

    // Begin window size/monitor routing for an active capture session.
    // Must be called OUTSIDE `CaptureManager::m_ctrlLock` (uses SendMessageTimeoutW to GUI thread).
    // When `deferResize` is true, validates the target monitor/window and installs the minimal
    // WM_GETMINMAXINFO relax hook without moving/resizing the HWND yet; call `ApplyPendingResize()`
    // on the GameThread right after snapshotting `UGameUserSettings` and `r.SetRes`.
    bool BeginSession(
        HWND               targetHwnd,
        uint32_t           targetW,
        uint32_t           targetH,
        const std::string& monitorTarget, // "auto" | "current" | "<id>" | "\\.\DISPLAYx"
        bool               isBackground,
        uint32_t           liveSwapChainW,
        uint32_t           liveSwapChainH,
        std::string&       outError,
        bool               deferResize = false);

    // Executes a resize deferred by `BeginSession(..., deferResize=true)` (non-blocking if teardown holds `opMu`).
    bool HasPendingResize() const;
    bool ApplyPendingResize(std::string& outError);

    // Step 1 of stop restore: release WM_WINDOWPOSCHANGING size lock so engine/GUS restore can resize freely.
    void DisarmSizeLock();

    // Step 2 of stop restore: unconditionally restore original window style/geometry/position and remove subclass,
    // unless `overrideRestore->preserveUserGeometry` is set (user selected a third resolution mid-session).
    // Must be called OUTSIDE `CaptureManager::m_ctrlLock`.
    bool EndSession(const WindowRestoreOverride* overrideRestore = nullptr);

    // Returns true when the calling thread owns the tracked session HWND.
    bool IsWindowOwnerCurrentThread() const;
    HWND GetTrackedHwnd() const;

    // Prevents cross-thread EndSession() from blocking on SendMessageTimeoutW while the window
    // owner thread is waiting for unload drain (the owner thread restores directly afterward).
    void SetDeferCrossThreadEndSession(bool defer);

    // Best-effort check whether an active session owns a modified window still awaiting restore.
    bool HasActiveModification() const;

    WindowSessionSnapshot GetSnapshot() const;
};

} // namespace uecap

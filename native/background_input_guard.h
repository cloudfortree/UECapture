#pragma once

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace uecap {

struct BackgroundInputSnapshot {
    bool                     active                  = false;
    bool                     activeEffective         = false;
    bool                     unfocusedGuard          = false;
    bool                     unfocusedGuardRequested = false;
    bool                     unfocusedGuardEffective = false;
    bool                     unfocusedGuardPersistent= false;
    bool                     unfocusedGuardSession   = false;
    std::string              scope                   = "main_module_imports";
    std::vector<std::string> installed;
    uint64_t                 blockedCursorMoves      = 0;
    uint64_t                 blockedClipRequests     = 0;
    uint64_t                 blockedCaptureRequests  = 0;
    uint64_t                 blockedMouseEvents      = 0;
    uint64_t                 blockedOtherInputs      = 0;
    uint64_t                 blockedFocusSteals      = 0;
    std::string              coverage                = "none";
};

// Main-module IAT background & unfocused input/focus-steal isolation (`Stage B1` / Phase 1.3).
// - Patches ONLY the host main executable's static import table (never global `win32u` inline detours)
//   so Steam Overlay / RTSS / Streamline stacks remain collision-free.
// - Strict background mode (`SetActive(true)`): unconditionally isolates input under cloaked background launch
//   or sticky-bottom mode.
// - Unfocused guard mode (`SetUnfocusedGuard(true)` / `SetSessionUnfocusedGuard(true)`): when the game window
//   is NOT foreground (`!IsSelfForeground()`), blocks cursor-lock / capture / focus-steal / activating show calls,
//   while passing 100% through cleanly whenever the user switches INTO the game (`IsSelfForeground() == true`).
// - Preserves third-party chained IAT slots on unload and tracks `ClipCursor(NULL)` ownership safely.
class BackgroundInputGuard {
public:
    static BackgroundInputGuard& Instance();

    // Arm/disarm strict background isolation. First arm installs main-module IAT hooks lazily.
    void SetActive(bool active);
    bool IsActive() const;

    // Arm/disarm persistent unfocused input + focus-steal guard (boot env `UECAP_UNFOCUSED_GUARD=1` or RPC).
    void SetUnfocusedGuard(bool enabled);
    // Arm/disarm session-scoped unfocused guard (auto-armed during active recording sessions).
    void SetSessionUnfocusedGuard(bool enabled);
    bool IsUnfocusedGuardActive() const;
    bool IsPersistentUnfocusedGuardActive() const;

    // Drain in-flight calls and restore only IAT slots still pointing to this guard's thunks.
    void Shutdown();

    BackgroundInputSnapshot GetSnapshot() const;
    std::string BuildStatusJson() const;

private:
    BackgroundInputGuard() = default;
    ~BackgroundInputGuard() = default;

    void EnsureInstalledLocked();
};

} // namespace uecap

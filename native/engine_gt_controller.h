#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace uecap {

// Refcounted Win32 manual-reset event shared between off-GT unload waiters and GT `SyncAtomicFlags()`
// so `CloseHandle` can never race with an in-flight `SetEvent`.
struct RestoreIdleSignal {
    void* hEvt = nullptr;
    RestoreIdleSignal();
    ~RestoreIdleSignal();
    RestoreIdleSignal(const RestoreIdleSignal&)            = delete;
    RestoreIdleSignal& operator=(const RestoreIdleSignal&) = delete;
};

// Serial-validated weak UE object handle backed by UE4SS `RC::Unreal::FWeakObjectPtr` (`int32 index + int32 serial`),
// with zero-serial GUObjectArray slot fallback for permanent/zero-serial UObjects so we NEVER trigger
// `FWeakObjectPtr::operator= -> AllocateSerialNumber` crashes on UE5.5 (#201ceabf).
struct WeakObjectHandle {
    int32_t      objectIndex        = -1;
    int32_t      objectSerialNumber = 0;
    void*        zeroSerialRawObj   = nullptr;
    std::wstring zeroSerialFullName;

    bool IsNull() const {
        return objectIndex < 0 && objectSerialNumber == 0 && zeroSerialRawObj == nullptr;
    }
    bool operator==(const WeakObjectHandle& o) const {
        return objectIndex == o.objectIndex &&
               objectSerialNumber == o.objectSerialNumber &&
               zeroSerialRawObj == o.zeroSerialRawObj &&
               (zeroSerialRawObj == nullptr || zeroSerialFullName == o.zeroSerialFullName);
    }
    bool operator!=(const WeakObjectHandle& o) const { return !(*this == o); }
};

struct AsciiCaseLess {
    bool operator()(const std::string& a, const std::string& b) const noexcept {
        const size_t n = (a.size() < b.size()) ? a.size() : b.size();
        for (size_t i = 0; i < n; ++i) {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
            if (ca != cb) return ca < cb;
        }
        return a.size() < b.size();
    }
};

using CvarDoubleMap = std::map<std::string, double, AsciiCaseLess>;

class CaptureManager;

// Minimal host status snapshot fed directly from CaptureManager in-memory (no JSON regex roundtrip!).
struct LiveCaptureStatusSnapshot {
    uint64_t    sessionId           = 0;
    std::string state;              // "idle" | "starting" | "recording" | "draining" | "completed" | "failed"
    uint32_t    swapchainWidth      = 0;
    uint32_t    swapchainHeight     = 0;
    std::string swapchainFormat;    // e.g. "B8G8R8A8_UNORM", "R10G10B10A2_UNORM", "R16G16B16A16_FLOAT"
    int         swapchainColorSpace = 0;
    bool        swapchainColorSpaceExplicit = false;
    bool        hw10Bit             = true;
    bool        uavBgra8            = true;
    double      vramMib             = 0.0;
    double      vramBudgetMib       = 0.0;
    double      vramUsageMib        = 0.0;
};

struct GtWorkItem {
    enum class Action : uint8_t {
        Apply          = 1,
        ProbeHdr       = 2,
        Restore        = 3,
        SyncGusDisplay = 4
    };
    Action                             action      = Action::Restore;
    uint64_t                           sessionId   = 0;
    uint64_t                           worldGen    = 0;
    std::string                        optionsJson; // For Apply: normalized engine_capture_options JSON (with _zc_hints)
    std::shared_ptr<RestoreIdleSignal> doneSignal;  // Optional completion signal (e.g. post-EndSession SyncGusDisplay)
};

// In-memory `UGameUserSettings` display/menu snapshot captured BEFORE any temporary window/resolution
// change so deferred `UGameEngine::OnViewportResized` writes in `EWindowMode::Windowed` (which
// `UGameEngine::PreExit()` later flushes via `SaveSettings()`) can never persist to `GameUserSettings.ini`.
struct GusDisplaySnapshot {
    static constexpr size_t kIntFieldCount = 14;
    struct IntField {
        const wchar_t* name  = nullptr;
        int32_t        value = 0;
        bool           saved = false;
    };
    bool     valid     = false;
    int32_t  resX      = 0;
    int32_t  resY      = 0;
    int32_t  mode      = -1; // 0=f, 1=wf, 2=w
    IntField fields[kIntFieldCount]{};
    bool     haveHdr   = false;
    bool     hdr       = false;
    bool     haveScale = false;
    double   scale     = 0.0;
    double   minScale  = 0.0;
    double   maxScale  = 0.0;
};

// Pure abstract GameThread-only Unreal reflection contract.
// Backed in production by verified UE4SS.dll dynamic exports (`Ue4ssReflectionApi`), and in C++ unit
// tests by an in-process mock or `mock_ue4ss_host.dll`.
class IEngineReflectionApi {
public:
    virtual ~IEngineReflectionApi() = default;

    virtual bool IsValidObject(void* obj) = 0;
    virtual WeakObjectHandle MakeWeak(void* obj) = 0;
    virtual void* ResolveWeak(WeakObjectHandle handle) = 0;
    virtual void* GetWorldOf(void* obj) = 0;
    virtual std::wstring GetFullName(void* obj) = 0;

    virtual void* FindGameEngine() = 0;
    virtual std::vector<void*> FindAllGameInstances() = 0;
    virtual std::vector<void*> FindAllPlayerControllers() = 0;
    virtual std::vector<void*> FindAllLevelSequenceActors() = 0;
    virtual std::vector<void*> FindAllMovieSceneSlomoTracks() = 0;
    virtual void* FindKismetSystemLibraryCdo() = 0;
    virtual void* FindGameplayStaticsCdo() = 0;
    virtual void* FindGameUserSettingsCdo() = 0;

    // UEngine fixed-frame-rate properties
    virtual bool ReadEngineFixedFrameRate(void* ge, bool& outUseFixed, double& outFixedFps) = 0;
    virtual bool WriteEngineFixedFrameRate(void* ge, bool useFixed, double fixedFps) = 0;

    // UKismetSystemLibrary helpers
    virtual std::optional<double> ReadCvarFloat(void* ksl, const std::wstring& name) = 0;
    virtual bool ReadCvarString(void* ksl, const std::wstring& name, std::string& outVal) {
        (void)ksl; (void)name; (void)outVal;
        return false;
    }
    virtual bool ExecuteConsoleCommand(void* ksl, void* worldCtx, const std::wstring& cmd, void* specificPc) = 0;
    virtual std::optional<int64_t> GetEngineFrameCount(void* ksl) = 0;

    // UGameplayStatics helpers
    virtual void* GetPlayerController0(void* gps, void* worldCtx) = 0;
    virtual void* GetLocalPlayer0Controller(void* gameInstance) = 0;
    virtual bool HasGetWorldDeltaSeconds(void* gps) = 0;
    virtual std::optional<double> GetWorldDeltaSeconds(void* gps, void* worldCtx, bool& outMethodUnavailable) = 0;
    virtual bool HasGetGlobalTimeDilation(void* gps) = 0;
    virtual std::optional<double> GetGlobalTimeDilation(void* gps, void* worldCtx) = 0;
    virtual bool SetGlobalTimeDilation(void* gps, void* worldCtx, double dilation) = 0;
    virtual std::optional<double> GetWorldTimeSeconds(void* gps, void* worldCtx) = 0;

    // UGameUserSettings display mode snapshot & non-resolution settings (`ECVF_SetByGameSetting`)
    virtual bool ReadOriginalResCmd(void* gusCdo, std::string& outResCmd) = 0;
    // Apply a normalized r.SetRes command without committing the user's menu settings.
    virtual bool ApplyResolutionViaGus(void* gusCdo, const std::string& normalizedCmd) = 0;
    // Snapshot/restore in-memory `UGameUserSettings` display/menu fields WITHOUT calling `Apply*` or `SaveSettings`.
    virtual bool SnapshotGusDisplaySettings(void* /*gusCdo*/, GusDisplaySnapshot& /*outSnap*/) { return false; }
    virtual bool RestoreGusDisplaySettings(void* /*gusCdo*/, const GusDisplaySnapshot& /*snap*/) { return false; }
    virtual bool ReadGameUserSettingCvar(void* gusCdo, const std::string& cvarName, double& outVal) {
        (void)gusCdo; (void)cvarName; (void)outVal;
        return false;
    }
    virtual bool WriteGameUserSettingCvar(
        void* ksl, void* worldCtx, void* activePc, void* gusCdo, const std::string& cvarName, double val)
    {
        (void)ksl; (void)worldCtx; (void)activePc; (void)gusCdo; (void)cvarName; (void)val;
        return false;
    }

    // HUD / CameraFade / LevelSequenceActor CameraCuts
    virtual void* GetPlayerHud(void* pc) = 0;
    virtual bool ReadHudShowFlag(void* hud, bool& outShowHud) = 0;
    virtual bool WriteHudShowFlag(void* hud, bool showHud) = 0;
    virtual bool CheckCameraFadeNotActive(void* pc, bool& outCameraMgrPresent, bool& outFadingActive) = 0;
    virtual bool HasStopCameraFadeFunction(void* pc) {
        (void)pc;
        return false;
    }
    virtual bool ForceClearCameraFade(void* pc, struct CameraFadeSnapshot& outSnap) {
        (void)pc;
        (void)outSnap;
        return false;
    }
    virtual bool RestoreCameraFade(const struct CameraFadeSnapshot& snap) {
        (void)snap;
        return true;
    }
    virtual void* GetSequencePlayer(void* levelSeqActor) = 0;
    virtual bool ReadCameraCutsDisabled(void* seqPlayer, bool& outDisabled) = 0;
    virtual bool WriteCameraCutsDisabled(void* seqPlayer, bool disabled) = 0;
};

struct CameraFadeSnapshot {
    WeakObjectHandle cameraManager{};
    bool             hadState              = false;
    bool             hasEnableFading       = false;
    bool             bEnableFading         = false;
    bool             hasFadeAmount         = false;
    double           fadeAmount            = 0.0;
    bool             hasFadeTimeRem        = false;
    double           fadeTimeRemaining     = 0.0;
    bool             hasHoldFade           = false;
    bool             bHoldFade             = false;
    bool             invokedStopCameraFade = false;
};

enum class CameraFadeMode : uint8_t {
    None = 0,
    AssertNotFading,
    ForceClear,
};

// Callback interface between EngineGtController and CaptureManager (keeps EngineGtController unit-testable too).
class ICaptureHostSink {
public:
    virtual ~ICaptureHostSink() = default;
    virtual void NotifyGameTick() = 0;
    virtual bool HasActiveCaptureSession() const { return true; }
    virtual LiveCaptureStatusSnapshot QueryLiveStatus() = 0;
    // Lightweight session/state probe without DXGI VRAM budget queries (`PERF-06`).
    virtual bool IsSessionStarting(uint64_t sessionId) {
        const LiveCaptureStatusSnapshot st = QueryLiveStatus();
        return st.state == "starting" && st.sessionId == sessionId;
    }
    virtual bool SubmitEngineAck(uint64_t sessionId, bool applied, const std::string& error, const std::string& detectedColorSpace) = 0;
    virtual uint64_t AllocateCrossModuleApplySeq() { return 0; }
    virtual bool BeforeEngineRestoreOnGameThread(uint64_t /*sessionId*/) { return true; }
    virtual bool HasPendingWindowResize(uint64_t /*sessionId*/) const { return false; }
    virtual bool GetPendingWindowResizeSize(uint64_t /*sessionId*/, uint32_t& /*outW*/, uint32_t& /*outH*/) const { return false; }
    virtual bool ApplyPendingWindowResizeOnGameThread(uint64_t /*sessionId*/, std::string& /*outErr*/) { return true; }
    virtual bool TryHandoffCameraCutToNewerLayer(
        const WeakObjectHandle& /*seqPlayer*/, uint64_t /*engApplySeq*/, bool /*origWasDisabled*/)
    {
        return false;
    }
};

// Pure C++ port of the entire `ue_capture_client.lua` GameThread state machine:
//   - Zero Lua VM, zero disk `gt_work.json` / `inline_cmd.json` roundtrips;
//   - Strict cross-frame verification (never verifies on apply tick; verifies GetWorldDeltaSeconds on next confirmed GT frame);
//   - Frame-stamp deduplication (prefers UKismetSystemLibrary::GetFrameCount across same-frame map travel,
//     falls back to world-scoped GetRealTimeSeconds/GetUnpausedTimeSeconds/GetTimeSeconds with UWorld* identity re-anchoring,
//     and 250ms frozen-clock drain without inflating game_ticks or verifying);
//   - Full 5 profiles, UE4 optional Lumen skipping, vendor upscaler clamping tolerance vs strict_cvars,
//     unbypassable frame-gen off verification, continuous arbitrary-VRAM PoolSize scaling, 4-tick VRAM eviction settle,
//     plain-start UC-2 HDR probe, and session-isolated deferred rollback.
class EngineGtController {
public:
    EngineGtController() = default;

    void Attach(IEngineReflectionApi* refl, ICaptureHostSink* sink);
    void Detach(IEngineReflectionApi* expectedOwner = nullptr);
    // Detaches reflection on Mod unload while preserving any un-restored engine baseline in `m_deferredRestore`
    // so a subsequent hot-reload drains the original engine settings as soon as a live UWorld returns.
    void OnReflectionDetaching(IEngineReflectionApi* expectedOwner = nullptr);

    // Thread-safe queue entrypoint called from CaptureManager (Pipe thread / Worker thread).
    void EnqueueWork(GtWorkItem item);
    void ClearPendingWorkForSession(uint64_t sessionId);
    static bool ValidateOptionsJson(const std::string& json, std::string* outErr = nullptr);

    // Must ONLY be called on GameThread!
    // `authoritativeFrameTick == true` for EngineTickPre / GameViewportClientTickPre;
    // `authoritativeFrameTick == false` for ProcessEventPre fallback (requires confirmed frame-stamp advance).
    // Returns true when an authoritative frame tick or confirmed frame-stamp advance occurred.
    bool OnGameThreadCallback(bool authoritativeFrameTick, double nowClockSec);
    uint64_t GetActiveApplySeq() const {
        return m_hasSavedState ? m_savedState.applySeq : (m_hasDeferredRestore ? m_deferredRestore.applySeq : 0);
    }
    uint64_t GetCameraCutApplySeqForPlayerOnGt(const WeakObjectHandle& seqPlayer, uint64_t afterSeq) const;
    bool HandoffCameraCutsFromOlderLayerOnGt(
        const WeakObjectHandle& seqPlayer, uint64_t camApplySeq, bool origWasDisabled);

    // Synchronous GameThread-only restore (safe on `uninstall_mod` when called on GameThread).
    bool RestoreEngineStateSyncOnGameThread();
    // Safe unload restore entry on GameThread: if called re-entrantly from inside an active
    // `OnGameThreadCallback` / `RestoreEngineStateSyncOnGameThread` reflection call, schedules the
    // restore to run cleanly once the outermost GT controller operation unwinds (zero iterator UAF!).
    bool RequestOrRunUnloadRestoreOnGameThread();
    bool IsGtOperationActive() const { return m_gtOpDepth > 0; }

    // Resets internal handshake/frame-stamp state on mod unload / test isolation (caller must ensure GT is drained!).
    void ResetAllState();

    // Thread-safe atomic snapshots (safe to read from Pipe/Uninstall threads without touching GT-only fields!).
    uint64_t GetCurrentWorldGeneration() const { return m_worldGenAtomic.load(std::memory_order_acquire); }
    bool HasSavedOrDeferredState() const {
        return m_hasSavedOrDeferredAtomic.load(std::memory_order_acquire) ||
               m_pendingSyncGusCount.load(std::memory_order_acquire) > 0u;
    }
    bool HasPostRestoreGusGuard() const { return m_hasPostRestoreGusGuardAtomic.load(std::memory_order_acquire); }
    struct UserDisplayTakeover {
        bool     active    = false;
        uint32_t resX      = 0;
        uint32_t resY      = 0;
        int32_t  mode      = -1; // 0=f, 1=wf, 2=w
        uint64_t sessionId = 0;
    };
    UserDisplayTakeover ConsumeUserDisplayTakeover(uint64_t sessionId = 0);
    bool IsOneFrameThreadLagZeroVerified(uint64_t sessionId) const {
        return m_oneFrameLagZeroVerifiedAtomic.load(std::memory_order_acquire) &&
               (sessionId == 0 || m_oneFrameLagVerifiedSidAtomic.load(std::memory_order_acquire) == sessionId);
    }
    std::shared_ptr<RestoreIdleSignal> ArmRestoreIdleSignal();
    void ClearRestoreIdleSignal(const std::shared_ptr<RestoreIdleSignal>& sig);

private:
    struct SavedCameraCut {
        WeakObjectHandle player{};
        bool             wasDisabled = false;
    };

    enum class ResolutionRoute { Console, UnverifiedConsole, GameSettings };

    struct EngineOverrideState {
        uint64_t                    applySeq            = 0;
        bool                        hadGe               = false;
        bool                        bUseFixedFrameRate  = false;
        double                      fixedFrameRate      = 60.0;
        bool                        hadTimeDilation     = false;
        WeakObjectHandle            timeDilationWorld{};
        double                      origTimeDilation    = 1.0;
        CvarDoubleMap               origCvars;
        CvarDoubleMap               origGusCvars;
        std::vector<SavedCameraCut> origCameraCuts;
        std::string                 origResCmd;
        std::string                 activeSetResCmd;
        int                         tempWinW        = 0;
        int                         tempWinH        = 0;
        int                         origWinW        = 0;
        int                         origWinH        = 0;
        ResolutionRoute             resolutionRoute = ResolutionRoute::Console;
        GusDisplaySnapshot          origGusDisplay{};
        WeakObjectHandle            hud{};
        bool                        wasHudVisible       = true;
        CameraFadeSnapshot          cameraFade{};

        bool HasPending() const {
            return hadGe || hadTimeDilation || !origCvars.empty() || !origResCmd.empty() ||
                   origGusDisplay.valid || !origCameraCuts.empty() || !hud.IsNull() || cameraFade.hadState;
        }
    };

    struct ParsedEngineOptions {
        bool                        hasFixedFps         = false;
        double                      fixedFps            = 60.0;
        bool                        hasProfile          = false;
        std::string                 profile;
        std::string                 resCmd;
        bool                        hasSetRes4k         = false;
        bool                        setRes4k            = true;
        bool                        hasVsync            = false;
        double                      vsync               = 0.0;
        bool                        hasMaxFps           = false;
        double                      maxFps              = 0.0;
        bool                        hasUnfocusedFpsLimit= false;
        double                      unfocusedFpsLimit   = 0.0;
        bool                        hasScreenPercentage = false;
        double                      screenPercentage    = 100.0;
        bool                        hasDisableFrameGen  = false;
        bool                        disableFrameGen     = false;
        bool                        hasStrictCvars      = false;
        bool                        strictCvars         = false;
        bool                        hideHud             = false;
        CameraFadeMode              clearCameraFade     = CameraFadeMode::None;
        bool                        disableCameraCuts   = false;
        bool                        allowUnverifiedDelta= false;
        bool                        deterministicAudio  = false;
        uint32_t                    asyncResTimeoutMs   = 0; // Monotonic deadline for async source_size convergence (`Stage B3`)
        bool                        hasOneFrameThreadLag= false;
        double                      oneFrameThreadLag   = 0.0;
        std::string                 superRealtime;
        double                      superRealtimeMult   = 1.0;
        bool                        hasExplicitSuperRealtimeMult = false;
        CvarDoubleMap               cvars;
        CvarDoubleMap               optionalCvars;

        // Zero-Copy VRAM threshold hints (supplied by CaptureManager or explicit JSON)
        int         zcDownscale    = 1;
        bool        zcLowVram      = false;
        std::string zcQualityMode;
        std::string zcPreset;
        std::string zcRc;
        int         zcQp           = 18;
        std::string zcMultipass;
        int         zcSpatialAq    = -1;
        int         zcTemporalAq   = -1;
        std::string zcChroma       = "420";
        std::string zcCodec        = "hevc";
        bool        zcAllow10Bit   = true;
        bool        zcPreserveHdr10= false;
        std::string zcSourceCs;
        int         zcOutW         = 0;
        int         zcOutH         = 0;
    };

    struct ActiveVerification {
        ParsedEngineOptions         opts;
        WeakObjectHandle            ge{};
        WeakObjectHandle            worldCtx{};
        WeakObjectHandle            activePc{};
        double                      targetFps           = 60.0;
        double                      activeMult          = 1.0;
        bool                        slomoPresent        = false;
        std::string                 setResCmd;
        std::string                 detectedHdrCs;
        bool                        poolShrankSig       = false;
        bool                        oneFrameLagZeroVerified = false;
        CvarDoubleMap               expectedCvars;
    };

    enum class StampKind : uint8_t {
        None        = 0,
        EngineFrame = 1,
        WorldTime   = 2
    };

    bool HasLiveWorld(void* obj);
    void ResolveEngineAndController(void*& outGe, void*& outWorldCtx, void*& outActivePc);
    std::string DetectEngineHdrColorSpace(void* ksl, const LiveCaptureStatusSnapshot& st);
    double ComputeSafePoolSizeMib(void* ksl, const LiveCaptureStatusSnapshot& st, const std::string& setResCmd,
                                  double targetFrac, std::optional<double> explicitDesiredMib, bool allowGrowExisting);
    bool IsLiveVramHeadroomTight(const LiveCaptureStatusSnapshot& st, const std::string& setResCmd);

    static bool ParseOptionsJson(const std::string& json, ParsedEngineOptions& outOpts);
    static bool ShouldEnforceFrameGenOff(const ParsedEngineOptions& opts);
    static bool ValidateStaticOptions(const ParsedEngineOptions& opts, std::string& outErr);
    bool ApplyDisplayMode(void* ksl, void* worldCtx, void* pc, EngineOverrideState& state, bool restoring);
    bool PrepareDeterministicOnGameThread(const ParsedEngineOptions& opts, ActiveVerification& outVerify,
                                          bool& outTransientWorldUnavailable, std::string& outErr);
    bool VerifyActiveHandshake(int verifyTick, std::string& outReason);
    bool FlushDeferredRestore();
    void ResetPendingHandshakeState();

    std::optional<int64_t> ReadEngineFrameCount();
    bool QueryWorldFrameStamp(double& outStamp, StampKind& outKind, WeakObjectHandle& outWorldHandle,
                              bool useCache, const std::optional<int64_t>* sampledFrame, double nowClockSec);
    bool EvaluateFrameStampAdvance(double stamp, StampKind kind, WeakObjectHandle worldHandle, bool authoritativeFrameTick);
    void DispatchGtTick(bool isNewFrame);
    void ProcessQueuedWork(bool allowVerify);
    void MergeSavedIntoDeferredLockedOnGt();
    void RecordUserDisplayTakeover(uint64_t sessionId, const GusDisplaySnapshot& cur);
    void ClearUserDisplayTakeover();
    void ClearPostRestoreGusGuard();
    bool SweepPostRestoreGusGuardOnce();
    void PromotePostRestoreGusGuardToDeferredOnGt();
    void DrainPendingSyncGusOnGt();
    void SyncAtomicFlags();

    struct ScopedGtOpDepth {
        EngineGtController& ctrl;
        explicit ScopedGtOpDepth(EngineGtController& c) : ctrl(c) { ++ctrl.m_gtOpDepth; }
        ~ScopedGtOpDepth();
        ScopedGtOpDepth(const ScopedGtOpDepth&)            = delete;
        ScopedGtOpDepth& operator=(const ScopedGtOpDepth&) = delete;
    };

    IEngineReflectionApi* m_refl = nullptr;
    ICaptureHostSink*     m_sink = nullptr;

    std::mutex                                      m_queueMu;
    std::deque<GtWorkItem>                          m_workQueue;
    std::vector<std::shared_ptr<RestoreIdleSignal>> m_restoreSignals;
    UserDisplayTakeover                             m_userDisplayTakeover{};
    uint64_t                                        m_activeRestoreSessionId = 0;
    std::atomic<bool>                  m_forceImmediateDrain{ false };
    std::atomic<bool>                  m_hasQueuedWorkAtomic{ false };
    std::atomic<uint32_t>              m_pendingSyncGusCount{ 0 };
    std::atomic<bool>                  m_hasSavedOrDeferredAtomic{ false };
    std::atomic<bool>                  m_hasPostRestoreGusGuardAtomic{ false };
    std::atomic<uint64_t>              m_worldGenAtomic{ 1 };
    std::atomic<bool>                  m_oneFrameLagZeroVerifiedAtomic{ false };
    std::atomic<uint64_t>              m_oneFrameLagVerifiedSidAtomic{ 0 };

    // GameThread-only state
    bool                  m_hasSavedState      = false;
    EngineOverrideState   m_savedState{};
    bool                  m_hasDeferredRestore = false;
    EngineOverrideState   m_deferredRestore{};

    struct PostRestoreGusGuard {
        GusDisplaySnapshot snap{};
        int32_t            tempW          = 0;
        int32_t            tempH          = 0;
        int32_t            origW          = 0;
        int32_t            origH          = 0;
        int                remainingTicks = 0;
        uint64_t           deadlineMs     = 0;
        bool               lastWriteOk    = true;
    } m_postRestoreGusGuard{};

    uint64_t              m_appliedSession     = 0;
    bool                  m_hasPendingApply    = false;
    ParsedEngineOptions   m_pendingApplyOpts{};
    int                   m_pendingApplyTicks  = 0;

    bool                  m_hasPendingVerify   = false;
    ActiveVerification    m_activeVerify{};
    int                   m_pendingVerifyTicks = 0;
    uint64_t              m_verifyDeadlineMs   = 0;
    int                   m_skipConfirmTicks   = 0;
    std::string           m_lastVerifyReason;

    StampKind             m_lastStampKind      = StampKind::None;
    bool                  m_hasLastStamp       = false;
    double                m_lastStamp          = 0.0;
    WeakObjectHandle      m_lastStampWorld{};
    bool                  m_worldTravelAnchor  = false;
    double                m_lastStepClockSec   = -1000.0;
    uint64_t              m_worldGen           = 1;
    WeakObjectHandle      m_lastObservedWorld{};
    struct FrameContext {
        WeakObjectHandle engine, instance, worldCtx, activePc;
        // A valid GI can supply WorldTime during travel before a PC exists.
        WeakObjectHandle stampOnlyCtx;
        double retryAfter = 0.0;
        std::optional<int64_t> missingFrame;
    } m_frameContext;
    uint32_t              m_gtOpDepth                  = 0;
    bool                  m_deferredExitRestorePending = false;
    bool                  m_unloadAbortCurrentGtOp     = false;
};

} // namespace uecap

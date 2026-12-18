#pragma once

#include "engine_gt_controller.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace uecap {

struct ReflFieldDesc {
    std::wstring name;
    std::wstring className;
    int32_t      offset = 0;
    int32_t      size   = 0;
    int32_t      dim    = 1;
    uint64_t     flags  = 0;
    void*        prop   = nullptr;
};

struct RawStructInfo {
    int32_t                    structSize = 0;
    std::vector<ReflFieldDesc> fields;
};

// Pure abstract GameThread-only reflection contract for universal UE4/UE5 camera & sequencer control.
// Never assumes compile-time FVector/FRotator/FTransform sizes and never dereferences raw TObjectPtr.
class ICamSeqReflectionApi {
public:
    virtual ~ICamSeqReflectionApi() = default;

    virtual bool IsValidObject(void* obj) = 0;
    virtual WeakObjectHandle MakeWeak(void* obj) = 0;
    virtual void* ResolveWeak(WeakObjectHandle handle) = 0;
    virtual void* GetWorldOf(void* obj) = 0;
    virtual std::wstring GetObjectName(void* obj) = 0;
    virtual std::wstring GetObjectFullName(void* obj) = 0;
    virtual void* GetOuterObject(void* obj) = 0;
    virtual void* GetClassPrivate(void* obj) = 0;
    virtual std::vector<std::wstring> GetClassAndSuperNames(void* obj) = 0;

    virtual void* StaticFindObject(const wchar_t* fullPath) = 0;
    virtual void* FindFirstByClass(const wchar_t* shortClassName) = 0;
    virtual std::vector<void*> FindAllByClass(const wchar_t* shortClassName) = 0;
    virtual std::vector<void*> FindNamedCandidates(const wchar_t* cls, std::vector<std::wstring>& names) {
        auto objects = FindAllByClass(cls);
        names.clear();
        for (void* obj : objects) names.push_back(GetObjectFullName(obj));
        return objects;
    }
    virtual void* FindPlayerController0(void* world) = 0;
    virtual void* ResolveGameplayStaticsCdo() = 0;
    virtual double ReadWorldDeltaSecondsSec(void* world, double fallbackSec) = 0;

    virtual void* FindFunctionByName(void* objOrClass, const wchar_t* fnName) = 0;
    virtual bool InspectStructLayout(const wchar_t* scriptStructPath, RawStructInfo& outInfo) = 0;
    virtual bool InspectFunctionParams(void* uFn, uint16_t& outParmsSize, std::vector<ReflFieldDesc>& outParams) = 0;
    virtual bool FindPropertyDesc(void* obj, const wchar_t* propName, ReflFieldDesc& outDesc) = 0;

    virtual bool ReadBoolFromContainer(void* boolProp, const void* containerBase, bool& outVal) = 0;
    virtual bool WriteBoolInContainer(void* boolProp, void* containerBase, bool val) = 0;
    virtual void* ReadObjectFromAddr(void* objProp, const void* propAddr) = 0;
    virtual bool WriteObjectAtAddr(void* objProp, void* propAddr, void* objVal) = 0;

    virtual void* ReadObjectPropByName(void* obj, const wchar_t* propName) = 0;
    virtual bool WriteObjectPropByName(void* obj, const wchar_t* propName, void* val) = 0;
    virtual bool ReadBoolPropByName(void* obj, const wchar_t* propName, bool& outVal) = 0;
    virtual bool WriteBoolPropByName(void* obj, const wchar_t* propName, bool val) = 0;
    virtual bool ReadFloatOrDoublePropByName(void* obj, const wchar_t* propName, double& outVal) = 0;
    virtual bool WriteFloatOrDoublePropByName(void* obj, const wchar_t* propName, double val) = 0;
    virtual bool ReadInt32PropByName(void* obj, const wchar_t* propName, int32_t& outVal) = 0;
    virtual bool WriteInt32PropByName(void* obj, const wchar_t* propName, int32_t val) = 0;

    virtual bool WriteNameToBuffer(const wchar_t* name, void* dst, int32_t propSize) = 0;
    virtual bool ReadNameFromBuffer(const void* src, int32_t propSize, std::wstring& outName) = 0;
    virtual bool CallProcessEvent(void* obj, void* uFn, void* parms) = 0;
    virtual bool HasProcessEventPostHookSupport() const = 0;
};

// Host lifecycle callback interface so CameraSequencerController keeps zero idle PE hooks until armed.
class ICamSeqHookHost {
public:
    virtual ~ICamSeqHookHost() = default;
    // Must only be called synchronously when NOT inside a UE4SS callback (`tl_inUe4ssCallbackDepth == 0`).
    virtual bool EnsureCamSeqHooksRegistered() = 0;
    // Synchronizes ScriptHooks (RegisterHook/UnregisterHook) strictly inside a verified GT callback before RPC ack/start.
    virtual void SyncCamSeqScriptHooksOnGameThread() {}
    virtual bool HasRegisteredCamSeqHooks() const { return false; }
    // Signals off-callback Worker thread to unregister PE hooks once CameraSequencerController is idle.
    virtual void NotifyCamSeqHooksIdleChanged() = 0;
    // Invoked synchronously on GT during `restore_all` so EngineGT unwinds strictly between Session and Persistent CamSeq (cross-module LIFO).
    virtual void OnCamSeqRestoreAllExecuted() {}
    virtual uint64_t AllocateCrossModuleApplySeq() { return 0; }
    virtual uint64_t GetEngineGtActiveApplySeq() const { return 0; }
    virtual uint64_t GetEngineGtCameraCutApplySeqOnGt(
        const WeakObjectHandle& /*seqPlayer*/, uint64_t /*afterSeq*/) const
    {
        return 0;
    }
    virtual bool TryHandoffCameraCutToEngineGt(
        const WeakObjectHandle& /*seqPlayer*/, uint64_t /*camApplySeq*/, bool /*origWasDisabled*/)
    {
        return false;
    }
    virtual bool RestoreEngineGtSyncOnGameThread() { return true; }
    // Current world generation from EngineGtController (or external counter in unit tests).
    virtual uint64_t GetCurrentWorldGeneration() const = 0;
};

class CameraSequencerController {
public:
    enum class UndoScope : uint8_t {
        Session    = 1,
        Persistent = 2,
    };

    CameraSequencerController() = default;

    void Attach(ICamSeqReflectionApi* refl, ICamSeqHookHost* hookHost);
    void OnReflectionDetaching(ICamSeqReflectionApi* expectedOwner = nullptr, bool insideCallback = false);
    void Detach(ICamSeqReflectionApi* expectedOwner = nullptr);
    void ResetAllState();

    // Validates JSON configuration schema early (safe on Pipe thread).
    static bool ValidateSessionConfigsJson(
        const std::string& cameraCtlJson,
        const std::string& seqRangesJson,
        std::string&       outErr);

    // Pipe/Worker thread entrypoint for `"camera_ctl"`, `"sequence_ctl"`, `"trigger_timeline"`,
    // `"camera_status"`, `"restore_camera"`, and `"restore_all"`.
    // Supports `"wait_ms": 0` or `"async": true` for non-blocking queuing in single-threaded tests.
    std::string HandleRpcCommand(const std::string& op, const std::string& jsonReq);

    // Session lifecycle hooks driven by CaptureManager + EngineGtController handshake.
    void ArmPendingSession(uint64_t sessionId, const std::string& cameraCtlJson, const std::string& seqRangesJson);
    void CancelPendingSession(uint64_t sessionId);
    bool HasPendingSession(uint64_t sessionId) const;
    bool ApplyPendingSessionOnGameThread(uint64_t sessionId, uint64_t worldGen, std::string& outErr);
    void NotifyCaptureStartedOnGameThread(uint64_t sessionId);
    void NotifyCaptureStartedAsync(uint64_t sessionId);
    bool RequestRestoreScopeSync(UndoScope scope, uint64_t sessionId, uint32_t timeoutMs);
    bool RequestRestoreAllSync(uint32_t timeoutMs);
    bool RequestRestoreScopeOnGameThread(UndoScope scope, uint64_t sessionId);
    bool RequestOrRunUnloadRestoreOnGameThread();
    bool HandoffCameraCutsBaselineOnGt(
        const WeakObjectHandle& seqPlayer, uint64_t engApplySeq, bool origWasDisabled);
    bool IsGtOperationActive() const { return m_gtOpDepth > 0; }
    void SetDeferredExitRestoreContinuation(std::function<void()> cb);

    // Fast atomic queries for hooks & worker thread cleanup.
    bool HasActiveWork() const {
        return m_hasPendingCmds.load(std::memory_order_acquire) ||
               m_activeMask.load(std::memory_order_acquire) != 0 ||
               m_camArmed.load(std::memory_order_acquire) ||
               m_hasDeferredUndoAtomic.load(std::memory_order_acquire);
    }
    bool WantsPeHooks() const {
        return m_wantPeHooks.load(std::memory_order_acquire) ||
               m_hasPendingCmds.load(std::memory_order_acquire) ||
               m_executingGtCommands.load(std::memory_order_acquire) ||
               m_pendingSessionCount.load(std::memory_order_acquire) > 0 ||
               m_hookArmInFlight.load(std::memory_order_acquire) > 0;
    }
    void BeginHookArmScope() { m_hookArmInFlight.fetch_add(1, std::memory_order_acq_rel); }
    void EndHookArmScope() {
        uint32_t cur = m_hookArmInFlight.load(std::memory_order_acquire);
        while (cur > 0 && !m_hookArmInFlight.compare_exchange_weak(
                              cur, cur - 1, std::memory_order_acq_rel, std::memory_order_acquire))
        {}
    }
    bool HasPendingOrDeferredUndo() const {
        return m_hasPendingOrDeferredUndoAtomic.load(std::memory_order_acquire);
    }
    bool HasActiveOrPendingSessionUndo(uint64_t sessionId = 0) const;
    uint32_t GetActiveHookMask() const { return m_activeMask.load(std::memory_order_acquire); }

    // Called from UE4SS GameThread tick callbacks (never performs work if idle).
    void OnGameThreadTick(uint64_t worldGen, bool authoritativeFrameTick, double nowClockSec);

    // O(1) ProcessEvent & Blueprint ScriptHook Pre/Post handlers (ZERO string comparisons on non-matching calls!).
    void OnProcessEventPreFast(void* obj, void* uFn, void* parms);
    void OnProcessEventPostFast(void* obj, void* uFn, void* parms);
    void OnScriptFunctionPreFast(void* obj, void* uFn, void* parms);
    void OnScriptFunctionPostFast(void* obj, void* uFn, void* parms, void* resultPtr);

private:
    enum ActiveMaskBits : uint32_t {
        kMaskAntiCut              = 1u << 0,
        kMaskTriggerOnNewSeqPlay  = 1u << 1,
        kMaskAutoApplySeqRanges   = 1u << 2,
    };

    enum class CameraMode : uint8_t {
        Keep = 0,
        Restore,
        NativeSeq,
        Tripod,
        Wide,
        Fixed,
        Follow,
    };

    enum class YawMode : uint8_t {
        LockInitial = 0,
        FollowActor,
        LockOn,
    };

    enum class TriggerSource : uint8_t {
        Immediate = 0,
        OnCaptureStart,
        OnNewLevelSequencePlay,
        Manual,
    };

    enum class EaseKind : uint8_t {
        Linear = 0,
        InQuad,
        OutQuad,
        InOutQuad,
        InCubic,
        OutCubic,
        InOutCubic,
        Smoothstep,
        Smootherstep,
    };

    struct Vec3 {
        double x = 0.0;
        double y = 0.0;
        double z = 0.0;
    };

    struct Rot3 {
        double pitch = 0.0;
        double yaw   = 0.0;
        double roll  = 0.0;
    };

    struct CameraKeyframe {
        double   tSec          = 0.0;
        bool     hasOffset     = false;
        Vec3     offset{};
        bool     hasLocation   = false;
        Vec3     location{};
        bool     hasRotation   = false;
        Rot3     rotation{};
        bool     hasLookOffset = false;
        Vec3     lookAtOffset{};
        bool     hasFov        = false;
        double   fov           = 90.0;
        EaseKind ease          = EaseKind::Linear;
    };

    struct CameraSpec {
        CameraMode                  mode               = CameraMode::Keep;
        TriggerSource               trigger            = TriggerSource::Immediate;
        YawMode                     yawMode            = YawMode::FollowActor;
        bool                        relativeToTarget   = true;
        bool                        hasLocation        = false;
        Vec3                        location{};
        bool                        hasOffset          = false;
        Vec3                        offset{ -260.0, 0.0, 90.0 };
        bool                        hasRotation        = false;
        Rot3                        rotation{};
        Vec3                        lookAtOffset{ 0.0, 0.0, 60.0 };
        bool                        hasFov             = false;
        double                      fov                = 90.0;
        bool                        hasAspectRatio     = false;
        double                      aspectRatio        = 1.7777777778;
        bool                        hasConstrainAspect = false;
        bool                        constrainAspect    = false;
        double                      smoothHz           = 0.0;
        std::wstring                targetClass;
        std::wstring                targetActorName;
        std::wstring                socketName;
        std::string                 sequenceFilter;
        std::vector<CameraKeyframe> keyframes;
    };

    struct SeqRangeRule {
        std::string filter;
        int32_t     startFrame     = 0;
        int32_t     durationFrames = 0;
        bool        startPlayback  = false;
        bool        onNewPlay      = false;
    };

    struct VecLayout {
        bool    valid = false;
        bool    isDouble = false;
        int32_t offX = 0, offY = 4, offZ = 8;
        int32_t totalSize = 12;
    };

    struct RotLayout {
        bool    valid = false;
        bool    isDouble = false;
        int32_t offPitch = 0, offYaw = 4, offRoll = 8;
        int32_t totalSize = 12;
    };

    struct QuatLayout {
        bool    valid = false;
        bool    isDouble = false;
        int32_t offX = 0, offY = 4, offZ = 8, offW = 12;
        int32_t totalSize = 16;
    };

    struct TransformLayout {
        bool    valid = false;
        int32_t offRot = 0, offTrans = 16, offScale = 32;
        int32_t totalSize = 48;
    };

    struct StructLayoutCache {
        uint64_t        worldGen = 0;
        VecLayout       vec{};
        RotLayout       rot{};
        QuatLayout      quat{};
        TransformLayout transform{};

        bool    hasFrameNumber         = false;
        int32_t fnNumOffValue          = 0;
        int32_t fnNumSize              = 4;
        bool    hasFrameTime           = false;
        int32_t ftOffFrameNumber       = 0;
        int32_t ftOffSubFrame          = 4;
        int32_t ftSize                 = 8;
        bool    hasQualifiedFrameTime  = false;
        int32_t qftOffTime             = 0;
        int32_t qftOffRate             = 8;
        int32_t qftSize                = 16;

        bool    hasPlaybackParams      = false;
        int32_t ppOffFrame             = 0;
        bool    ppHasPosType           = false;
        int32_t ppOffPosType           = 0;
        int32_t ppSizePosType          = 1;
        bool    ppHasUpdateMethod      = false;
        int32_t ppOffUpdateMethod      = 0;
        int32_t ppSizeUpdateMethod     = 1;
        bool    ppHasHasJumped         = false;
        void*   ppHasJumpedProp        = nullptr;
        int32_t ppSize                 = 24;
    };

    struct FuncSigInfo {
        void*                      uFn       = nullptr;
        uint16_t                   parmsSize = 0;
        std::vector<ReflFieldDesc> params;
    };

    struct CachedFns {
        uint64_t worldGen = 0;
        bool cameraReady = false;
        bool rangesReady = false;
        void*    fnCreateLevelSequencePlayer      = nullptr;
        void*    fnSeqPlay                        = nullptr;
        void*    fnSeqPlayLooping                 = nullptr;
        void*    fnSeqPlayTo                      = nullptr;
        void*    fnSeqSetDisableCameraCuts        = nullptr;
        void*    fnSetViewTargetWithBlend         = nullptr;
        void*    fnGetViewTarget                  = nullptr;
        void*    fnBeginDeferredActorSpawn        = nullptr;
        void*    fnFinishSpawningActor            = nullptr;
        void*    fnK2SetActorLocationAndRotation  = nullptr;
        void*    fnK2GetActorLocation             = nullptr;
        void*    fnK2GetActorRotation             = nullptr;
        void*    fnK2DestroyActor                 = nullptr;
        void*    fnGetCameraComponent             = nullptr;
        void*    fnSetFieldOfView                 = nullptr;
        void*    fnDoesSocketExist                = nullptr;
        void*    fnGetSocketLocation              = nullptr;
        void*    fnSeqSetFrameRange               = nullptr;
        void*    fnSeqGetStartTime                = nullptr;
        void*    fnSeqGetCurrentTime              = nullptr;
        void*    fnSeqGetEndTime                  = nullptr;
        void*    fnSeqSetPlaybackPosition         = nullptr;
        void*    fnSeqGetSequence                 = nullptr;

        // Cached param offsets for zero-allocation O(1) hot-path Pre/Post checks
        int32_t  offVtNewViewTarget               = -1;
        void*    propVtNewViewTarget              = nullptr;
        int32_t  offVtBlendTime                   = -1;
        int32_t  sizeVtBlendTime                  = 4;
        int32_t  offVtBlendFunc                   = -1;
        int32_t  sizeVtBlendFunc                  = 1;
        int32_t  offVtBlendExp                    = -1;
        int32_t  sizeVtBlendExp                   = 4;
        void*    propVtLockOutgoing               = nullptr;
        void*    propDisableCutsBool              = nullptr;
        void*    propCreateSeqRet                 = nullptr;
        int32_t  offCreateSeqRet                  = -1;
        void*    propCreateSeqAsset               = nullptr;
        int32_t  offCreateSeqAsset                = -1;
        void*    propSeqGetSequenceRet            = nullptr;
        int32_t  offSeqGetSequenceRet             = -1;
        uint16_t seqGetSequenceParmsSize          = 0;

        // Cached SetFrameRange parameter schema (UE4 2-arg vs UE5 3-arg with SubFrames)
        uint16_t setRangeParmsSize                = 0;
        int32_t  offSetRangeStart                 = -1;
        int32_t  offSetRangeDuration              = -1;
        int32_t  offSetRangeSubFrames             = -1;
        int32_t  setRangeArgCount                 = 0;
    };

    enum class UndoKind : uint8_t {
        SpawnedCameraActor = 1,
        PlayerViewTarget,
        SequenceCameraCuts,
        SequenceFrameRange,
    };

    struct CreatedSeqEntry {
        WeakObjectHandle player{};
        std::wstring     matchName;
    };

    struct UndoEntry {
        UndoScope        scope              = UndoScope::Persistent;
        uint64_t         sessionId          = 0;
        uint64_t         applySeq           = 0;
        UndoKind         kind               = UndoKind::SequenceFrameRange;
        WeakObjectHandle target{};
        WeakObjectHandle auxObj{};
        WeakObjectHandle origPendingVt{};
        double           origBlendTimeToGo  = 0.0;
        float            origBlendTotalTime = 0.0f;
        bool             hasOrigBlendParams = false;
        uint8_t          origBlendFunc      = 0;
        float            origBlendExp       = 0.0f;
        bool             origLockOutgoing   = false;
        bool             wasDisabled        = false;
        int32_t          origStartFrame     = 0;
        int32_t          origDurationFrames = 0;
        float            origEndSubFrame    = 0.0f;
        bool             hadSubFramesParam  = false;
        bool             hasOrigCursor      = false;
        int32_t          origCurFrame       = 0;
        float            origCurSubFrame    = 0.0f;
    };

    struct AppliedRangeReadback {
        std::string playerName;
        std::string sequenceName;
        int32_t     requestedStart    = 0;
        int32_t     requestedDuration = 0;
        int32_t     actualStart       = 0;
        int32_t     actualCurrent     = 0;
        int32_t     actualEnd         = 0;
        int32_t     paramCountUsed    = 0;
        bool        verified          = false;
        std::string error;
    };

    struct CameraLayerState {
        bool             active                  = false;
        bool             antiCutActive           = false;
        UndoScope        scope                   = UndoScope::Persistent;
        uint64_t         sessionId               = 0;
        CameraSpec       spec{};
        WeakObjectHandle lockedPc{};
        WeakObjectHandle lockedCam{};
        WeakObjectHandle followTarget{};
        WeakObjectHandle followSkelComp{};
        uint64_t lastSearchFrame = UINT64_MAX;
        double nextSearchSec = 0.0;
        double searchDelaySec = 0.25;
        bool             timelineTriggered       = false;
        bool             holdElapsedZeroThisTick = false;
        double           timelineElapsedSec      = 0.0;
        bool             hasInitialTargetYaw     = false;
        double           initialTargetYaw        = 0.0;
        bool             hasSmoothedPose         = false;
        Vec3             smoothedLoc{};
        Rot3             smoothedRot{};
        double           smoothedFov             = 90.0;
    };

    struct Waiter {
        std::mutex              mu;
        std::condition_variable cv;
        bool                    started   = false;
        bool                    abandoned = false;
        bool                    done      = false;
        bool                    ok        = false;
        std::string             respJson;
    };

    struct GtCommand {
        enum class Kind : uint8_t {
            ApplyCamera = 1,
            ApplySeqRanges,
            TriggerTimeline,
            RestoreCamera,
            RestoreAll,
            RestoreScope,
            NotifyCaptureStart,
        };
        Kind                    kind      = Kind::ApplyCamera;
        UndoScope               scope     = UndoScope::Persistent;
        uint64_t                sessionId = 0;
        std::string             payloadJson;
        std::string             triggerSource;
        std::shared_ptr<Waiter> waiter;
    };

    struct PendingSessionCfg {
        uint64_t    sessionId = 0;
        std::string cameraCtlJson;
        std::string seqRangesJson;
    };

    // JSON parsers
    static bool ParseCameraSpec(const std::string& json, CameraSpec& outSpec, std::string& outErr);
    static bool ParseSeqRangesSpec(const std::string& json, std::vector<SeqRangeRule>& outRules, std::string& outErr);

    // GameThread reflection & cache maintenance
    void RefreshCachesOnGt(uint64_t worldGen, bool camera, bool ranges);
    void LoadCameraCacheOnGt();
    void LoadRangeCacheOnGt();
    void LoadSharedCacheOnGt();
    void RefreshActiveMaskAndHooksOnGt();
    bool ExecuteCommandOnGt(const GtCommand& cmd, std::string& outJson);

    struct ScopedGtOpDepth {
        CameraSequencerController& ctl;
        explicit ScopedGtOpDepth(CameraSequencerController& c) : ctl(c) { ++ctl.m_gtOpDepth; }
        ~ScopedGtOpDepth();
    };
    bool ShouldAbortCurrentGtOp() const { return m_unloadAbortCurrentGtOp || !m_refl; }

    // Low-level GT reflection wrappers respecting dynamic UE4 float / UE5 double layouts
    bool WriteVec3Raw(void* dst, const Vec3& v) const;
    bool ReadVec3Raw(const void* src, Vec3& outV) const;
    bool WriteRot3Raw(void* dst, const Rot3& r) const;
    bool ReadRot3Raw(const void* src, Rot3& outR) const;
    bool WriteTransformRaw(void* dst, const Vec3& loc, const Rot3& rot) const;

    void* SpawnCameraActorOnGt(void* worldCtx, const Vec3& loc, const Rot3& rot);
    bool SetActorLocationAndRotationOnGt(void* actor, const Vec3& loc, const Rot3& rot);
    bool GetActorLocationOnGt(void* actor, Vec3& outLoc);
    bool GetActorRotationOnGt(void* actor, Rot3& outRot);
    void ApplyCameraLensOnGt(void* camActor, const CameraSpec& spec);
    void* FindFollowTargetActorOnGt(const CameraSpec& spec, void* pc);
    void* ResolveSocketMeshOnGt(void* actor, const std::wstring& socketName);
    bool QuerySocketLocationOnGt(void* skelComp, const std::wstring& socketName, Vec3& outLoc);

    void PushUndoEntryUnique(UndoEntry entry);
    uint64_t AllocateApplySeq();
    bool RestoreSingleUndoEntryOnGt(const UndoEntry& entry);
    bool RestoreScopeOnGt(UndoScope scope, uint64_t sessionId, bool includeSeqRanges, bool includeCamera,
                          bool resumePersistentIfSession = true, uint64_t minApplySeq = 0);
    void FlushDeferredUndoOnGt();
    void HandleWorldTravelOnGt(void* curWorld);
    void SyncAtomicFlagsOnGt();

    CameraLayerState* ActiveCamLayer();
    const CameraLayerState* ActiveCamLayer() const;
    const std::vector<SeqRangeRule>& ActiveSeqRules() const;
    UndoScope ActiveSeqScope() const;
    uint64_t ActiveSeqSessionId() const;

    bool DisableAllSequenceCutsOnGt(UndoScope scope, uint64_t sessionId);
    bool ForceDisableCutsForPlayerOnGt(void* seqPlayer, UndoScope scope, uint64_t sessionId);
    bool TryHandoffCameraCutBeforeWriteOnGt(const UndoEntry& entry);
    bool TryHandoffViewTargetBeforeWriteOnGt(const UndoEntry& entry);
    bool TryHandoffSequenceFrameRangeBeforeWriteOnGt(const UndoEntry& entry);
    void* GetBoundSequenceObjectOnGt(void* seqPlayer, bool& outGetSeqCalled) const;
    bool HasBoundSequenceOnGt(void* seqPlayer, bool& outChecked) const;
    bool IsSequencePlayingOnGt(void* seqPlayer, bool& outChecked) const;
    bool IsDormantOrDestroyedSeqPlayerOnGt(void* sp);
    void HandleCamSeqPreEventOnGt(void* obj, void* uFn, void* parms);
    void HandleCamSeqPostEventOnGt(void* obj, void* uFn, void* parms, void* resultPtr);
    std::wstring ResolveSequenceMatchNameOnGt(void* seqPlayer) const;
    bool IsTrackedSpawnedCameraOnGt(const void* actor) const;
    bool CallSetViewTargetWithBlendOnGt(
        void* pc, void* targetActor, float blendTimeSec,
        uint8_t blendFunc = 0, float blendExp = 0.0f, bool lockOutgoing = false);
    void* ReadPcmViewTargetActorOnGt(void* pcm, const wchar_t* propName);
    bool WritePcmViewTargetActorOnGt(void* pcm, const wchar_t* propName, void* targetActor, bool& outHandled);
    bool ReadPcmBlendParamsOnGt(void* pcm, float& outBlendTime, uint8_t& outFunc, float& outExp, bool& outLockOutgoing);
    bool WritePcmBlendParamsOnGt(void* pcm, float blendTime, uint8_t blendFunc, float blendExp, bool lockOutgoing, bool& outHandled);
    bool PinViewTargetOnGt(void* pc, void* camActor);
    void ApplyFollowPoseOnGt(double dtSec);

    bool ApplyCameraCtlOnGt(const CameraSpec& spec, UndoScope scope, uint64_t sessionId, std::string& outErr);
    bool ApplySeqRangesOnGt(const std::vector<SeqRangeRule>& rules, UndoScope scope, uint64_t sessionId, std::string& outErr);
    bool ApplySinglePlayerRangeOnGt(void* seqPlayer, const std::wstring& seqName, const SeqRangeRule& rule, UndoScope scope, uint64_t sessionId, AppliedRangeReadback& outRb);
    bool ReadPlayerQualifiedTime(void* seqPlayer, void* uFn, int32_t& outFrame, float& outSubFrame);
    bool InvokeSetFrameRange(void* seqPlayer, int32_t startFrame, int32_t durationFrames, float subFrames, int32_t& outArgCount, bool* outHasSubFrames = nullptr);
    bool InvokeSetPlaybackPosition(void* seqPlayer, int32_t targetFrame, float subFrame);

    struct PublishedStatusData {
        bool        armed                 = false;
        bool        sessionCamActive      = false;
        bool        persistentCamActive   = false;
        bool        antiCutActive         = false;
        bool        seqRangesActive       = false;
        bool        timelineTriggered     = false;
        double      timelineElapsedSec    = 0.0;
        uint64_t    triggerFiredCount     = 0;
        uint64_t    antiCutSuppressedCount= 0;
        size_t      undoStackDepth        = 0;
        size_t      deferredUndoDepth     = 0;
        uint32_t    peHookMask            = 0;
        bool        wantPeHooks           = false;
        int32_t     vecSizeBytes          = 12;
        int32_t     setRangeArgCount      = 0;
        bool        hasPePostHook         = false;
        std::string lastError;
    };

    void AppendReadback(AppliedRangeReadback rb);
    std::string BuildReadbacksJson() const;
    static std::string FormatPublishedStatusPrefix(const PublishedStatusData& s);
    std::string BuildStatusJsonLocked(bool includeReadbacks = true) const;
    std::string GetPublishedStatusJson() const;
    void UpdatePublishedStatusSnapshot();

    ICamSeqReflectionApi* m_refl     = nullptr;
    ICamSeqHookHost*      m_hookHost = nullptr;

    mutable std::mutex             m_queueMu;
    std::deque<GtCommand>          m_cmdQueue;
    std::vector<PendingSessionCfg> m_pendingSessions;

    std::atomic<bool>     m_hasPendingCmds{ false };
    std::atomic<bool>     m_executingGtCommands{ false };
    std::atomic<bool>     m_camArmed{ false };
    std::atomic<bool>     m_wantPeHooks{ false };
    std::atomic<uint32_t> m_pendingSessionCount{ 0 };
    std::atomic<uint32_t> m_hookArmInFlight{ 0 };
    std::atomic<uint32_t> m_activeMask{ 0 };
    std::atomic<bool>     m_hasDeferredUndoAtomic{ false };
    std::atomic<bool>     m_hasPendingOrDeferredUndoAtomic{ false };
    std::atomic<uint32_t> m_liveSessionUndoCountAtomic{ 0 };
    std::atomic<uint64_t> m_localApplySeq{ 1 };

    mutable std::mutex    m_statusMu;
    PublishedStatusData   m_publishedStatusData{};
    uint64_t              m_publishedStatusSeq   = 0;
    mutable uint64_t      m_cachedStatusSeq      = UINT64_MAX;
    mutable std::string   m_publishedStatusJson  = R"({"ok":true,"armed":false,"anti_cut_active":false})";
    bool                  m_hasPublishedSnapshot = false;

    std::string           m_publishedReadbacksJson;

    // Strictly GameThread-only state
    StructLayoutCache                 m_layouts{};
    CachedFns                         m_cached{};
    WeakObjectHandle                  m_lastObservedWorld{};
    WeakObjectHandle                  m_tickPc{};
    double                            m_nextPcProbeSec = 0.0;
    uint64_t                          m_localWorldGen = 0;
    std::vector<UndoEntry>            m_undoStack;
    std::vector<UndoEntry>            m_deferredUndo;
    std::vector<CreatedSeqEntry>      m_createdSeqMap;
    std::deque<AppliedRangeReadback>  m_lastRangeReadbacks;
    bool                              m_readbacksDirty = true;
    uint64_t                          m_followFrame = 0;
    double                            m_followClockSec = 0.0;

    CameraLayerState                  m_persistentCam{};
    CameraLayerState                  m_sessionCam{};
    double                            m_lastTickClockSec = -1.0;

    std::vector<SeqRangeRule>         m_persistentSeqRules;
    std::vector<SeqRangeRule>         m_sessionSeqRules;
    uint64_t                          m_sessionSeqId            = 0;
    uint64_t                          m_triggerFiredCount       = 0;
    uint64_t                          m_antiCutSuppressedCount  = 0;
    std::string                       m_lastError;

    int                               m_gtOpDepth                  = 0;
    bool                              m_unloadAbortCurrentGtOp     = false;
    bool                              m_deferredExitRestorePending = false;
    bool                              m_detachAfterOuterExit       = false;
    ICamSeqReflectionApi*             m_deferredDetachOwner        = nullptr;
    std::function<void()>             m_deferredExitContinuation;
};

} // namespace uecap

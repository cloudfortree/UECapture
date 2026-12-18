#pragma once

#include "d3d12_backend.h"
#include "d3d11_backend.h"
#include "early_observer.h"
#include "encoder_pipe.h"
#include "engine_gt_controller.h"
#include "camera_sequencer_ctl.h"
#include "minhook_lite.h"
#include "capture_window_session.h"
#include "window_guard.h"
#include "process_audio.h"
#include "deterministic_audio.h"

#include <atomic>
#include <string>
#include <vector>
#include <deque>
#include <mutex>

namespace uecap {

enum class PacingMode {
    EveryPresent,
    OnePerGameTick,
    RealTimeDecimate
};

enum class SessionState : int {
    Idle      = 0,
    Starting  = 1,
    Recording = 2,
    Draining  = 3,
    Completed = 4,
    Failed    = 5
};

struct SessionRequest {
    std::string  requestId;
    std::wstring outputPath;
    std::wstring ffmpegPath;
    std::string  encoder          = "auto";
    std::string  codec            = "auto";
    std::string  chroma           = "420";
    std::string  qualityMode      = "balanced";
    bool         enableZeroCopy   = true;
    bool         allowLateQueueHeuristic = true;
    bool         disableDxgiWitness      = false;
    int          forceSplitStrips = 0;
    PacingMode   pacing           = PacingMode::EveryPresent;
    double       fps              = 60.0;
    uint32_t     fpsNum           = 0;
    uint32_t     fpsDen           = 1;
    uint32_t     maxFrames        = 0;
    double       maxDurationSec   = 0.0;
    uint32_t     skipInitialFrames= 0;
    bool         triggerOnMotion  = false;
    double       motionThreshold  = 1.2;
    uint32_t     stopOnIdleFrames = 0;
    uint32_t     outputWidth      = 0;
    uint32_t     outputHeight     = 0;
    uint32_t     sourceWidth      = 0;              // Strict requested source BackBuffer width (`Stage B2/B3`), 0 = relaxed
    uint32_t     sourceHeight     = 0;              // Strict requested source BackBuffer height (`Stage B2/B3`), 0 = relaxed
    std::string  monitorTarget    = "auto";         // "auto" | "current" | "<id>" | "\\.\DISPLAYx"
    bool         hasExplicitEngineAckTimeout = false;
    int          downscaleFactor  = 1;
    int          qp               = 20;
    bool         allow10Bit       = true;
    bool         preserveHdr10Pq  = false;
    bool         lowVram          = false;
    bool         strictNoDrop     = true;
    bool         allowFrameDrop   = false;
    bool         allowPresentFallback = false; // Opt-in degradation when `pacing == game_tick` receives no ticks
    int          failOnDropOverride = -1; // -1 = auto, 0 = false, 1 = true
    bool         crashSafeMp4     = true;
    bool         faststartMp4     = false;
    std::string  windowMode       = "keep"; // "keep" (zero-intrusion default) | "unocclude_bottom" | "unocclude_noactivate"
    bool         restoreWindowOnStop = false;
    bool         captureAudio     = false;
    std::wstring audioWavPath;
    std::string  audioMode        = "auto";         // "auto" | "deterministic" | "realtime" | "calibration"
    std::string  audioMaxTier     = "tier2";        // "tier1" | "tier2" | "tier3"
    bool         hasExplicitAudioMaxTier = false;
    std::string  audioDelivery    = "wav";          // "wav" (default, zero preset codec!) | "mux" | "both"
    std::string  audioCodec;                        // Explicit codec required when audioDelivery is "mux" or "both"
    std::string  audioMixPolicy   = "native_tracks";// "native_tracks" | "explicit_mix"
    uint32_t     audioMixSampleRate = 0;
    uint16_t     audioMixChannels   = 0;
    bool         suppressSpeakers = true;
    bool         allowVideoOnlyOnAudioUnavailable = false;
    bool         allowSessionMute = false;
    bool         allowUnverifiedAudioMux = false;
    uint32_t     audioMaxStepLookahead = 4;
    uint32_t     audioStepProgressTimeoutMs = 1500;
    std::string  presetOverride;
    std::string  rcOverride;
    int          bitrateKbps      = 0;
    int          maxrateKbps      = 0;
    std::string  multipassOverride;
    int          bframesOverride  = -1;
    int          spatialAq        = -1;
    int          temporalAq       = -1;
    uint32_t     engineAckTimeoutMs   = 5000;
    uint32_t     gameTickStallTimeoutMs = 1500;
    std::string  engineCaptureJson;
    std::string  cameraCtlJson;
    std::string  sequenceRangesJson;
    bool         probeEngineHdr   = false;
    float        hdrWhiteNits     = 200.0f;
    DXGI_COLOR_SPACE_TYPE sourceColorSpaceOverride = static_cast<DXGI_COLOR_SPACE_TYPE>(-1);
};

class CaptureManager {
public:
    static CaptureManager& Instance();

    bool Initialize(const wchar_t* modRootDir);
    bool InitializeEarlyFromMod(const wchar_t* modRootDir, bool hostAlreadyInitialized);
    void Shutdown();
    void WakeWorker();
    bool HasRunningWorkerThread() const { return m_workerRunning.load(std::memory_order_acquire); }
    void OnModUninstalling(bool insideCallback = false, bool deferWindowRestore = false);
    void FinishModUninstallingWindowRestore();
    void WaitUnloadSessionDrain(uint32_t timeoutMs);
    void OnUe4ssUnrealInit();
    void SetGameThreadBridgeActive(bool active);
    void NotifyBridgeSealing();
    void SetAllowExternalEngineAckForTest(bool allow);
    void SetTestShutdownProbeDrainTimeoutMs(uint32_t timeoutMs) { m_shutdownProbeDrainTimeoutMs.store(timeoutMs, std::memory_order_release); }
    void SetTestPostInitLateFallbackDelayMs(uint32_t delayMs) { m_postInitLateFallbackDelayMs.store(delayMs, std::memory_order_release); }
    void SetTestOneFrameThreadLagVerified(bool verified) { m_testOneFrameLagVerified.store(verified, std::memory_order_release); }
    void SetTestStartAudioBarriers(void* enteredEvt, void* holdEvt) {
        m_testStartAudioHoldEvt.store(holdEvt, std::memory_order_release);
        m_testStartAudioEnteredEvt.store(enteredEvt, std::memory_order_release);
    }
    bool WaitWorkerIdleHookSweepForTest(uint32_t timeoutMs);
    void SetHostBridgeMetadata(bool hostLoaded, int bridgeLevel, const std::string& diag);
    void AttachEngineReflection(IEngineReflectionApi* refl, ICamSeqReflectionApi* camSeqRefl = nullptr);
    void DetachEngineReflection(IEngineReflectionApi* expectedOwner = nullptr,
                                ICamSeqReflectionApi* expectedCamSeqOwner = nullptr,
                                bool                  insideCallback = false);
    EngineGtController&        GetGtController() { return m_gtController; }
    CameraSequencerController& GetCamSeqController() { return m_camSeqController; }

    void SetDxgiModuleRange(uintptr_t start, uintptr_t end) { m_d3d12.SetDxgiModuleRange(start, end); }
    void SetQueueSignalHookActive(bool active) { m_d3d12.SetQueueSignalHookActive(active); }

    std::string HandleJsonCommand(const std::string& jsonReq);
    void NotifyGameTick();
    void WriteStatusSnapshotFile();
    LiveCaptureStatusSnapshot QueryLiveStatusSnapshot();
    HWND QueryTargetGameWindow() const;
    bool ApplyEngineAckInternal(uint64_t sessionId, bool applied, const std::string& error,
                                const std::string& detectedColorSpace, bool allowInlinePrewarm = false);

    HRESULT OnPresent(IDXGISwapChain* sc, UINT syncInterval, UINT flags, bool isPresent1,
                      const DXGI_PRESENT_PARAMETERS* pParams, PFN_Present origPres, PFN_Present1 origPres1);
    HRESULT OnResizeBuffers(IDXGISwapChain* sc, UINT bufCount, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags,
                            PFN_ResizeBuffers origResize);
    HRESULT OnResizeBuffers1(IDXGISwapChain* sc, UINT bufCount, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags,
                             const UINT* nodeMask, IUnknown* const* ppQueues, PFN_ResizeBuffers1 origResize1);
    HRESULT OnSetColorSpace1(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE colorSpace, PFN_SetColorSpace1 origSetCs1);
    void    OnSwapChainCreated(IDXGISwapChain* sc, IUnknown* pDevice);
    void    OnExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists,
                                  PFN_ExecuteCommandLists origExec);
    HRESULT OnQueueSignal(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, const void* callerRetAddr,
                          PFN_QueueSignal origSig);

    bool IsInitialized() const { return m_initialized.load(std::memory_order_acquire); }
    bool IsShutdownDraining() const {
        return m_shuttingDown.load(std::memory_order_acquire) ||
               m_deferredShutdownCleanupPending.load(std::memory_order_acquire);
    }
    bool IsHooksBypassed() const { return m_hooksBypass.load(std::memory_order_seq_cst); }
    void EnterHookCall() { m_activeHookCalls.fetch_add(1, std::memory_order_seq_cst); }
    void LeaveHookCall() { m_activeHookCalls.fetch_sub(1, std::memory_order_acq_rel); }

private:
    CaptureManager() = default;

    struct PendingSessionActivation {
        bool needEngineHandshake  = false;
        bool needCamSeqHandshake  = false;
        bool needWindowGtSnapshot = false;
        bool needAutoHdrProbe     = false;
        bool needSourceSizeGate   = false;
        bool needWindowSession    = false;
        bool holdingHookArmScope  = false;
    };

    bool InitializeCommon(const wchar_t* modRootDir, bool runLateFallbackImmediately, bool markAudioUnprovenLate, bool clearModUnloading);
    bool ValidateStartLocked(const SessionRequest& req, std::string& outErr);
    bool StartRecordingLocked(const SessionRequest& req, uint64_t& outSessionId, std::string& outErr,
                              bool& outNeedDetAudioBegin, DetAudioSessionConfig& outDetCfg, PendingSessionActivation& outActivation);
    bool ActivateSessionResourcesOutOfLock(uint64_t sid, PendingSessionActivation& act, std::string& outErr);
    void TryCompleteStartingGateOnWorker();
    void LatchBackendMetadataLocked(int rhi, bool zeroCopy);
    void RollbackFailedDetAudioStart(uint64_t sid, const std::string& err);
    bool RemuxVideoWithAudioNative(const std::wstring& videoPath, const std::wstring& wavPath,
                                   const std::string& audioCodec, uint64_t expectedFrames,
                                   bool crashSafeMp4, bool faststartMp4, std::string& outErr);
    bool RemuxVideoWithQpcAlignedAudioNative(const std::wstring& videoPath, const std::wstring& wavPath,
                                             const std::string& audioCodec, uint64_t expectedFrames,
                                             uint64_t firstVideoQpcUs, uint64_t audioStartQpcUs,
                                             uint64_t reportedFramesWritten,
                                             bool crashSafeMp4, bool faststartMp4, std::string& outErr);
    void RequestStopInternal(const char* reason, uint64_t boundarySourceIdx = UINT64_MAX);
    bool RequestStopMatchingOwner(const char* reason,
                                  bool hasExpectedReqId, const std::string& expectedReqId,
                                  bool hasExpectedSid, uint64_t expectedSid,
                                  bool ownerConstraintInvalid,
                                  uint64_t& outCurrentSid, std::string& outCurrentReqId,
                                  SessionState& outObservedState, bool& outOwnerMatched);
    void FinalizeRecordingOnWorker(const char* fallbackReason);
    bool RestoreWindowSessionWithTakeover(uint64_t sid, bool* outUsedTakeover = nullptr);
    void ReapExitedThreadsLocked();
    bool HasActiveLifecycleWorkLocked() const;
    void FinalizeShutdownResourcesLocked();
    void CompleteDeferredShutdown();
    void ProcessHarvestedFrame(const MappedReadbackFrame& rf);
    void ProcessZeroCopyFrame(const ZeroCopyReadyFrame& zf, int rhi);
    int64_t MediaPts(uint64_t qpc) const;
    uint64_t ExpectedFrames() const;
    bool EffectiveBackpressure() const;
    bool EffectiveFailOnDrop() const;
    void CheckAutoStopAfterCommit(uint64_t sourceFrameIdx, int64_t ptsUs);
    bool AwaitFrameCommitted(uint64_t sessionId, uint64_t frameIdx, bool harvesting = false);
    void EnqueueGtWorkItem(GtWorkItem::Action action, uint64_t sessionId, const std::string& optionsJson = "");
    void ResetTickSyncForSessionStartLocked();
    void ClearTickSyncActiveLocked();
    void RecordPresentCostSample(uint64_t costUs) noexcept;
    uint64_t ComputePresentCostPercentileUs(uint32_t pct) const noexcept;
    void MarkRecordingArmedLocked() noexcept;
    void ResetSourceStabilityLocked() noexcept;

    class HostSinkAdapter final : public ICaptureHostSink {
    public:
        explicit HostSinkAdapter(CaptureManager* owner) : m_owner(owner) {}
        void NotifyGameTick() override { m_owner->NotifyGameTick(); }
        bool HasActiveCaptureSession() const override {
            const SessionState st = m_owner->m_state.load(std::memory_order_acquire);
            return st == SessionState::Starting || st == SessionState::Recording || st == SessionState::Draining;
        }
        LiveCaptureStatusSnapshot QueryLiveStatus() override { return m_owner->QueryLiveStatusSnapshot(); }
        bool IsSessionStarting(uint64_t sessionId) override {
            return m_owner->m_state.load(std::memory_order_acquire) == SessionState::Starting &&
                   m_owner->m_sessionId.load(std::memory_order_acquire) == sessionId;
        }
        bool SubmitEngineAck(uint64_t sid, bool applied, const std::string& err, const std::string& detCs) override;
        uint64_t AllocateCrossModuleApplySeq() override {
            return m_owner->m_crossModuleApplySeq.fetch_add(1, std::memory_order_acq_rel);
        }
        bool BeforeEngineRestoreOnGameThread(uint64_t sessionId) override;
        bool HasPendingWindowResize(uint64_t sessionId) const override;
        bool GetPendingWindowResizeSize(uint64_t sessionId, uint32_t& outW, uint32_t& outH) const override;
        bool ApplyPendingWindowResizeOnGameThread(uint64_t sessionId, std::string& outErr) override;
        bool TryHandoffCameraCutToNewerLayer(
            const WeakObjectHandle& seqPlayer, uint64_t engApplySeq, bool origWasDisabled) override;
    private:
        CaptureManager* m_owner = nullptr;
    };

    class CamSeqHookHostAdapter final : public ICamSeqHookHost {
    public:
        explicit CamSeqHookHostAdapter(CaptureManager* owner) : m_owner(owner) {}
        bool EnsureCamSeqHooksRegistered() override;
        void SyncCamSeqScriptHooksOnGameThread() override;
        bool HasRegisteredCamSeqHooks() const override;
        void NotifyCamSeqHooksIdleChanged() override;
        void OnCamSeqRestoreAllExecuted() override;
        uint64_t AllocateCrossModuleApplySeq() override {
            return m_owner->m_crossModuleApplySeq.fetch_add(1, std::memory_order_acq_rel);
        }
        uint64_t GetEngineGtActiveApplySeq() const override {
            return m_owner->m_gtController.GetActiveApplySeq();
        }
        bool RestoreEngineGtSyncOnGameThread() override;
        uint64_t GetEngineGtCameraCutApplySeqOnGt(
            const WeakObjectHandle& seqPlayer, uint64_t afterSeq) const override;
        bool TryHandoffCameraCutToEngineGt(
            const WeakObjectHandle& seqPlayer, uint64_t camApplySeq, bool origWasDisabled) override;
        uint64_t GetCurrentWorldGeneration() const override {
            return m_owner->m_gtController.GetCurrentWorldGeneration();
        }
    private:
        CaptureManager* m_owner = nullptr;
    };

    static DWORD WINAPI WorkerThreadProc(LPVOID param);
    static DWORD WINAPI EncoderWriteThreadProc(LPVOID param);
    static DWORD WINAPI PipeServerThreadProc(LPVOID param);

    struct EncQueueSlot {
        std::vector<uint8_t> data;
        size_t               size        = 0;
        int64_t              ptsUs       = 0;
        bool                 ready       = false;
    };
    static constexpr uint32_t kEncQueueSlots = 8;

    std::mutex            m_lifecycle;
    // Protected by m_ctrlLock. A reload may clear m_modUnloading while a prior start is warming up.
    uint64_t              m_lifecycleGen = 0;
    bool                  m_startSealed = false;
    std::atomic<bool>     m_initialized{ false };
    std::atomic<bool>     m_shuttingDown{ false };
    std::atomic<bool>     m_modUnloading{ false };
    std::atomic<bool>     m_allowExternalEngineAckForTest{ false };
    std::atomic<bool>     m_hooksBypass{ false };
    std::atomic<uint32_t> m_activeHookCalls{ 0 };
    std::wstring          m_modRoot;
    std::wstring          m_captureDir;
    std::wstring          m_pipeName;

    std::atomic<bool>     m_hooksInstalled{false};
    std::string           m_hookDiag;
    std::atomic<uint64_t> m_ue4ssUnrealInitTickMs{ 0 };
    std::atomic<bool>     m_postInitLateFallbackDone{ false };
    std::atomic<bool>     m_lateFallbackRetryNeeded{ false };
    std::atomic<bool>     m_lateFallbackRetryMarkAudio{ true };
    std::atomic<uint32_t> m_shutdownProbeDrainTimeoutMs{ 5000 };
    std::atomic<uint32_t> m_postInitLateFallbackDelayMs{ 3000 };
    uint64_t              m_lastLateRetryTickMs{ 0 };

    D3D12Backend          m_d3d12;
    D3D11Backend          m_d3d11;
    EncoderPipe           m_encoder;
    CaptureWindowSession  m_windowSession;
    WindowGuard           m_windowGuard;
    std::atomic<bool>     m_stickyWindowCheckPending{ false };
    ProcessAudioRecorder       m_audioRecorder;
    HostSinkAdapter            m_hostSink{ this };
    CamSeqHookHostAdapter      m_camSeqHookHost{ this };
    EngineGtController         m_gtController;
    CameraSequencerController  m_camSeqController;

    enum class FrameVerdict : uint8_t { None = 0, Pending = 1, Committed = 2, Cancelled = 3 };
    struct FrameVerdictSlot {
        uint64_t     sessionId  = 0;
        uint64_t     frameIndex = UINT64_MAX;
        FrameVerdict verdict    = FrameVerdict::None;
    };
    static constexpr size_t kVerdictRingCap = 128;

    mutable SRWLOCK       m_ctrlLock       = SRWLOCK_INIT;
    SRWLOCK               m_presentLock = SRWLOCK_INIT;
    std::atomic<bool>     m_publishing{false};
    std::atomic<uint64_t> m_excludedFrames{0};
    uint32_t              m_preSkippedPresents = 0;
    FrameVerdictSlot      m_verdictRing[kVerdictRingCap]{};
    // Sorted outstanding rejections. Only the FIFO harvest worker retires a prefix.
    std::deque<uint64_t>  m_cancelledFrameIndices;
    uint64_t              m_retiredCancellationCount = 0;
    std::atomic<uint64_t> m_lastSubmitQpcUs{0};
    std::atomic<uint64_t> m_firstDeliveredQpcUs{0};
    std::atomic<uint64_t> m_gtDeadline{0};
    std::atomic<bool>     m_hdrProbeOnly{false};
    std::atomic<bool>     m_videoMuxFinalized{false};
    std::atomic<bool>     m_videoFinalized{false};
    std::atomic<bool>     m_audioFinalized{false};
    std::atomic<bool>     m_hostRestored{false};
    std::atomic<bool>     m_deliverableReady{false};
    std::atomic<bool>     m_muxFinalized{false};
    std::atomic<bool>     m_detAudioBeginInFlight{false};
    std::atomic<bool>     m_sessionActivateInFlight{false};
    std::atomic<uint64_t> m_recordingGen{ 0 };
    std::atomic<bool>     m_testOneFrameLagVerified{false};
    std::atomic<uint64_t> m_crossModuleApplySeq{ 1 };
    HANDLE                m_cancelEvt = nullptr;
    HANDLE                m_verdictEvt = nullptr;
    SRWLOCK               m_encQueueLock   = SRWLOCK_INIT;
    EncQueueSlot          m_encQueue[kEncQueueSlots]{};
    uint32_t              m_activeEncQueueSlots = kEncQueueSlots;
    uint32_t              m_encWriteIdx    = 0;
    uint32_t              m_encReadIdx     = 0;
    uint32_t              m_encReadyCount  = 0;

    HANDLE                m_shutdownEvt    = nullptr;
    HANDLE                m_sessionStopEvt = nullptr;
    HANDLE                m_presentTickAckEvt = nullptr;
    HANDLE                m_workerWakeEvt  = nullptr;
    std::atomic<HANDLE>   m_workerWakeEvtAtomic{ nullptr };
    std::atomic<bool>     m_workerRunning{ false };
    std::atomic<DWORD>    m_workerThreadId{ 0 };
    std::atomic<bool>     m_encThreadRunning{ false };
    std::atomic<DWORD>    m_encThreadId{ 0 };
    std::atomic<bool>     m_pipeThreadRunning{ false };
    std::atomic<DWORD>    m_pipeThreadId{ 0 };
    HANDLE                m_encWakeEvt     = nullptr;
    HANDLE                m_encSpaceEvt    = nullptr;
    HANDLE                m_gtRestoreQueuedEvt = nullptr;
    HANDLE                m_activateDoneEvt = nullptr;
    HANDLE                m_doneEvt        = nullptr;
    HANDLE                m_workerThread   = nullptr;
    HANDLE                m_encThread      = nullptr;
    HANDLE                m_pipeThread     = nullptr;

    // Live SwapChain observation (`Safety #6`: refcounted PrewarmSwapChainHint, zero cross-thread raw IDXGISwapChain*!)
    std::atomic<uint32_t> m_liveWidth{ 0 };
    std::atomic<uint32_t> m_liveHeight{ 0 };
    std::atomic<int>      m_liveFormat{ 0 };
    std::atomic<int>      m_liveColorSpace{ 0 };
    std::atomic<bool>     m_liveColorSpaceExplicit{ false };
    std::atomic<int>      m_liveRhi{ 0 };
    std::atomic<IUnknown*> m_lastObservedScIdentity{nullptr};
    HWND                  m_lastObservedHwnd       = nullptr;
    PrewarmSwapChainHint  m_prewarmHint{};

    // Status telemetry only. Allocation gates always query the adapter directly.
    std::mutex            m_statusBudgetMu;
    LUID                  m_statusBudgetLuid{};
    uint64_t              m_statusBudgetUntil = 0;
    uint64_t              m_statusBudgetBytes = 0;
    uint64_t              m_statusUsageBytes = 0;
    std::atomic<IUnknown*> m_sessionScIdentity{nullptr};
    std::atomic<uint64_t> m_totalPresents{ 0 };
    std::atomic<uint64_t> m_occludedPresents{ 0 };
    std::atomic<uint64_t> m_gameTickSeq{ 0 };
    std::atomic<uint64_t> m_lastGameTickQpcUs{ 0 };
    std::atomic<bool>     m_hasCommittedTickAnchorAtomic{ false };
    std::atomic<uint64_t> m_lastHandledPresentTickAtomic{ 0 };
    std::atomic<DWORD>    m_lastPrimaryPresentTid{ 0 };
    std::atomic<int>      m_activePacingModeAtomic{ static_cast<int>(PacingMode::EveryPresent) };
    std::atomic<bool>     m_pacingDegradedAtomic{ false };
    std::atomic<uint32_t> m_activeStallTimeoutMsAtomic{ 1500 };
    std::atomic<bool>     m_bridgeSealingAtomic{ false };
    std::atomic<uint64_t> m_gtRhiSyncWaits{ 0 };
    std::atomic<uint64_t> m_gtRhiSyncWaitTotalUs{ 0 };
    std::atomic<uint64_t> m_gtRhiSyncWaitMaxUs{ 0 };
    std::atomic<uint64_t> m_gtRhiSyncWaitTimeouts{ 0 };
    std::atomic<uint64_t> m_videoTickDeltaMismatches{ 0 };
    DetAudioTickMismatchInfo m_firstVideoTickMismatch{};
    uint64_t              m_lastCapturedTick              = UINT64_MAX;
    uint64_t              m_tickAtStart                   = 0;
    bool                  m_hasCapturedTickAnchor         = false;
    bool                  m_hasCommittedPresent           = false;
    bool                  m_hadTickRollbackSinceLastCommit = false;
    uint32_t              m_presentsWithoutTickAdv        = 0;
    bool                  m_pendingCancelledTickRetry = false;
    uint64_t              m_cancelledTickTarget       = 0;
    uint64_t              m_cancelledTickFrameIdx     = 0;
    std::vector<uint64_t> m_unretriedCancelledFrameIndices;
    uint64_t              m_unretriedOverflowCount    = 0;
    uint64_t              m_lastPresentQpcUs       = 0;
    uint64_t              m_lastAcceptedQpcUs      = 0;
    std::atomic<double>   m_livePresentFps{ 0.0 };
    std::atomic<double>   m_boundSubmitFps{ 0.0 };

    // In-memory C++ UE4SS GameThread Engine Bridge metadata (zero disk `gt_work.json` / `inline_cmd.json`!)
    std::atomic<bool>     m_gtBridgeActive{ false };
    std::atomic<bool>     m_ue4ssHostLoaded{ false };
    std::atomic<int>      m_bridgeLevel{ 0 };
    std::string           m_bridgeDiag;
    bool                  m_pacingDegraded{ false };
    std::atomic<void*>    m_testStartAudioEnteredEvt{ nullptr };
    std::atomic<void*>    m_testStartAudioHoldEvt{ nullptr };
    std::atomic<uint64_t> m_workerSweepSeq{ 0 };

    // Explicit Session Lifecycle State
    std::atomic<SessionState> m_state{ SessionState::Idle };
    std::atomic<uint64_t>     m_sessionId{ 0 };
    uint64_t                  m_finalizedSessionId = 0;
    uint64_t                  m_deferredActivationCleanupSid = 0;
    std::atomic<bool>         m_deferredShutdownCleanupPending{ false };
    std::string               m_lastStartReqId;
    std::string               m_lastStartRespJson;
    uint64_t                  m_lastStartSessionId = 0;
    std::atomic<bool>         m_stopRequested{ false };
    std::atomic<bool>         m_abortDrain{ false };
    std::atomic<uint64_t>     m_stopBoundaryIdx{ UINT64_MAX };
    std::atomic<int>          m_sessionRhi{0};

    SessionRequest        m_req{};
    uint32_t              m_lockedOutW     = 0;
    uint32_t              m_lockedOutH     = 0;
    simd::OutputPixFmt    m_lockedPixFmt   = simd::OutputPixFmt::NV12;
    simd::ColorPipelinePlan m_lockedColorPlan{};
    bool                  m_encoderOpened  = false;
    bool                  m_sessionZeroCopyUsed   = false;
    bool                  m_sessionCopyQueueUsed  = false;
    bool                  m_sessionSemiPlanarUsed = false;
    bool                  m_sessionAudioUsed      = false;
    bool                  m_sessionAudioTempOwned = false;
    bool                  m_sessionDetAudioUsed   = false;
    bool                  m_sessionAudioMuxed     = false;
    bool                  m_wasStickyBeforeThisSession  = false;
    bool                  m_addedStickyThisSession      = false;
    bool                  m_touchedWinGuardThisSession  = false;
    bool                  m_hadWgSavedBeforeThisSession = false;
    bool                  m_hadWgZOrderBeforeThisSession= false;
    bool                  m_enteredRecordingThisSession = false;
    AudioCaptureStats     m_latchedAudioStats{};
    DetAudioSessionSummary m_latchedDetAudioSummary{};
    std::string           m_sessionZcFallbackReason;
    std::string           m_encoderFallbackReason;
    std::string           m_sessionQueueProofMode;
    std::string           m_effectiveChroma = "420";
    std::string           m_chromaFallbackReason;
    uint32_t              m_sessionActiveRingSlots = 0;
    uint32_t              m_sessionMuxQueueHighWatermark = 0;
    uint64_t              m_sessionRingWaitTotalUs = 0;
    uint64_t              m_sessionRingWaitMaxUs   = 0;

    // Source identity & strict source-size contract state (`Stage B2/B3` + `PERF-29`, guarded by `m_ctrlLock`)
    bool                  m_needSourceSizeGate        = false;
    bool                  m_needEngineHandshakeActive = false;
    bool                  m_engineHandshakeDone       = false;
    bool                  m_pendingDetAudioArm        = false;
    bool                  m_pendingDetAudioLagVer     = false;
    bool                  m_pendingOffLockPrewarm     = false;
    bool                  m_pendingReadbackProbeWarmup= false;
    DXGI_COLOR_SPACE_TYPE m_sessionEngineDetectedCs   = static_cast<DXGI_COLOR_SPACE_TYPE>(-1);
    HWND                  m_sourceTargetHwnd          = nullptr;
    IUnknown*             m_sourceStableScId          = nullptr;
    int                   m_sourceStableRhi           = 0;
    IUnknown*             m_sourceStableDev           = nullptr;
    DXGI_FORMAT           m_sourceStableFormat        = DXGI_FORMAT_UNKNOWN;
    DXGI_COLOR_SPACE_TYPE m_sourceStableCs            = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool                  m_sourceStableCsExplicit    = false;
    uint64_t              m_sourceStableResizeGen     = 0;
    uint32_t              m_sourceStablePresents      = 0;
    uint32_t              m_sourceActualW             = 0;
    uint32_t              m_sourceActualH             = 0;
    uint32_t              m_firstSourceW              = 0;
    uint32_t              m_firstSourceH              = 0;
    uint32_t              m_lastSourceW               = 0;
    uint32_t              m_lastSourceH               = 0;
    uint64_t              m_sourceResizeGen           = 0;
    uint64_t              m_sourceSizeMismatchCount   = 0;
    uint64_t              m_unexpectedScalingCount    = 0;
    bool                  m_hasFirstMismatchFrame     = false;
    uint64_t              m_firstMismatchFrame        = 0;
    bool                  m_sourceSizeVerified        = false;
    std::string           m_sourcePhase               = "idle";
    WindowSessionSnapshot m_latchedWinSessionSnap{};
    bool                  m_hasLatchedWinSessionSnap  = false;
    uint32_t              m_sessionSplitReconfigAttempts = 0;
    uint32_t              m_sessionSplitReconfigSuccesses = 0;
    int                   m_sessionSplitReconfigLastStatus = 0;
    std::string           m_activeEncoder;
    std::string           m_pacingNote;
    std::string           m_lastError;
    std::string           m_stopReason     = "idle";

    uint64_t              m_sessionStartUs       = 0;
    uint64_t              m_sessionEndUs         = 0;
    uint64_t              m_nextRealTimeTargetUs = 0;

    // Phased performance diagnostics (`PERF-10`, QPC microseconds, fixed-capacity histogram, zero per-frame I/O)
    std::atomic<uint64_t> m_recordingArmedQpcUs{ 0 };
    std::atomic<uint64_t> m_secondDeliveredQpcUs{ 0 };
    std::atomic<uint64_t> m_lastDeliveredQpcUs{ 0 };
    std::atomic<uint64_t> m_first10MaxGapUs{ 0 };
    std::atomic<uint32_t> m_first10MaxGapFrame{ 0 };
    std::atomic<uint32_t> m_first10GapSamples{ 0 };
    std::atomic<uint64_t> m_ctrlLockWaitSumUs{ 0 };
    std::atomic<uint64_t> m_ctrlLockWaitMaxUs{ 0 };
    std::atomic<uint64_t> m_stopEnterQpcUs{ 0 };
    std::atomic<uint64_t> m_drainDoneQpcUs{ 0 };
    std::atomic<uint64_t> m_verifyDoneQpcUs{ 0 };
    std::atomic<uint64_t> m_deliveryDoneQpcUs{ 0 };
    static constexpr uint32_t kPresentCostHistogramBins = 64;
    std::atomic<uint32_t> m_presentCostBins[kPresentCostHistogramBins]{};

    std::atomic<uint64_t> m_submittedToRing{ 0 };
    std::atomic<uint64_t> m_harvestedCount{ 0 };
    std::atomic<uint64_t> m_acceptedFrames{ 0 }; // Exact expected output frame count (`Correctness #5`)
    std::atomic<uint64_t> m_encodedFrames{ 0 };
    std::atomic<uint64_t> m_droppedFrames{ 0 };
    std::atomic<uint64_t> m_blackFrames{ 0 };
    std::atomic<uint64_t> m_frozenFrames{ 0 };
    uint32_t              m_consecutiveIdle = 0;
    bool                  m_motionTriggered = false;
    std::atomic<bool>     m_telemetryValid{ false };
    std::atomic<uint64_t> m_lastSubmitCostUs{ 0 };
    std::atomic<uint64_t> m_submitCostSumUs{ 0 };
    std::atomic<uint64_t> m_submitCostMaxUs{ 0 };
    std::atomic<uint64_t> m_submitCostSamples{ 0 };
    std::atomic<uint64_t> m_origPresentSumUs{ 0 };
    std::atomic<uint64_t> m_origPresentMaxUs{ 0 };
    std::atomic<uint64_t> m_origPresentSamples{ 0 };
    std::atomic<double>   m_lastLumaMean{ 0.0 };
    std::atomic<double>   m_lastMotionMad{ 0.0 };
    std::atomic<double>   m_peakMotionMad{ 0.0 };
    std::atomic<uint64_t> m_peakMotionFrame{ 0 };

    uint8_t               m_prevSampleGrid[64]{};
    bool                  m_hasPrevSample   = false;
};

} // namespace uecap

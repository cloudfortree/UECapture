#pragma once

#include "ue_capture_audio_abi.h"
#include "wav_master_writer.h"

#include <audioclient.h>
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace uecap {

// 128-bit overflow-free rational sample target:
//   S_R(k) = floor((2 * k * R * fpsDen + fpsNum) / (2 * fpsNum))
uint64_t ComputeRationalSampleTarget(uint64_t stepK, uint32_t sampleRate, uint32_t fpsNum, uint32_t fpsDen);

// Converts a target video FPS (including standard NTSC 23.976/29.97/59.94/119.88) into reduced integer ratio p/q.
void FpsDoubleToRational(double fps, uint32_t& outNum, uint32_t& outDen);

struct DetAudioSessionConfig {
    uint64_t     sessionId                      = 0;
    std::wstring outputVideoPath;
    std::wstring audioWavPath;                  // Master WAV path (default: <outputVideoPath>.master.wav)
    std::wstring sidecarJsonPath;               // Evidence JSON path (default: <outputVideoPath>.audio.json)
    double       fps                            = 60.0;
    uint32_t     fpsNum                         = 0;              // Optional canonical rational FPS numerator (0 = derive from fps)
    uint32_t     fpsDen                         = 1;              // Optional canonical rational FPS denominator
    std::string  audioMode                      = "auto";         // auto | deterministic | realtime | calibration
    std::string  audioMaxTier                   = "tier2";        // tier1 | tier2 | tier3
    std::string  audioDelivery                  = "wav";          // wav | mux | both
    std::string  audioCodec;                                      // Explicit only; empty means zero preset codec
    std::string  mixPolicy                      = "native_tracks";// native_tracks | explicit_mix
    uint32_t     mixSampleRate                  = 0;
    uint16_t     mixChannels                    = 0;
    bool         suppressSpeakers               = true;
    bool         allowVideoOnlyOnUnavailable    = false;
    bool         allowSessionMute               = false;
    bool         pacingIsGameTick               = false;
    bool         startsInStartingState          = false;
    uint32_t     skipInitialFrames              = 0;
    bool         triggerOnMotion                = false;
    uint32_t     maxStepLookahead               = 4;
    uint32_t     stepProgressTimeoutMs          = 1500;
};

struct DetAudioTrackReport {
    uint64_t       streamId            = 0;
    uint32_t       formatGeneration    = 0;
    uint32_t       segmentIndex        = 0;
    std::string    role;
    bool           isUpstreamBus       = false;
    bool           formatProven        = false;
    std::wstring   wavPath;
    AudioPcmFormat format{};
    uint64_t       startStep           = 0;
    uint64_t       endStep             = 0;
    uint64_t       expectedFrames      = 0;
    uint64_t       framesWritten       = 0;
    uint64_t       firstNonZeroFrame   = UINT64_MAX;
    uint64_t       firstNonZeroQpcUs   = 0;
    double         peakDb              = -120.0;
    double         rmsDb               = -120.0;
    bool           rf64Promoted        = false;
    uint64_t       upstreamPackets     = 0;
    uint64_t       upstreamNonZeroFrms = 0;
    uint64_t       speakerSuppressed   = 0;
    bool           discontinuityFlagged     = false;
    uint64_t       discontinuityCount       = 0;
    uint64_t       firstDiscontinuityStep   = UINT64_MAX;
    uint64_t       firstDiscontinuitySample = 0;
};

struct DetAudioTickMismatchInfo {
    bool        valid       = false;
    uint64_t    frameIndex  = 0;
    uint64_t    stepOrdinal = 0;
    uint64_t    presentSeq  = 0;
    uint64_t    prevTick    = 0;
    uint64_t    tick        = 0;
    int64_t     tickDelta   = 0;
    uint64_t    qpcUs       = 0;
    std::string stage; // "frame0_anchor" | "post_rollback" | "mid_session"
};

struct DetAudioGtRhiSyncTelemetry {
    uint64_t waits        = 0;
    uint64_t waitTotalUs  = 0;
    uint64_t waitMaxUs    = 0;
    uint64_t waitTimeouts = 0;
};

struct DetAudioSessionSummary {
    bool                             active                       = false;
    bool                             ok                           = false;
    uint64_t                         sessionId                    = 0;
    uint32_t                         fpsNum                       = 60;
    uint32_t                         fpsDen                       = 1;
    std::string                      backend                      = "none";      // c_abi_provider | virtual_wasapi | heuristic_late_attach | video_only
    std::string                      providerName;
    std::string                      tier                         = "video_only";// tier1_verified_deterministic | tier2_candidate_deterministic | tier3_wallclock_reference | video_only
    std::string                      tierReason;
    std::string                      stepBindingMode              = "none";
    bool                             filmSyncVerified             = false;
    bool                             formatProven                 = false;
    bool                             oneFrameThreadLagZeroVerified= false;
    bool                             deviceSwitchDetected         = false;
    bool                             silentDueToSessionMute       = false;
    bool                             speakerSuppressionRequested  = false;
    bool                             speakerSuppressionActive     = false;
    uint64_t                         discontinuityCount           = 0;
    uint64_t                         firstDiscontinuityStreamId   = 0;
    uint64_t                         firstDiscontinuityStep       = UINT64_MAX;
    uint64_t                         firstDiscontinuitySample     = 0;
    bool                             explicitMixGenerated         = false;
    uint64_t                         deliveredVideoFrames         = 0;
    uint64_t                         totalStepsAdvanced           = 0;
    uint64_t                         tickDeltaMismatches          = 0;
    DetAudioTickMismatchInfo         firstTickMismatch{};
    uint64_t                         gtRhiSyncWaits               = 0;
    uint64_t                         gtRhiSyncWaitTotalUs         = 0;
    uint64_t                         gtRhiSyncWaitMaxUs           = 0;
    uint64_t                         gtRhiSyncWaitTimeouts        = 0;
    uint64_t                         upstreamPacketsSubmitted     = 0;
    uint64_t                         upstreamNonZeroFrames        = 0;
    uint64_t                         speakerSuppressedFrames      = 0;
    uint64_t                         framesWritten                = 0;
    double                           durationSec                  = 0.0;
    double                           peakDb                       = -120.0;
    double                           rmsDb                        = -120.0;
    uint64_t                         startQpcUs                   = 0;
    uint64_t                         endQpcUs                     = 0;
    std::wstring                     masterWavPath;
    std::wstring                     sidecarJsonPath;
    std::string                      audioDelivery                = "wav";
    std::string                      audioCodec;
    std::string                      audioUnavailableReason;
    std::string                      lastError;
    std::vector<DetAudioTrackReport> tracks;
};

struct TrackedRenderStream;

class DeterministicAudioManager {
public:
    using PFN_AC_Release          = ULONG(STDMETHODCALLTYPE*)(IUnknown*);
    using PFN_AC_GetBufferSize    = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, UINT32*);
    using PFN_AC_GetCurrentPadding= HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, UINT32*);
    using PFN_AC_Start            = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*);
    using PFN_AC_Stop             = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*);
    using PFN_AC_Reset            = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*);
    using PFN_AC_SetEventHandle   = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, HANDLE);
    using PFN_AC_GetService       = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, REFIID, void**);
    using PFN_RC_GetBuffer        = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, BYTE**);
    using PFN_RC_ReleaseBuffer    = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, DWORD);
    using PFN_Clk_GetFrequency    = HRESULT(STDMETHODCALLTYPE*)(IAudioClock*, UINT64*);
    using PFN_Clk_GetPosition     = HRESULT(STDMETHODCALLTYPE*)(IAudioClock*, UINT64*, UINT64*);

    static DeterministicAudioManager& Instance();

    // --- Active eRender WASAPI Ledger & Hook Dispatchers (strictly eRender-only fast allowlist!) ---
    void OnRenderStreamInitialized(
        IAudioClient*       client,
        AUDCLNT_SHAREMODE   shareMode,
        DWORD               streamFlags,
        REFERENCE_TIME      bufDur100ns,
        REFERENCE_TIME      periodicity100ns,
        UINT32              periodFramesHint,
        const WAVEFORMATEX* fmt,
        bool                isSharedLowLatency,
        PFN_AC_GetBufferSize origGetBufSize);

    void OnRenderStreamGetService(IAudioClient* client, REFIID riid, void* servicePtr);
    bool OnRenderStreamGetBufferSize(IAudioClient* client, UINT32* pNumBufferFrames, PFN_AC_GetBufferSize origFn, HRESULT& outHr);
    bool OnRenderStreamGetCurrentPadding(IAudioClient* client, UINT32* pPadding, PFN_AC_GetCurrentPadding origFn, HRESULT& outHr);
    bool OnRenderStreamStart(IAudioClient* client, PFN_AC_Start origFn, HRESULT& outHr);
    bool OnRenderStreamStop(IAudioClient* client, PFN_AC_Stop origFn, HRESULT& outHr);
    bool OnRenderStreamReset(IAudioClient* client, PFN_AC_Reset origFn, HRESULT& outHr);
    bool OnRenderStreamSetEventHandle(IAudioClient* client, HANDLE hAppEvt, PFN_AC_SetEventHandle origFn, HRESULT& outHr);
    void OnRenderStreamReleasedToZero(IAudioClient* client);

    bool OnRenderClientGetBuffer(IAudioRenderClient* rc, UINT32 numFramesReq, BYTE** ppData, PFN_RC_GetBuffer origFn, HRESULT& outHr);
    bool OnRenderClientReleaseBuffer(IAudioRenderClient* rc, UINT32 numFramesWritten, DWORD dwFlags, PFN_RC_ReleaseBuffer origFn, HRESULT& outHr);

    bool OnAudioClockGetFrequency(IAudioClock* clk, UINT64* pu64Freq, PFN_Clk_GetFrequency origFn, HRESULT& outHr);
    bool OnAudioClockGetPosition(IAudioClock* clk, UINT64* pu64Pos, UINT64* pu64QpcPos, PFN_Clk_GetPosition origFn, HRESULT& outHr);

    void RegisterStreamOrigRenderFns(IAudioRenderClient* rc, PFN_RC_GetBuffer origGet, PFN_RC_ReleaseBuffer origRel);
    void RegisterStreamOrigPaddingFn(IAudioClient* client, PFN_AC_GetCurrentPadding origPad);

    bool     IsTrackedRenderClientFast(const void* client) const;
    bool     IsTrackedRenderSurfaceFast(const void* rc) const;
    bool     IsTrackedAudioClockFast(const void* clk) const;
    uint32_t GetTrackedActiveRenderStreamCount() const;
    bool     HasLiveEventRelays() const;

    // --- Pure-C POD Audio Provider ABI Implementation (Groups 1-4) ---
    int32_t RegisterProvider(const uecap_audio_provider_desc_t* desc, uint64_t* outProviderId);
    int32_t UnregisterProvider(uint64_t providerId, uint32_t drainTimeoutMs);
    int32_t OpenProviderStream(uint64_t providerId, uint64_t sessionId, const uecap_audio_stream_format_t* fmt, uint64_t* outStreamHandle);
    int32_t CloseProviderStream(uint64_t providerId, uint64_t sessionId, uint64_t streamHandle);
    int32_t BindProviderStepFrame(uint64_t providerId, uint64_t sessionId, uint64_t stepIndex, uint64_t sourceSeq, uint64_t frameBindToken);
    int32_t SubmitProviderPcm(uint64_t providerId, const uecap_audio_pcm_packet_t* pkt);
    bool    HasRegisteredProvider() const;
    uint32_t GetQuarantinedProviderCount() const;

    // --- Video Session Lifecycle Coordination (invoked by CaptureManager outside locks where needed) ---
    bool BeginSession(const DetAudioSessionConfig& cfg, std::string& outErr);
    void ActivateSessionVirtualization(uint64_t sessionId);
    void SetOneFrameThreadLagZeroVerified(uint64_t sessionId, bool verified);
    void SetPacingDegraded(uint64_t sessionId, bool degraded);

    // Called from Present/Tick cadence when a candidate video step occurs (`wasPreSkipped` for skip_initial_frames).
    // Split into pure in-memory `ReserveCandidateStep` (callable BEFORE publishing FrameVerdict::Committed)
    // and lock-free `DriveReservedCandidateStep` (external Provider callbacks & WASAPI propulsion).
    bool ReserveCandidateStep(
        uint64_t                        sessionId,
        uint64_t                        candidateFrameIdx,
        bool                            tickDeltaExactOne,
        bool                            wasPreSkipped,
        uint64_t&                       outStepOrdinal,
        const DetAudioTickMismatchInfo* mismatchInfo = nullptr);

    void DriveReservedCandidateStep(
        uint64_t sessionId,
        uint64_t stepOrdinal,
        uint64_t engineTickSeq,
        bool     wasPreSkipped);

    void OnCandidateStepAdvanced(
        uint64_t                        sessionId,
        uint64_t                        candidateFrameIdx,
        uint64_t                        engineTickSeq,
        bool                            tickDeltaExactOne,
        bool                            wasPreSkipped,
        const DetAudioTickMismatchInfo* mismatchInfo = nullptr);

    // Pre-roll / motion-trigger alignment hooks from CaptureManager worker
    void NotifyCandidateFrameExcluded(uint64_t sessionId, uint64_t candidateFrameIdx);
    void NotifyFirstFrameCommitted(uint64_t sessionId, uint64_t firstCommittedFrameIdx, uint64_t qpcUs);

    // Finalizes audio tracks, optional explicit anti-aliased mix, restores live audio clocks/relays,
    // evaluates honest Tier 1/2/3 verdict, and writes atomic `.audio.json` evidence sidecar.
    DetAudioSessionSummary FinalizeSession(
        uint64_t                          sessionId,
        uint64_t                          deliveredVideoFrames,
        bool                              aborted,
        const char*                       cancelReason,
        uint32_t                          drainTimeoutMs,
        const DetAudioGtRhiSyncTelemetry* gtRhiSync = nullptr);

    void CancelActiveSession(const char* reason);
    void ShutdownAll(uint32_t drainTimeoutMs = 3000);

    bool                   IsSessionActive() const { return m_sessionActive.load(std::memory_order_acquire); }
    bool                   IsInProviderCallback() const;
    bool                   HasInFlightStepWait(uint64_t sessionId) const;
    DetAudioSessionSummary GetSummarySnapshot() const;
    static std::string     BuildEvidenceJson(const DetAudioSessionSummary& summary);

    // Test hook: simulate OS session mute observed on target process during recording.
    void SetTestObservedSessionMute(bool muted) { m_testObservedSessionMute.store(muted, std::memory_order_release); }

private:
    DeterministicAudioManager() = default;
    ~DeterministicAudioManager();

    struct ProviderEntry;
    struct ActiveSessionTrack;
    struct ActiveSessionState;

    std::shared_ptr<TrackedRenderStream> FindStreamByClient(const void* client) const;
    std::shared_ptr<TrackedRenderStream> FindStreamByRenderClient(const void* rc) const;
    std::shared_ptr<TrackedRenderStream> FindStreamByClock(const void* clk) const;
    void RetireStreamLocked(const std::shared_ptr<TrackedRenderStream>& st);
    void ActivateStreamVirtualization(TrackedRenderStream& ws, uint64_t sessionId, bool suppressSpeakers);
    static void PumpHardwareMonitorLocked(TrackedRenderStream& ws);
    static bool QueryCurrentProcessWasapiSessionMuted();

    bool FlushTrackPreRollToDiskLocked(ActiveSessionState& sess, ActiveSessionTrack& tr);
    bool AppendOrderedTrackPcmLocked(
        ActiveSessionState& sess,
        ActiveSessionTrack& tr,
        const uint8_t*      data,
        uint32_t            frames,
        bool                isSilent,
        uint64_t            qpcUs,
        bool                discontinuity = false,
        uint64_t            stepIndex = UINT64_MAX);
    void FlushProviderReorderWindowLocked(
        ActiveSessionState& sess,
        ActiveSessionTrack& tr,
        uint64_t            latestStepHint,
        bool                flushRemainderOnStop);
    static void AdvanceProviderVerificationWatermarkLocked(ActiveSessionState& sess, bool sealAllPending = false);

    bool GenerateExplicitAntiAliasedMix(
        const ActiveSessionState&              sess,
        const std::vector<DetAudioTrackReport>& finalizedTracks,
        uint64_t                               effectiveDeliveredSteps,
        const std::wstring&                    outMixPath,
        uint32_t                               targetRate,
        uint16_t                               targetChannels,
        WavWriteMetrics&                       outMetrics,
        std::string&                           outErr);

    static void CALLBACK HwEventRelayCallback(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_WAIT wait, TP_WAIT_RESULT res);

    mutable SRWLOCK m_ledgerLock = SRWLOCK_INIT;
    std::unordered_map<const void*, std::shared_ptr<TrackedRenderStream>> m_clientMap;
    std::unordered_map<const void*, std::shared_ptr<TrackedRenderStream>> m_renderClientMap;
    std::unordered_map<const void*, std::shared_ptr<TrackedRenderStream>> m_clockMap;
    std::unordered_map<const void*, std::shared_ptr<TrackedRenderStream>> m_retiredLiveRelays;
    std::atomic<uint64_t> m_nextStreamId{ 1 };
    std::atomic<uint32_t> m_trackedCount{ 0 };
    std::atomic<uint32_t> m_retiredRelayCount{ 0 };

    mutable std::mutex m_providerMu;
    std::vector<std::shared_ptr<ProviderEntry>> m_providers;
    std::vector<std::shared_ptr<ProviderEntry>> m_quarantinedProviders;
    std::atomic<uint64_t> m_nextProviderId{ 1 };

    mutable std::mutex m_sessionMu;
    std::condition_variable m_sessionCv;
    std::shared_ptr<ActiveSessionState> m_activeSession;
    DetAudioSessionSummary m_lastSummary{};
    std::atomic<bool> m_sessionActive{ false };
    std::atomic<bool> m_activeSessionSuppressSpeakers{ false };
    std::atomic<bool> m_shuttingDown{ false };
    std::atomic<bool> m_testObservedSessionMute{ false };
};

} // namespace uecap

#pragma once

#include "gpu_caps.h"
#include "third_party/nvEncodeAPI.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <stdint.h>
#include <atomic>
#include <deque>
#include <functional>
#include <string>
#include <vector>

namespace uecap {

struct NvZeroCopyConfig {
    std::wstring outputPath;
    std::wstring ffmpegPath;
    std::string  codec            = "auto";     // "auto", "av1", "hevc", "h264"
    std::string  chroma           = "420";      // "420", "422", "444"
    std::string  qualityMode      = "balanced"; // "turbo_ull" | "balanced" | "master_uhq"
    uint32_t     width            = 1920;
    uint32_t     height           = 1080;
    DXGI_FORMAT  inputFormat      = DXGI_FORMAT_B8G8R8A8_UNORM;
    double       fps              = 60.0;
    uint32_t     fpsNum           = 0;          // Canonical rational FPS numerator (0 = derive from fps)
    uint32_t     fpsDen           = 1;          // Canonical rational FPS denominator
    const std::atomic<double>* liveSubmitFps = nullptr;        // Actual accepted session frame rate on bound swapchain (`Perf #1`)!
    int          qp               = 20;
    bool         allow10Bit       = true;
    bool         isHdr10Pq        = false;
    bool         realtimeTimeline = false;      // Preserve microsecond PTS in universal IVF mux timeline (`Correctness #4`)!
    bool         lowVram          = false;
    bool         allowUhqLookahead= false;      // Budget-verified UHQ lookahead allowance (`Perf #3`)
    bool         crashSafeMp4     = true;
    bool         faststartMp4     = false;      // Optional +faststart MP4 movflag when non-fragmented MP4 is requested
    std::string  presetOverride;                // Optional explicit preset ("p1".."p7", etc.)
    std::string  rcOverride;                    // Optional explicit rate control ("constqp", "vbr", "cbr")
    int          bitrateKbps      = 0;          // Optional target average bitrate in kbps (0 = auto)
    int          maxrateKbps      = 0;          // Optional maxrate ceiling in kbps (0 = auto)
    std::string  multipassOverride;             // Optional ("disabled", "qres", "fullres")
    int          spatialAq        = -1;         // -1 = auto, 0 = off, 1 = on
    int          temporalAq       = -1;         // -1 = auto, 0 = off, 1 = on
    int          forceSplitStrips = 0;          // 0 = capability + submit-pixel-rate auto
};

// `quarantine == true` means NVENC accepted the slot, then timed out or failed before unmapping/signaling releaseFence;
// the backend MUST quarantine that slot (never recycle or destroy its texture while encoder may still reference it!).
using ZeroCopySlotReleasedCallback = std::function<void(uint32_t ringSlot, uint64_t releaseFenceVal, bool quarantine)>;

class NvEncD3D12ZeroCopy {
public:
    static constexpr uint32_t kMaxZeroCopySlots = 8;
    static constexpr uint32_t kMaxIoBuffers     = 20;
    static constexpr uint32_t kMuxQueueCap      = 64;

    NvEncD3D12ZeroCopy() = default;
    ~NvEncD3D12ZeroCopy();

    bool Start(
        ID3D12Device*                       d3d12Device,
        const RuntimeGpuCapabilities&       caps,
        const NvZeroCopyConfig&             cfg,
        const std::wstring&                 modRoot,
        ID3D12Resource* const*              vramRingTextures,
        uint32_t                            numRingTextures,
        ID3D12Fence*                        gpuInputFence,
        ID3D12Fence*                        gpuReleaseFence,
        const ZeroCopySlotReleasedCallback& onSlotReleased,
        std::string&                        outSummaryName,
        std::string&                        outError);

    bool StartD3D11(
        ID3D11Device5*                      d3d11Device,
        const RuntimeGpuCapabilities&       caps,
        const NvZeroCopyConfig&             cfg,
        const std::wstring&                 modRoot,
        ID3D11Texture2D* const*             vramRingTextures,
        uint32_t                            numRingTextures,
        ID3D11Fence*                        gpuInputFence,
        ID3D11Fence*                        gpuReleaseFence,
        const ZeroCopySlotReleasedCallback& onSlotReleased,
        std::string&                        outSummaryName,
        std::string&                        outError);

    // Submits `ringSlot` to NVENC and returns immediately while dedicated `CompletionThreadProc` harvests async events.
    // Sets `outAcceptedByEncoder = true` once NVENC accepted/mapped the resource so the caller NEVER frees/discards it prematurely (`Safety #4`)!
    bool EncodeVramSlot(
        uint32_t     ringSlot,
        uint64_t     waitFenceVal,
        uint64_t     releaseSignalVal,
        uint64_t     frameIndex,
        int64_t      ptsUs,
        bool&        outAcceptedByEncoder,
        std::string& outError);

    bool Stop(uint32_t timeoutMs = 8000);
    void ForceTerminateMuxChild();

    bool     UsesAsyncEvents() const { return m_asyncMode; }
    size_t   LookaheadDepth() const { return m_lookaheadDepth; }
    bool     IsActive() const { return m_active.load(std::memory_order_acquire); }
    uint64_t GetEncodedPackets() const { return m_packetsLocked.load(std::memory_order_relaxed); }
    uint64_t GetMuxedPackets() const { return m_packetsMuxed.load(std::memory_order_relaxed); }
    uint64_t GetCompressedBytes() const { return m_compressedBytes.load(std::memory_order_relaxed); }
    uint32_t GetMuxQueueHighWatermark() const { return m_muxQueueHighWatermark.load(std::memory_order_relaxed); }
    int         GetActiveSplitMode() const { return m_activeSplitMode.load(std::memory_order_relaxed); }
    uint32_t    GetSplitReconfigAttempts() const { return m_splitReconfigAttempts.load(std::memory_order_relaxed); }
    uint32_t    GetSplitReconfigSuccesses() const { return m_splitReconfigSuccesses.load(std::memory_order_relaxed); }
    int         GetSplitReconfigLastStatus() const { return m_splitReconfigLastStatus.load(std::memory_order_relaxed); }
    std::string GetEffectiveChroma() const { return m_effectiveChroma; }
    std::string GetChromaFallbackReason() const { return m_chromaFallbackReason; }
    bool        HadMuxError() const { return m_muxFailed.load(std::memory_order_acquire) || m_completionFailed.load(std::memory_order_acquire); }
    bool     HadQuarantinedSlots() const { return m_anySlotQuarantined.load(std::memory_order_acquire); }

private:
    struct PendingPacket {
        uint32_t          ringSlot         = 0;
        uint32_t          ioIdx            = 0;
        NV_ENC_INPUT_PTR  mappedInput      = nullptr;
        uint64_t          releaseSignalVal = 0;
        uint64_t          frameIndex       = 0;
        int64_t           ptsUs            = 0;
    };

    struct MuxChunk {
        std::vector<uint8_t> bytes;
        size_t               len           = 0;
        int64_t              ptsUs         = 0;
        bool                 isFramePacket = false;
        bool                 ready         = false;
    };

    bool StartCommonFromSharedHandles(
        LUID                                adapterLuid,
        const RuntimeGpuCapabilities&       caps,
        const NvZeroCopyConfig&             cfg,
        const std::wstring&                 modRoot,
        const HANDLE*                       sharedTexHandles,
        uint32_t                            numRingTextures,
        HANDLE                              sharedInputFenceHandle,
        HANDLE                              sharedReleaseFenceHandle,
        const ZeroCopySlotReleasedCallback& onSlotReleased,
        std::string&                        outSummaryName,
        std::string&                        outError);

    bool ProcessSingleCompletedPacket(PendingPacket& pkt);
    bool EnqueueMuxChunk(const void* data, size_t len, int64_t ptsUs, bool isFramePacket);
    bool EnqueueMuxChunkMove(std::vector<uint8_t>& buf, size_t len, int64_t ptsUs, bool isFramePacket);
    bool SpawnCopyMuxer(const std::wstring& ffmpegExe, const NvZeroCopyConfig& cfg, const std::string& resolvedCodec, std::string& outErr);
    bool WriteMuxPipeRaw(const void* data, size_t len, HANDLE reusableOvEvt = nullptr);
    void EnqueueIvfFileHeader(const char fourcc[4], uint32_t w, uint32_t h, uint32_t tbNum, uint32_t tbDen);

    static DWORD WINAPI CompletionThreadProc(LPVOID param);
    static DWORD WINAPI MuxThreadProc(LPVOID param);

    NV_ENCODE_API_FUNCTION_LIST  m_fn{};
    uint32_t                     m_apiVer            = 0;
    void*                        m_encoder           = nullptr;

    ID3D11Device5*               m_encDev11          = nullptr;
    ID3D11DeviceContext4*        m_encCtx11          = nullptr;
    SRWLOCK                      m_ctx11Lock         = SRWLOCK_INIT; // Guards immediate context Wait/Signal between submit & completion threads!
    ID3D11Fence*                 m_sharedInFence11   = nullptr;
    ID3D11Fence*                 m_sharedRelFence11  = nullptr;

    NV_ENC_BUFFER_FORMAT         m_nvBufFmt          = NV_ENC_BUFFER_FORMAT_ARGB;
    uint32_t                     m_width             = 0;
    uint32_t                     m_height            = 0;
    double                       m_fps               = 60.0;
    std::string                  m_codec             = "hevc";
    bool                         m_realtimeTimeline  = false;
    bool                         m_asyncMode         = false;
    std::atomic<int>             m_activeSplitMode{0};
    std::atomic<uint32_t>        m_splitReconfigAttempts{0};
    std::atomic<uint32_t>        m_splitReconfigSuccesses{0};
    std::atomic<int>             m_splitReconfigLastStatus{0};
    std::string                  m_effectiveChroma   = "420";
    std::string                  m_chromaFallbackReason;
    NV_ENC_INITIALIZE_PARAMS     m_initialParams{};
    NV_ENC_CONFIG                m_initialConfig{};
    const std::atomic<double>*   m_submitRate = nullptr;
    int                          m_splitEngines = 0;
    uint64_t                     m_nextSplitCheck = 1;
    ZeroCopySlotReleasedCallback m_onSlotReleased;

    uint32_t                     m_numSlots          = 0;
    ID3D11Texture2D*             m_sharedTex11[kMaxZeroCopySlots]{};
    NV_ENC_REGISTERED_PTR        m_regInputs[kMaxZeroCopySlots]{};

    uint32_t                     m_numIoBufs         = 0;
    uint32_t                     m_nextIoIdx         = 0;
    NV_ENC_OUTPUT_PTR            m_bitstreamBufs[kMaxIoBuffers]{};
    HANDLE                       m_asyncEvents[kMaxIoBuffers]{};
    HANDLE                       m_eosEvent          = nullptr;

    // Dedicated Async Completion Thread (`Perf #1`, `Safety #4`, `Safety #7`)
    SRWLOCK                      m_pendingLock       = SRWLOCK_INIT;
    uint64_t m_sent = 0;
    size_t m_lookaheadDepth = 0;
    size_t m_readyPackets = 0; // Output credits from SUCCESS, guarded by m_pendingLock.
    std::deque<PendingPacket>    m_pending;
    HANDLE                       m_pendingWakeEvt    = nullptr;
    HANDLE                       m_pendingSpaceEvt   = nullptr;
    HANDLE                       m_stopAbortEvt      = nullptr; // Manual-reset abort event
    HANDLE                       m_completionThread  = nullptr;
    std::vector<uint8_t>         m_completionScratchPkt; // Owned exclusively by CompletionThreadProc for O(1) swap into MuxRing (`PERF-02`)
    std::atomic<bool>            m_eosRequested{ false };
    std::atomic<bool>            m_completionFailed{ false };
    std::atomic<bool>            m_anySlotQuarantined{ false };

    // Decoupled Async Mux Thread (`Perf #1`, `Safety #7`)
    SRWLOCK                      m_muxLock           = SRWLOCK_INIT;
    MuxChunk                     m_muxRing[kMuxQueueCap]{};
    uint32_t                     m_muxWriteIdx       = 0;
    uint32_t                     m_muxReadIdx        = 0;
    uint32_t                     m_muxReadyCount     = 0;
    std::atomic<uint32_t>        m_muxQueueHighWatermark{ 0 };
    HANDLE                       m_muxWakeEvt        = nullptr;
    HANDLE                       m_muxSpaceEvt       = nullptr;
    HANDLE                       m_muxThread         = nullptr;
    std::atomic<bool>            m_muxStop{ false };
    std::atomic<bool>            m_muxFailed{ false };

    SRWLOCK                      m_procLock          = SRWLOCK_INIT;
    HANDLE                       m_muxStdin          = nullptr;
    HANDLE                       m_muxProc           = nullptr;
    std::wstring                 m_outputPath;
    bool                         m_outputBarrierPending = false;
    std::atomic<uint64_t>        m_packetsLocked{ 0 };
    std::atomic<uint64_t>        m_packetsMuxed{ 0 };
    std::atomic<uint64_t>        m_compressedBytes{ 0 };
    std::atomic<bool>            m_active{ false };
};

} // namespace uecap

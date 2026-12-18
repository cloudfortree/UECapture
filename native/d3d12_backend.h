#pragma once

#include "gpu_caps.h"
#include "d3d12_compute.h"
#include "nvenc_d3d12_zerocopy.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <stdint.h>
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace uecap {

struct MappedReadbackFrame {
    const uint8_t*        data          = nullptr;
    size_t                dataCapacity  = 0;       // Verified mapped buffer byte capacity (`Safety #1`)
    uint32_t              width         = 0;
    uint32_t              height        = 0;
    uint32_t              rowPitch      = 0;
    DXGI_FORMAT           format        = DXGI_FORMAT_UNKNOWN;
    DXGI_COLOR_SPACE_TYPE colorSpace    = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    uint64_t              frameIndex    = 0;
    int64_t               captureQpcUs         = 0;
    uint32_t              vendorId      = 0;
    LUID                  adapterLuid   {};
    bool                  usedCopyQueue = false;
    char                  gpuName[128]  {};
};

struct ZeroCopyReadyFrame {
    uint32_t             vramSlot       = 0;
    uint64_t             gpuReadyFv     = 0;
    uint64_t             releaseFv      = 0;
    uint64_t             sessionGen     = 0;
    uint64_t             frameIndex     = 0;
    int64_t              captureQpcUs          = 0;
    simd::FrameTelemetry telemetry      {};
};

// Refcount-safe pre-warm snapshot (`Safety #6`: holds refcounted Device pointers, NEVER raw `IDXGISwapChain*` across threads!)
struct PrewarmSwapChainHint {
    Microsoft::WRL::ComPtr<ID3D12Device> dev12;
    Microsoft::WRL::ComPtr<ID3D11Device> dev11;
    uint32_t                             width             = 0;
    uint32_t                             height            = 0;
    DXGI_FORMAT                          format            = DXGI_FORMAT_UNKNOWN;
    DXGI_COLOR_SPACE_TYPE                colorSpace        = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool                                 colorSpaceExplicit= false;
    bool                                 canPrewarmEncoder = false;
};

// Call-stack-scoped observation passed from OnPresent into D3D12Backend (`PERF-12`) to avoid duplicate COM unwrap/device queries.
struct PresentObservation {
    IDXGISwapChain*      unwrappedSwapChain = nullptr;
    IUnknown*            scIdentity         = nullptr;
    ID3D12Device*        device12           = nullptr;
    DXGI_SWAP_CHAIN_DESC desc               {};
    bool                 hasDesc            = false;
    uint64_t             presentSequence    = 0;
    uint64_t             observationQpcUs   = 0;
};

// Reuses already-read BackBuffer dimensions and locked resize generation (`PERF-29`) without adding any extra GetDesc/lock.
struct EnqueueSourceFeedback {
    uint32_t srcW               = 0;
    uint32_t srcH               = 0;
    uint64_t resizeGeneration   = 0;
    bool     sourceSizeMismatch = false;
};

using FrameReadyCallback    = std::function<void(const MappedReadbackFrame&)>;
using ZeroCopyFrameCallback = std::function<void(const ZeroCopyReadyFrame&)>;

struct D3D12SessionOptions {
    bool                  wantZeroCopy                = true;
    bool                  preferGpuSemiPlanarReadback = true;
    bool                  allowUnprovenLateQueue      = true;
    bool                  disableDxgiWitness          = false;
    bool                  allowEagerPrewarm           = false;
    bool                  needTelemetry               = false; // True when motion-trigger or idle-stop is active (`Correctness #2`)
    uint32_t              lockedWidth                 = 0;
    uint32_t              lockedHeight                = 0;
    uint32_t              requiredSourceWidth         = 0; // Strict source-size contract (`PERF-29`): 0 = relaxed legacy behavior
    uint32_t              requiredSourceHeight        = 0;
    int                   downscaleFactor             = 1;
    float                 hdrPaperWhiteNits           = 200.0f;
    bool                  preserveHdr10Pq             = false;
    DXGI_COLOR_SPACE_TYPE sourceColorSpaceOverride    = static_cast<DXGI_COLOR_SPACE_TYPE>(-1);
    DXGI_COLOR_SPACE_TYPE engineDetectedColorSpace    = static_cast<DXGI_COLOR_SPACE_TYPE>(-1);
    NvZeroCopyConfig      nvCfg{};
    std::wstring          modRoot;
};

class D3D12Backend {
public:
    static constexpr uint32_t kMaxSlots       = 8;
    static constexpr uint32_t kMaxSwapBuffers = 16;

    D3D12Backend();
    ~D3D12Backend();

    void RegisterSwapChainQueue(IDXGISwapChain* swapChain, IUnknown* deviceOrQueue);
    void UpdateResizeBuffers1Queues(IDXGISwapChain* swapChain, UINT bufCount, const UINT* nodeMasks, IUnknown* const* ppQueues);
    void SetSwapChainColorSpace(IDXGISwapChain* swapChain, DXGI_COLOR_SPACE_TYPE colorSpace);
    bool HasExplicitSwapChainColorSpace(IDXGISwapChain* swapChain) const;
    DXGI_COLOR_SPACE_TYPE GetSwapChainColorSpace(IDXGISwapChain* swapChain);
    void SetSessionEngineColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace);
    using ExecuteFn = void (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
    void NotifyExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, ExecuteFn original);
    void SetDxgiModuleRange(uintptr_t baseAddr, uintptr_t endAddr);
    void SetQueueSignalHookActive(bool active);
    bool NeedsDxgiPresentWitness(IDXGISwapChain* swapChain, uint64_t& outGeneration, UINT& outPrePresentBbIdx);
    void BeginDxgiPresentWitness(ID3D12Device* dev);
    void RecordDxgiPresentQueueWitness(ID3D12CommandQueue* queue, const void* callerRetAddr);
    void EndDxgiPresentWitness(IDXGISwapChain* swapChain, ID3D12Device* dev, UINT prePresentBbIdx, uint64_t expectedGeneration, HRESULT presentHr);
    enum class QueueProofKind : uint8_t {
        Unproven          = 0,
        CreationHook      = 1,
        ResizeBuffers1    = 2,
        DxgiPresent       = 3,
        CadenceSoleActive = 4,
        Ambiguous         = 5,
    };
    static const char* QueueProofKindName(QueueProofKind k);
    static bool IsPrewarmProvenQueueKind(QueueProofKind k) noexcept {
        return k == QueueProofKind::CreationHook || k == QueueProofKind::ResizeBuffers1 ||
               k == QueueProofKind::DxgiPresent  || k == QueueProofKind::CadenceSoleActive;
    }
    static bool IsSubmittableQueueProofKind(QueueProofKind k, bool allowUnprovenLateQueue) noexcept {
        if (k == QueueProofKind::CreationHook || k == QueueProofKind::ResizeBuffers1) return true;
        return allowUnprovenLateQueue && (k == QueueProofKind::DxgiPresent || k == QueueProofKind::CadenceSoleActive);
    }

    void ObservePresentForQueueProof(IDXGISwapChain* swapChain, bool syncGlobalStatus = true);
    QueueProofKind GetQueueProofKindByIdentity(IUnknown* scIdentity) const;
    uint64_t GetSwapChainResizeGeneration(IUnknown* scIdentity) const;
    bool QuerySwapChainStateByIdentity(IUnknown* scIdentity, uint64_t& outGen, DXGI_COLOR_SPACE_TYPE& outCs,
                                       bool& outCsExplicit, bool& outIsResizing) const;
    std::string GetQueueProofMode(IDXGISwapChain* swapChain = nullptr) const;
    std::string GetQueueProofModeByIdentity(IUnknown* scIdentity) const;
    static Microsoft::WRL::ComPtr<IDXGISwapChain> UnwrapSwapChain(IDXGISwapChain* sc);
    static Microsoft::WRL::ComPtr<ID3D12Device>   UnwrapSwapChainD3D12Device(IDXGISwapChain* sc);

    bool WarmupDevice(ID3D12Device* dev, D3D12ComputePrepass& staged);
    void PublishWarmup(ID3D12Device* dev, D3D12ComputePrepass& staged);
    bool BeginSession(const D3D12SessionOptions& opts, const PrewarmSwapChainHint* prewarmHint, HANDLE sessionStopEvt);
    bool PrepareZeroCopyEncoder(const PrewarmSwapChainHint& prewarmHint);
    void ResetPrewarmedZeroCopyIfIdle();
    bool EndSession(bool trimIdleVramPool = true);

    bool        IsUsingZeroCopy() const { return m_zeroCopyActive.load(std::memory_order_acquire); }
    bool        IsUsingCopyQueue() const { return m_usedCopyQueueInSession.load(std::memory_order_relaxed); }
    bool        IsUsingGpuSemiPlanar() const { return m_usedSemiPlanarInSession.load(std::memory_order_relaxed); }
    uint32_t    GetZeroCopyWidth() const { return m_zcWidth; }
    uint32_t    GetZeroCopyHeight() const { return m_zcHeight; }
    bool        IsZeroCopyHdr10Pq() const { return m_zcIsHdr10Pq; }
    std::string GetZeroCopyEncoderSummary() const;
    std::string GetZeroCopyFallbackReason() const;
    void        AbortMuxer() { m_nvZeroCopy.ForceTerminateMuxChild(); }
    int         GetActiveSplitMode() const { return m_nvZeroCopy.GetActiveSplitMode(); }
    uint32_t    GetSplitReconfigAttempts() const { return m_nvZeroCopy.GetSplitReconfigAttempts(); }
    uint32_t    GetSplitReconfigSuccesses() const { return m_nvZeroCopy.GetSplitReconfigSuccesses(); }
    int         GetSplitReconfigLastStatus() const { return m_nvZeroCopy.GetSplitReconfigLastStatus(); }
    std::string GetZeroCopyEffectiveChroma() const { return m_nvZeroCopy.GetEffectiveChroma(); }
    std::string GetZeroCopyChromaFallbackReason() const { return m_nvZeroCopy.GetChromaFallbackReason(); }
    uint32_t    GetActiveSlotCount() const { return m_activeSlotCount; }
    uint64_t    GetZeroCopyEncodedPackets() const { return m_nvZeroCopy.GetEncodedPackets(); }
    uint64_t    GetZeroCopyMuxedPackets() const { return m_nvZeroCopy.GetMuxedPackets(); }
    uint64_t    GetZeroCopyCompressedBytes() const { return m_nvZeroCopy.GetCompressedBytes(); }

    bool EnqueuePresentCopy(
        IDXGISwapChain*           swapChain,
        uint64_t                  frameIndex,
        int64_t                   captureQpcUs,
        bool                      strictNoDrop,
        HANDLE                    workerWakeEvt,
        uint64_t&                 outCopySubmitUs,
        bool&                     outWarmupPending,
        char*                     errBuf,
        size_t                    errCap,
        const PresentObservation* obs = nullptr,
        EnqueueSourceFeedback*    outSourceFeedback = nullptr);

    bool HarvestCompletedFrames(
        bool                         flushAll,
        const FrameReadyCallback&    readbackCb,
        const ZeroCopyFrameCallback& zeroCopyCb = nullptr);

    bool EncodeAndReleaseZeroCopySlot(const ZeroCopyReadyFrame& zf, int64_t mediaPtsUs, std::string& outErr);
    void DiscardZeroCopySlot(const ZeroCopyReadyFrame& zf);

    bool OnBeforeResizeBuffers(IDXGISwapChain* swapChain);
    void OnAfterResizeBuffers(IDXGISwapChain* swapChain, HRESULT resizeHr, bool newQueueMap = false);
    void Shutdown();

    uint32_t GetAdapterVendorId() const;
    std::string GetAdapterName() const;
    RuntimeGpuCapabilities GetCapabilities() const;
    bool HasCapabilities() const { return m_hasCaps.load(std::memory_order_acquire); }
    bool ProbeCapabilitiesFromSwapChain(IDXGISwapChain* sc);
    uint64_t GetRingSkips() const { return m_ringSkips.load(std::memory_order_relaxed); }
    uint64_t GetRingWaitTotalUs() const { return m_ringWaitSumUs.load(std::memory_order_relaxed); }
    uint64_t GetRingWaitMaxUs() const { return m_ringWaitMaxUs.load(std::memory_order_relaxed); }
    uint32_t GetZeroCopyMuxQueueHighWatermark() const { return m_nvZeroCopy.GetMuxQueueHighWatermark(); }
    HRESULT  GetLastDeviceRemovedReason() const { return m_deviceRemovedHr.load(std::memory_order_relaxed); }
    std::string GetLastHarvestError() const;

private:
    bool m_harvestFailed = false;
    std::string m_lastHarvestError;
    struct RetiredObject {
        IUnknown*    obj      = nullptr;
        ID3D12Fence* fence    = nullptr;
        uint64_t     fenceVal = 0;
    };

    struct RingSlot {
        ID3D12CommandAllocator*    directAlloc = nullptr;
        ID3D12GraphicsCommandList* directList  = nullptr;

        ID3D12CommandAllocator*    copyAlloc   = nullptr;
        ID3D12GraphicsCommandList* copyList    = nullptr;

        ID3D12Resource*            sharedTex   = nullptr;
        uint32_t                   sharedW     = 0;
        uint32_t                   sharedH     = 0;
        DXGI_FORMAT                sharedFmt   = DXGI_FORMAT_UNKNOWN;

        ID3D12Resource*            localTex    = nullptr;
        uint32_t                   localW      = 0;
        uint32_t                   localH      = 0;
        DXGI_FORMAT                localFmt    = DXGI_FORMAT_UNKNOWN;

        ID3D12Resource*            semiUavBuf  = nullptr;
        size_t                     semiUavCap  = 0;

        ID3D12Resource*            readbackBuf = nullptr;
        size_t                     bufCapacity = 0;

        uint64_t                   sessionGen         = 0;
        uint64_t                   directFenceVal     = 0;
        uint64_t                   copyFenceVal       = 0;
        uint64_t                   readyFenceVal      = 0;
        uint64_t                   zcReleaseTargetFv  = 0;
        bool                       usedCopyQueue      = false;
        bool                       hasValidTelemetry  = false;
        bool                       quarantined        = false; // True if Signal or NVENC unmap failed (`Safety #3, #4`)
        uint32_t                   width              = 0;
        uint32_t                   height             = 0;
        uint32_t                   rowPitch           = 0;
        DXGI_FORMAT                format             = DXGI_FORMAT_UNKNOWN;
        DXGI_COLOR_SPACE_TYPE      colorSpace         = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        uint64_t                   frameIndex         = 0;
        int64_t                    captureQpcUs              = 0;
        bool                       inFlight           = false;
        bool                       handedToEncoder    = false;
    };

    struct SwapQueueEntry {
        IUnknown*             scIdentity          = nullptr;
        IUnknown*             devIdentity         = nullptr;
        ID3D12CommandQueue*   defaultQueue        = nullptr;
        ID3D12CommandQueue*   bufferQueues[kMaxSwapBuffers]{};
        ID3D12CommandQueue*   witnessedQueues[kMaxSwapBuffers]{};
        UINT                  nodeMasks[kMaxSwapBuffers]{};
        UINT                  bufferCount          = 0;
        UINT                  preResizeBufferCount = 0;
        uint32_t              witnessedMask        = 0;
        uint32_t              unwitnessedPresents = 0;
        bool                  witnessConflict     = false;
        DXGI_COLOR_SPACE_TYPE colorSpace          = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        bool                  colorSpaceExplicit  = false;
        bool                  colorSpaceProbed    = false;
        uint32_t              resizeDepth         = 0;       // Reentrancy-safe resize counter (`Safety #3`)
        bool                  queueProven         = false;
        QueueProofKind        proofKind           = QueueProofKind::Unproven;
        QueueProofKind        cadenceKind         = QueueProofKind::Unproven;
        ID3D12CommandQueue*   candidateQueue      = nullptr; // Unowned pointer compared against `m_seenQueues` under `m_mapLock`
        uint32_t              candidateStreak     = 0;
        uint64_t              windowSeq           = 0;
        uint64_t              generation          = 0;
        uint64_t              cookie              = 0;
    };

    QueueProofKind EffectiveProofKindLocked(const SwapQueueEntry& e, bool disableDxgiWitness) const;
    void           SyncLastQueueProofMode(QueueProofKind k);

    SwapQueueEntry* FindOrCreateEntryLocked(IDXGISwapChain* sc, IUnknown* deviceIdentity);
    uint64_t m_swapGeneration = 0;

    struct SeenDirectQueue {
        ID3D12CommandQueue* queue             = nullptr;
        IUnknown*           devIdentity       = nullptr;
        UINT                nodeMask          = 0;
        uint64_t            lastSeenTick      = 0;
    };

    bool CheckFenceDoneLocked(ID3D12Fence* fence, uint64_t targetVal);
    bool WaitFenceBoundedLocked(ID3D12Fence* fence, uint64_t targetVal, HANDLE dedicatedEvt, DWORD timeoutMs);
    bool WaitForBackbufferLocked(DWORD timeoutMs);
    bool RecreateSlotCommandObjectsLocked(RingSlot& slot);
    void QuarantineSlotLocked(RingSlot& slot);

    bool EnsureInitializedLocked(ID3D12Device* dev, IDXGISwapChain* sc, char* errBuf, size_t errCap,
                                 D3D12ComputePrepass* staged = nullptr);
    bool BindTimelineQueueLocked(ID3D12CommandQueue* candidateQueue);
    bool EnsureZeroCopyEncoderStartedLocked(uint32_t srcW, uint32_t srcH, DXGI_FORMAT srcFmt, DXGI_COLOR_SPACE_TYPE colorSpace, std::string& outErr);
    bool EnsureSharedTextureLocked(RingSlot& slot, uint32_t w, uint32_t h, DXGI_FORMAT fmt, std::string& outErr);
    bool EnsureLocalTextureLocked(ID3D12Resource*& tex, uint32_t& curW, uint32_t& curH, DXGI_FORMAT& curFmt,
                                  uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, uint64_t retireFv);
    bool EnsureSemiPlanarUavBufferLocked(RingSlot& slot, size_t bytesNeeded);
    void RetireResourceLocked(IUnknown* obj, ID3D12Fence* fence, uint64_t fv);
    void ScavengeRetiredObjectsLocked();
    ID3D12CommandQueue* ResolveQueueForSwapChain(
        IDXGISwapChain* sc, ID3D12Device* dev, UINT bbIdx,
        bool& outIsResizing, bool& outWarmupPending, uint64_t& outScGen, DXGI_COLOR_SPACE_TYPE& outCs, char* errBuf, size_t errCap,
        QueueProofKind* proof = nullptr);
    void ReleaseSlotPayloadsLocked(bool keepCommandObjects);
    void ReleaseDeviceResourcesLocked(bool processShuttingDown);
    void CompleteSlotByIndex(uint32_t slotIdx, uint64_t expectedSessionGen, uint64_t releaseFv, bool quarantine);

    mutable SRWLOCK        m_mapLock   = SRWLOCK_INIT;
    SwapQueueEntry         m_scMap[16]{};
    std::vector<SeenDirectQueue> m_seenQueues;
    bool m_gpuPoisoned = false;
    bool m_unknownBackbufferCompletion = false;
    uint64_t m_activeScGen = 0;
    bool SubmitBackbufferLocked(IDXGISwapChain* sc, ID3D12Device* dev, UINT bbIdx, uint64_t generation,
        ID3D12CommandQueue* queue, RingSlot& slot, ID3D12Resource* backbuffer, uint64_t& fv, char* error, size_t capacity);
    void QuarantineBatchLocked(RingSlot& slot);
    std::vector<IUnknown*>& IsolationObjectsLocked();
    uint64_t               m_seenSeq   = 0;

    mutable SRWLOCK        m_ringLock         = SRWLOCK_INIT;
    ID3D12Device*          m_device           = nullptr;
    IUnknown*              m_devIdent         = nullptr;
    ID3D12CommandQueue*    m_boundQueue       = nullptr;
    ID3D12CommandQueue*    m_copyQueue        = nullptr;
    ID3D12Fence*           m_directFence      = nullptr;
    ID3D12Fence*           m_copyFence        = nullptr;
    ID3D12Fence*           m_zcReleaseFence   = nullptr;

    HANDLE                 m_presentWaitEvt   = nullptr;
    HANDLE                 m_workerWaitEvt    = nullptr;
    HANDLE                 m_resizeWaitEvt    = nullptr;
    HANDLE                 m_retireWaitEvt    = nullptr;
    HANDLE                 m_slotFreeEvt      = nullptr;
    HANDLE                 m_sessionStopEvt   = nullptr;

    uint64_t               m_nextDirectFv     = 0;
    uint64_t               m_lastBbDirectFv   = 0;
    uint64_t               m_nextCopyFv       = 0;
    uint64_t               m_nextReleaseFv    = 0;
    uint64_t               m_sessionGen       = 0;

    ID3D12Resource*        m_srcScratchTex    = nullptr;
    uint32_t               m_srcScratchW      = 0;
    uint32_t               m_srcScratchH      = 0;
    DXGI_FORMAT            m_srcScratchFmt    = DXGI_FORMAT_UNKNOWN;

    ID3D12Resource*        m_csUavOutTex      = nullptr;
    uint32_t               m_csUavOutW        = 0;
    uint32_t               m_csUavOutH        = 0;
    DXGI_FORMAT            m_csUavOutFmt      = DXGI_FORMAT_UNKNOWN;

    std::vector<RetiredObject> m_retired;
    struct IsolationBatch {
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        std::vector<IUnknown*> objects;
    };
    std::vector<IsolationBatch> m_isolation;

    mutable SRWLOCK        m_metaLock         = SRWLOCK_INIT;
    RuntimeGpuCapabilities m_caps{};
    std::atomic<bool>      m_hasCaps{ false };
    std::string            m_gpuName;
    std::string            m_zeroCopySummary;
    std::string            m_zeroCopyFallbackReason;
    std::string            m_lastQueueProofMode = "unproven";
    std::atomic<uint8_t>   m_lastQueueProofKind{ 0 };
    std::atomic<uintptr_t> m_dxgiModBase{ 0 };
    std::atomic<uintptr_t> m_dxgiModEnd{ 0 };
    std::atomic<bool>      m_queueSignalHookActive{ false };
    std::atomic<bool>      m_disableDxgiWitness{ false };

    D3D12ComputePrepass    m_compute;
    NvEncD3D12ZeroCopy     m_nvZeroCopy;
    D3D12SessionOptions    m_sessOpts{};
    bool                   m_sessionArmed      = false;
    std::atomic<bool>      m_zeroCopyActive{ false };
    bool                   m_zeroCopyAttempted = false;
    bool                   m_zeroCopyUsesCs    = false;
    bool                   m_zcIsHdr10Pq       = false;
    std::atomic<bool>      m_usedCopyQueueInSession{ false };
    std::atomic<bool>      m_usedSemiPlanarInSession{ false };
    uint32_t               m_zcWidth           = 0;
    uint32_t               m_zcHeight          = 0;
    DXGI_FORMAT            m_zcFormat          = DXGI_FORMAT_B8G8R8A8_UNORM;

    // Locked Path B Readback Canvas (`Safety #1`: guarantees constant layout & byte size across mid-session resizes/format switches!)
    bool                   m_readbackCanvasLocked = false;
    bool                   m_readbackUseSemiPlanar= false;
    bool                   m_readbackSemiIs10Bit  = false;
    bool                   m_readbackVramZeroMode = false;
    bool                   m_readbackHdr10Pq      = false;
    uint32_t               m_lockedReadbackW      = 0;
    uint32_t               m_lockedReadbackH      = 0;

    uint32_t               m_activeSlotCount   = 6;
    RingSlot               m_slots[kMaxSlots]{};
    uint32_t               m_writeIdx          = 0;
    uint32_t               m_readIdx           = 0;
    uint32_t               m_inFlightCount     = 0;

    uint8_t                m_zcPrevGrid[64]{};
    bool                   m_zcHasPrev         = false;

    std::atomic<uint64_t>  m_ringSkips{ 0 };
    std::atomic<uint64_t>  m_ringWaitSumUs{ 0 };
    std::atomic<uint64_t>  m_ringWaitMaxUs{ 0 };
    std::atomic<HRESULT>   m_deviceRemovedHr{ S_OK };
};

} // namespace uecap

#pragma once

#include "d3d12_backend.h"
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <string>
#include <vector>

namespace uecap {

// D3D11 Backend for UE 4.07 - UE 4.27 and UE5 -dx11 games:
//   - Path A (NVIDIA Zero-Copy): Shared NT Handle textures + `ID3D11Fence` -> `NvEncD3D12ZeroCopy::StartD3D11`
//     with optional in-VRAM `cs_5_0` `CS_Convert11` (handles mid-session `ResizeBuffers`, odd dimensions, `FP16` scRGB,
//     and HDR10 PQ -> SDR tonemapping without dropping to staging!) + `CS_Telemetry11` (`8x8` 256-byte GPU luma/motion).
//   - Path B (Universal Staging Ring): `ID3D10Multithread`-verified staging ring with interleaved worker drain so
//     100% of trailing frames flush cleanly without self-deadlock on `m_cpuSpaceEvt` (`Correctness #1`).
class D3D11Backend {
public:
    static constexpr uint32_t kStagingSlots  = 8;
    static constexpr uint32_t kCpuQueueSlots = 8;
    static constexpr uint32_t kReadbackLag   = 3;

    D3D11Backend();
    ~D3D11Backend();

    struct ComputeResources {
        Microsoft::WRL::ComPtr<ID3D11ComputeShader> convert, telemetry;
        Microsoft::WRL::ComPtr<ID3D11Buffer> constants, telemetryBuffer;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> telemetryView;
        void Initialize(ID3D11Device* device);
    };
    bool WarmupDevice(ID3D11Device* dev, ComputeResources& staged);
    void PublishWarmup(ID3D11Device* dev, ComputeResources& staged);
    bool BeginSession(const D3D12SessionOptions& opts, const PrewarmSwapChainHint* prewarmHint, HANDLE sessionStopEvt);
    bool PrepareZeroCopyEncoder(const PrewarmSwapChainHint& prewarmHint);
    bool EndSession(bool trimIdlePool = true);
    void SetSwapChainColorSpace(IDXGISwapChain* swapChain, DXGI_COLOR_SPACE_TYPE colorSpace);
    bool HasExplicitSwapChainColorSpace(IDXGISwapChain* swapChain) const;
    DXGI_COLOR_SPACE_TYPE GetSwapChainColorSpace(IDXGISwapChain* swapChain);
    void SetSessionEngineColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace);

    bool        IsUsingZeroCopy() const { return m_zeroCopyActive.load(std::memory_order_acquire); }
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
    uint32_t    GetActiveSlotCount() const;
    uint64_t    GetZeroCopyEncodedPackets() const { return m_nvZeroCopy.GetEncodedPackets(); }
    uint64_t    GetZeroCopyMuxedPackets() const { return m_nvZeroCopy.GetMuxedPackets(); }
    uint64_t    GetZeroCopyCompressedBytes() const { return m_nvZeroCopy.GetCompressedBytes(); }

    bool EnqueuePresentAndHarvestLagged(
        IDXGISwapChain*        swapChain,
        uint64_t               frameIndex,
        int64_t                captureQpcUs,
        bool                   strictNoDrop,
        HANDLE                 workerWakeEvt,
        uint64_t&              outPresentWorkUs,
        char*                  errBuf,
        size_t                 errCap,
        EnqueueSourceFeedback* outSourceFeedback = nullptr);

    uint64_t GetResizeGeneration() const;
    bool IsResizing() const;
    void ResetPrewarmedZeroCopyIfIdle();

    uint32_t FlushAllStagingFrames();

    bool ConsumeFrames(
        bool                         flushAll,
        const FrameReadyCallback&    readbackCb,
        const ZeroCopyFrameCallback& zeroCopyCb = nullptr);

    bool EncodeAndReleaseZeroCopySlot(const ZeroCopyReadyFrame& zf, int64_t mediaPtsUs, std::string& outErr);
    void DiscardZeroCopySlot(const ZeroCopyReadyFrame& zf);

    void OnBeforeResizeBuffers();
    void OnAfterResizeBuffers();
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
    struct StagingSlot {
        ID3D11Texture2D*      tex        = nullptr;
        uint32_t              width      = 0;
        uint32_t              height     = 0;
        DXGI_FORMAT           format     = DXGI_FORMAT_UNKNOWN;
        DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        uint64_t              sessionGen = 0;
        uint64_t              frameIndex = 0;
        int64_t               captureQpcUs      = 0;
        bool                  queued     = false;
    };

    struct ZeroCopySlot11 {
        ID3D11Texture2D*          tex               = nullptr;
        ID3D11ShaderResourceView* srv               = nullptr; // Cached SRV for `tex` (`PERF-04`)
        ID3D11Buffer*             telStagingBuf     = nullptr;
        uint32_t         width             = 0;
        uint32_t         height            = 0;
        DXGI_FORMAT      format            = DXGI_FORMAT_UNKNOWN;
        uint64_t         sessionGen        = 0;
        uint64_t         inputFv           = 0;
        uint64_t         releaseTargetFv   = 0;
        uint64_t         frameIndex        = 0;
        int64_t          captureQpcUs             = 0;
        bool             hasGpuTelemetry   = false;
        bool             quarantined       = false;
        bool             inFlight          = false;
        bool             handedToEncoder   = false;
    };

    struct CpuFrameSlot {
        std::vector<uint8_t>  bytes;
        size_t                validBytes = 0;
        uint32_t              width      = 0;
        uint32_t              height     = 0;
        uint32_t              rowPitch   = 0;
        DXGI_FORMAT           format     = DXGI_FORMAT_UNKNOWN;
        DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        uint64_t              sessionGen = 0;
        uint64_t              frameIndex = 0;
        int64_t               captureQpcUs      = 0;
        bool                  ready      = false;
    };

    bool EnsureDeviceLocked(ID3D11Device* dev, IDXGISwapChain* sc, ComputeResources* staged = nullptr);
    bool EnsureComputeResourcesLocked(ComputeResources* staged = nullptr);
    ID3D11ShaderResourceView* PrepareSourceSrvLocked(ID3D11Resource* copySource, uint32_t w, uint32_t h, DXGI_FORMAT cleanFmt, UINT srcBindFlags);
    bool DispatchConvert11Locked(ID3D11ShaderResourceView* srcSrv, uint32_t srcW, uint32_t srcH, DXGI_FORMAT srcFmt, DXGI_COLOR_SPACE_TYPE srcCs, ID3D11Texture2D* dstSharedTex);
    bool DispatchTelemetry11Locked(ID3D11ShaderResourceView* srcSrv, uint32_t srcW, uint32_t srcH, DXGI_FORMAT srcFmt, DXGI_COLOR_SPACE_TYPE srcCs, ID3D11Buffer* dstStageBuf);
    bool EnsureZeroCopyStartedLocked(uint32_t srcW, uint32_t srcH, DXGI_FORMAT cleanFmt, DXGI_COLOR_SPACE_TYPE colorSpace);
    uint32_t HarvestStagingBatchLocked(bool drainReadyWithoutLag, uint32_t maxFramesToHarvest);
    void CompleteZeroCopySlot(uint32_t slotIdx, uint64_t expectedGen, uint64_t relFv, bool quarantine);
    void SetContextMultithreadProtectionLocked(bool enableForSession);
    void ReleaseStagingResourcesLocked(bool releaseDevice);

    mutable SRWLOCK        m_d11Lock        = SRWLOCK_INIT;
    ID3D11Device*          m_device         = nullptr;
    ID3D11Device5*         m_device5        = nullptr;
    ID3D11DeviceContext*   m_ctx            = nullptr;
    ID3D11DeviceContext4*  m_ctx4           = nullptr;
    bool                   m_mtProtected    = false;
    bool                   m_origMtCaptured = false;
    BOOL                   m_origMtState    = FALSE;
    ID3D11Fence*           m_zcInFence      = nullptr;
    ID3D11Fence*           m_zcRelFence     = nullptr;
    HANDLE                 m_zcWaitEvt      = nullptr;
    HANDLE                 m_presentWaitEvt = nullptr;
    HANDLE                 m_slotFreeEvt    = nullptr;
    HANDLE                 m_sessionStopEvt = nullptr;
    uint64_t               m_nextInFv       = 0;
    uint64_t               m_nextRelFv      = 0;

    ID3D11Texture2D*            m_msaaResolve      = nullptr;
    ID3D11ShaderResourceView*   m_msaaResolveSrv   = nullptr;
    uint32_t                    m_resolveW         = 0;
    uint32_t                    m_resolveH         = 0;
    DXGI_FORMAT                 m_resolveFmt       = DXGI_FORMAT_UNKNOWN;

    // D3D11 `cs_5_0` Compute Prepass & `8x8` GPU Telemetry (`Correctness #1, #2, #3`)
    bool                        m_csInitAttempted  = false;
    ID3D11ComputeShader*        m_csConvert        = nullptr;
    ID3D11ComputeShader*        m_csTelemetry      = nullptr;
    ID3D11Buffer*               m_csConstBuf       = nullptr;
    ID3D11Buffer*               m_telUavBuf        = nullptr;
    ID3D11UnorderedAccessView*  m_telUav           = nullptr;
    ID3D11Texture2D*            m_srcSrvScratch    = nullptr;
    ID3D11ShaderResourceView*   m_srcSrvScratchSrv = nullptr;
    uint32_t                    m_srcSrvW         = 0;
    uint32_t                    m_srcSrvH         = 0;
    DXGI_FORMAT                 m_srcSrvFmt       = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D*            m_csUavOutTex     = nullptr;
    ID3D11UnorderedAccessView*  m_csUavOutView    = nullptr;
    uint32_t                    m_csUavW          = 0;
    uint32_t                    m_csUavH          = 0;
    DXGI_FORMAT                 m_csUavFmt        = DXGI_FORMAT_UNKNOWN;

    uint64_t               m_sessionGen     = 0;
    uint32_t               m_resizeDepth    = 0;
    uint64_t               m_resizeGen      = 0;
    bool                   m_sessionArmed   = false;
    D3D12SessionOptions    m_sessOpts{};
    DXGI_COLOR_SPACE_TYPE  m_colorSpace     = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

    NvEncD3D12ZeroCopy     m_nvZeroCopy;
    std::atomic<bool>      m_zeroCopyActive{ false };
    bool                   m_zcAttempted    = false;
    bool                   m_zcIsHdr10Pq    = false;
    uint32_t               m_zcSlotCount    = 4;
    uint32_t               m_zcWrite        = 0;
    uint32_t               m_zcRead         = 0;
    uint32_t               m_zcInFlight     = 0;
    uint32_t               m_zcWidth        = 0;
    uint32_t               m_zcHeight       = 0;
    DXGI_FORMAT            m_zcFormat       = DXGI_FORMAT_UNKNOWN;
    ZeroCopySlot11         m_zcSlots[NvEncD3D12ZeroCopy::kMaxZeroCopySlots]{};
    std::vector<IUnknown*> m_quarantinedLeaks;
    uint8_t                m_zcPrevGrid[64]{};
    bool                   m_zcHasPrev      = false;

    StagingSlot            m_staging[kStagingSlots]{};
    uint32_t               m_activeStagingSlots = kStagingSlots;
    uint32_t               m_stWrite        = 0;
    uint32_t               m_stRead         = 0;
    uint32_t               m_stQueued       = 0;

    mutable SRWLOCK        m_cpuLock        = SRWLOCK_INIT;
    HANDLE                 m_cpuSpaceEvt    = nullptr;
    CpuFrameSlot           m_cpuRing[kCpuQueueSlots]{};
    uint32_t               m_activeCpuSlots = kCpuQueueSlots;
    uint32_t               m_cpuWrite       = 0;
    uint32_t               m_cpuRead        = 0;
    uint32_t               m_cpuReady       = 0;

    mutable SRWLOCK        m_metaLock       = SRWLOCK_INIT;
    RuntimeGpuCapabilities m_caps{};
    std::atomic<bool>      m_hasCaps{ false };
    std::string            m_gpuName;
    std::string            m_zcSummary;
    std::string            m_zcFallbackReason;
    std::atomic<uint64_t>  m_ringSkips{ 0 };
    std::atomic<uint64_t>  m_ringWaitSumUs{ 0 };
    std::atomic<uint64_t>  m_ringWaitMaxUs{ 0 };
    std::atomic<HRESULT>   m_deviceRemovedHr{ S_OK };
};

} // namespace uecap

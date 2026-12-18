#pragma once

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdint.h>
#include <string>

namespace uecap {

enum class VramTier {
    Compact_8GB,    // <= 9.5 GiB (e.g. RTX 4060 / 3060 Ti / RX 7600 / Arc A750)
    Standard_12GB,  // 9.5 - 14.5 GiB (e.g. RTX 4070 Ti / 4070 / 5070 / RX 7700 XT / Arc B580)
    High_16GB,      // 14.5 - 21.5 GiB (e.g. RTX 4070 TiS / 4080 / 5070 Ti / 5080 / RX 9070 XT / 7800 XT)
    Enthusiast_24GB,// 21.5 - 28.0 GiB (e.g. RTX 4090 / 3090 / RX 7900 XTX)
    Flagship_32GB   // > 28.0 GiB (e.g. RTX 5090 32GB / RTX PRO 6000 Blackwell 96GB)
};

struct NvCodecCaps {
    bool     supported              = false;
    bool     supports10Bit          = false;
    bool     supportsYuv422         = false;
    bool     supportsYuv444         = false;
    bool     supportsAsync          = false;
    bool     supportsUhq            = false;
    bool     supportsTemporalFilter = false;
    bool     supportsLookahead      = false;
    int      maxLookaheadLevel      = 0;
    int      maxBFrames             = 0;
    uint32_t minWidth               = 128;
    uint32_t minHeight              = 128;
    uint32_t maxWidth               = 4096;
    uint32_t maxHeight              = 4096;
    bool     supportsArgbInput      = false; // B8G8R8A8_UNORM
    bool     supportsAbgrInput      = false; // R8G8B8A8_UNORM
    bool     supportsAbgr10Input    = false; // R10G10B10A2_UNORM
};

struct RuntimeGpuCapabilities {
    LUID        adapterLuid         {};
    uint32_t    vendorId            = 0;     // 0x10DE=NVIDIA, 0x1002=AMD, 0x8086=Intel
    uint32_t    deviceId            = 0;
    uint64_t    dedicatedVramBytes  = 0;
    uint64_t    dedicatedVramMiB    = 0;
    uint64_t    vramBudgetBytes     = 0;     // Live OS DXGI local budget
    uint64_t    vramUsageBytes      = 0;     // Live process usage
    VramTier    vramTier            = VramTier::Standard_12GB;
    bool        isUmaArchitecture   = false; // True on integrated/shared-memory APUs/iGPUs
    bool        umaKnown            = false; // True only when D3D12/D3D11 UMA feature query succeeded
    std::string adapterName;

    // D3D12 runtime feature gates
    bool        supportsCopyQueue      = false;
    bool        supportsComputePrepass = false;
    bool        uavStoreRgba8          = false;
    bool        uavStoreR10            = false;
    bool        uavStoreBgra8          = false;

    // NVENC runtime hardware capability gates (queried per-codec on exact adapter LUID; requires NVENC API >= 13.0 for native struct ABI)
    bool        nvencDllPresent        = false;
    uint32_t    nvencDriverMajor       = 0;
    uint32_t    nvencDriverMinor       = 0;
    bool        supportsD3D12ZeroCopy  = false;
    bool        supportsD3D11ZeroCopy  = false;
    std::string zeroCopyGateReason;
    int         numNvencEngines        = 0;     // 1 (4060/4070/3080), 2 (4070Ti/4080/4090/5080), 3 (5090), 4 (Pro Blackwell)

    NvCodecCaps av1Caps{};
    NvCodecCaps hevcCaps{};
    NvCodecCaps h264Caps{};

    // Convenience aggregate mirrors for status telemetry
    bool        supportsAv1            = false;
    bool        supportsHevc           = false;
    bool        supports10Bit          = false;
    bool        supportsYuv422         = false;
    bool        supportsYuv444         = false;
    bool        supportsUhqTuning      = false;
    bool        supportsTemporalFilter = false;
    bool        supportsAsyncEncode    = false;
    int         maxLookaheadLevel      = 0;
    int         maxWidth               = 4096;
    int         maxHeight              = 4096;

    // Derived adaptive tuning recommendations (purely capability-driven, zero hardcoded GPU name checks!)
    uint32_t    recommendedZeroCopyRingSlots = 3;
    uint32_t    recommendedReadbackRingSlots = 6;
    uint32_t    recommendedSplitStrips       = 1;
    std::string recommendedFastCodec         = "hevc";
};

RuntimeGpuCapabilities ProbeD3D12GpuCapabilities(ID3D12Device* device, IDXGISwapChain* swapChain);
RuntimeGpuCapabilities ProbeD3D11GpuCapabilities(ID3D11Device* device, IDXGISwapChain* swapChain);

// Live DXGI memory budget query (`IDXGIAdapter3::QueryVideoMemoryInfo`) & real session VRAM footprint evaluation (`Perf #3`).
struct SessionVramBudgetPlan {
    uint64_t liveBudgetBytes    = 0;
    uint64_t liveUsageBytes     = 0;
    uint64_t headroomBytes      = 0;
    uint64_t estimatedPoolBytes = 0;
    uint32_t ringSlots          = 3;
    bool     allowUhqLookahead  = false;
    bool     canFitZeroCopy     = true;
    bool     budgetCritical     = false; // True when Budget <= CurrentUsage + 192 MiB
    std::string note;
};

struct ZeroCopyEncodeFootprintHints {
    bool fullResMultipass = false;
    bool quarterResOrHq   = true;
    bool temporalAq       = false;
    bool highChroma       = false;
};

struct SystemMemorySnapshot {
    bool     valid            = false;
    uint64_t availPhysBytes   = 0;
    uint64_t totalPhysBytes   = 0;
    uint64_t availCommitBytes = 0;
    uint64_t totalCommitBytes = 0;
};

bool QuerySystemMemorySnapshot(SystemMemorySnapshot& outSnap);
void SetTestSystemMemoryOverride(bool enabled, uint64_t availPhysBytes, uint64_t availCommitBytes);
bool QueryLiveVramBudget(LUID adapterLuid, uint64_t& outBudgetBytes, uint64_t& outUsageBytes);
void InvalidateCachedVramAdapter();
bool CanAllocateCaptureTexture(LUID luid, uint64_t bytes);
bool CanAllocateReadbackBuffer(LUID luid, bool isUma, uint64_t bytes, SystemMemorySnapshot* outSnap = nullptr);
uint32_t ComputeBudgetAwareRingSlots(const RuntimeGpuCapabilities& caps, size_t bytesPerSlot, bool isZeroCopy, bool lowVram);
SessionVramBudgetPlan EvaluateSessionVramBudget(
    const RuntimeGpuCapabilities&       caps,
    uint32_t                            srcW,
    uint32_t                            srcH,
    uint32_t                            srcBpp,
    uint32_t                            outW,
    uint32_t                            outH,
    bool                                wantZeroCopy,
    bool                                needsScratchAndUav,
    bool                                wantUhq,
    bool                                lowVram,
    const ZeroCopyEncodeFootprintHints& encHints = {});

const NvCodecCaps& GetCodecCapsForName(const RuntimeGpuCapabilities& caps, const std::string& codec);
const char* VramTierToString(VramTier tier);
std::string CapabilitiesToJson(const RuntimeGpuCapabilities& caps);

} // namespace uecap

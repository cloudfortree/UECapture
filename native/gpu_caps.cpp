#include "gpu_caps.h"
#include "minhook_lite.h"
#include "third_party/nvEncodeAPI.h"

#include <d3d11_4.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <vector>

namespace uecap {

namespace {

bool GuidEquals(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

inline uint32_t MakeNvStructVer(uint32_t negotiatedApiVer, uint32_t structVer, bool bit31 = false) {
    uint32_t v = negotiatedApiVer | (structVer << 16) | (0x7u << 28);
    if (bit31) v |= (1u << 31);
    return v;
}

VramTier ClassifyVramTier(uint64_t mib) {
    if (mib > 28000)  return VramTier::Flagship_32GB;
    if (mib >= 21500) return VramTier::Enthusiast_24GB;
    if (mib >= 14500) return VramTier::High_16GB;
    if (mib >= 9500)  return VramTier::Standard_12GB;
    return VramTier::Compact_8GB;
}

IDXGIFactory4* OpenSystemDxgiFactory4(IDXGISwapChain* swapChain) {
    IDXGIFactory4* fac4 = nullptr;
    if (swapChain && SUCCEEDED(swapChain->GetParent(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&fac4))) && fac4) {
        return fac4;
    }
    HMODULE hDxgi = hook::LoadSystem32Module(L"dxgi.dll");
    if (!hDxgi) return nullptr;
    using PFN_CreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
    auto fnCreate = reinterpret_cast<PFN_CreateDXGIFactory1>(GetProcAddress(hDxgi, "CreateDXGIFactory1"));
    if (fnCreate) {
        fnCreate(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&fac4));
    }
    return fac4;
}

void PopulateAdapterInfoByLuid(LUID luid, IDXGISwapChain* swapChain, RuntimeGpuCapabilities& caps) {
    caps.adapterLuid = luid;
    IDXGIFactory4* fac4 = OpenSystemDxgiFactory4(swapChain);
    if (!fac4) return;

    IDXGIAdapter1* adp1 = nullptr;
    if (SUCCEEDED(fac4->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adp1))) && adp1) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adp1->GetDesc1(&desc))) {
            caps.vendorId           = desc.VendorId;
            caps.deviceId           = desc.DeviceId;
            caps.dedicatedVramBytes = desc.DedicatedVideoMemory;
            caps.dedicatedVramMiB   = desc.DedicatedVideoMemory / (1024ULL * 1024ULL);
            char utf8Name[128]{};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8Name, sizeof(utf8Name), nullptr, nullptr);
            caps.adapterName = utf8Name;
        }
        IDXGIAdapter3* adp3 = nullptr;
        if (SUCCEEDED(adp1->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adp3))) && adp3) {
            DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
            if (SUCCEEDED(adp3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
                caps.vramBudgetBytes = vmi.Budget;
                caps.vramUsageBytes  = vmi.CurrentUsage;
            }
            adp3->Release();
        }
        adp1->Release();
    }
    fac4->Release();
    const uint64_t effectiveMiB = std::max(caps.dedicatedVramBytes, caps.vramBudgetBytes) / (1024ULL * 1024ULL);
    caps.vramTier = ClassifyVramTier(effectiveMiB);
}

void ProbeNvencOnAdapterLuid(LUID luid, IDXGISwapChain* swapChain, RuntimeGpuCapabilities& caps) {
    if (caps.vendorId != 0x10DE) {
        caps.zeroCopyGateReason = "non_nvidia_vendor";
        return;
    }

    HMODULE hNvEnc = hook::LoadSystem32Module(L"nvEncodeAPI64.dll");
    HMODULE hD3d11 = hook::LoadSystem32Module(L"d3d11.dll");
    if (!hNvEnc || !hD3d11) {
        caps.zeroCopyGateReason = "nvEncodeAPI64_or_d3d11_missing";
        return;
    }

    using PFN_GetMaxVer  = NVENCSTATUS(NVENCAPI*)(uint32_t*);
    using PFN_CreateInst = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
    auto fnMaxVer      = reinterpret_cast<PFN_GetMaxVer>(GetProcAddress(hNvEnc, "NvEncodeAPIGetMaxSupportedVersion"));
    auto fnCreate      = reinterpret_cast<PFN_CreateInst>(GetProcAddress(hNvEnc, "NvEncodeAPICreateInstance"));
    auto fnD3D11Create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(hD3d11, "D3D11CreateDevice"));
    if (!fnMaxVer || !fnCreate || !fnD3D11Create) {
        caps.zeroCopyGateReason = "nvenc_entrypoints_missing";
        return;
    }

    uint32_t rawVer = 0;
    if (fnMaxVer(&rawVer) != NV_ENC_SUCCESS) {
        caps.zeroCopyGateReason = "NvEncodeAPIGetMaxSupportedVersion_failed";
        return;
    }

    caps.nvencDllPresent  = true;
    caps.nvencDriverMajor = (rawVer >> 4);
    caps.nvencDriverMinor = (rawVer & 0xFu);

    // STRICT ABI SAFETY GATE (`C5`):
    // `native/third_party/nvEncodeAPI.h` uses SDK 13.0 / 13.1 struct revisions & bit-depth layout
    // (`NV_ENC_CONFIG_VER=9`, `NV_ENC_PRESET_CONFIG_VER=5`, `NV_ENC_INITIALIZE_PARAMS_VER=7`, `NV_ENC_PIC_PARAMS_VER=7`).
    // Older 12.x drivers use incompatible `NV_ENC_CONFIG_VER=8` bitfield offsets. Therefore we strictly gate
    // direct Zero-Copy on driver NVENC API >= 13.0 and cleanly route < 13.0 drivers to CopyQueue + FFmpeg NVENC!
    if (caps.nvencDriverMajor < 13) {
        caps.zeroCopyGateReason = "driver_nvenc_api_<13.0_uses_copyqueue_ffmpeg_nvenc_fallback";
        return;
    }

    const uint32_t useMaj = 13u;
    const uint32_t useMin = (caps.nvencDriverMajor > 13 || caps.nvencDriverMinor >= 1) ? 1u : 0u;
    const uint32_t apiVer = useMaj | (useMin << 24);

    IDXGIFactory4* fac4 = OpenSystemDxgiFactory4(swapChain);
    IDXGIAdapter1* probeAdapter = nullptr;
    if (fac4) {
        fac4->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&probeAdapter));
        fac4->Release();
    }
    if (!probeAdapter) {
        caps.zeroCopyGateReason = "EnumAdapterByLuid_failed";
        return;
    }

    ID3D11Device* probeD3D11 = nullptr;
    ID3D11DeviceContext* probeCtx = nullptr;
    D3D_FEATURE_LEVEL flReq = D3D_FEATURE_LEVEL_11_1;
    D3D_FEATURE_LEVEL flOut{};
    HRESULT d11Hr = fnD3D11Create(
        probeAdapter,
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        &flReq, 1,
        D3D11_SDK_VERSION,
        &probeD3D11, &flOut, &probeCtx);
    probeAdapter->Release();

    if (FAILED(d11Hr) || !probeD3D11 || !probeCtx) {
        caps.zeroCopyGateReason = "D3D11CreateDevice_11_1_failed";
        return;
    }

    ID3D11Device5* dev5 = nullptr;
    probeD3D11->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&dev5));
    const bool hasDev5 = (dev5 != nullptr);
    if (dev5) dev5->Release();

    NV_ENCODE_API_FUNCTION_LIST fnList{};
    fnList.version = MakeNvStructVer(apiVer, 2, false);
    if (fnCreate(&fnList) != NV_ENC_SUCCESS || !fnList.nvEncOpenEncodeSessionEx) {
        probeCtx->Release();
        probeD3D11->Release();
        caps.zeroCopyGateReason = "NvEncodeAPICreateInstance_failed";
        return;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version    = MakeNvStructVer(apiVer, 1, false);
    openParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    openParams.device     = probeD3D11;
    openParams.apiVersion = apiVer;

    void* enc = nullptr;
    if (fnList.nvEncOpenEncodeSessionEx(&openParams, &enc) != NV_ENC_SUCCESS || !enc) {
        probeCtx->Release();
        probeD3D11->Release();
        caps.zeroCopyGateReason = "nvEncOpenEncodeSessionEx_failed";
        return;
    }

    uint32_t guidCount = 0;
    std::vector<GUID> guids;
    if (fnList.nvEncGetEncodeGUIDCount(enc, &guidCount) == NV_ENC_SUCCESS && guidCount > 0 && guidCount <= 32) {
        guids.resize(guidCount);
        uint32_t fetched = 0;
        if (fnList.nvEncGetEncodeGUIDs(enc, guids.data(), guidCount, &fetched) == NV_ENC_SUCCESS) {
            guids.resize(fetched);
        } else {
            guids.clear();
        }
    }

    auto queryCodecCaps = [&](const GUID& codecGuid) -> NvCodecCaps {
        NvCodecCaps cc{};
        for (const GUID& g : guids) {
            if (GuidEquals(g, codecGuid)) { cc.supported = true; break; }
        }
        if (!cc.supported) return cc;

        auto qCap = [&](NV_ENC_CAPS capEnum) -> int {
            NV_ENC_CAPS_PARAM cp{};
            cp.version     = MakeNvStructVer(apiVer, 1, false);
            cp.capsToQuery = capEnum;
            int val = 0;
            return (fnList.nvEncGetEncodeCaps(enc, codecGuid, &cp, &val) == NV_ENC_SUCCESS) ? val : 0;
        };

        // Verify actual struct-version preset config acceptance on this driver (`C5`)!
        NV_ENC_PRESET_CONFIG presetCfg{};
        presetCfg.version           = MakeNvStructVer(apiVer, 5, true);
        presetCfg.presetCfg.version = MakeNvStructVer(apiVer, 9, true);
        const NV_ENC_TUNING_INFO tuneTest = NV_ENC_TUNING_INFO_HIGH_QUALITY;
        if (fnList.nvEncGetEncodePresetConfigEx(enc, codecGuid, NV_ENC_PRESET_P4_GUID, tuneTest, &presetCfg) != NV_ENC_SUCCESS) {
            cc.supported = false;
            return cc;
        }

        // Check UHQ preset support explicitly per codec
        NV_ENC_PRESET_CONFIG uhqCfg{};
        uhqCfg.version           = MakeNvStructVer(apiVer, 5, true);
        uhqCfg.presetCfg.version = MakeNvStructVer(apiVer, 9, true);
        cc.supportsUhq = (fnList.nvEncGetEncodePresetConfigEx(
            enc, codecGuid, NV_ENC_PRESET_P6_GUID, NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY, &uhqCfg) == NV_ENC_SUCCESS);

        cc.supports10Bit          = (qCap(NV_ENC_CAPS_SUPPORT_10BIT_ENCODE) != 0);
        cc.supportsYuv422         = (qCap(NV_ENC_CAPS_SUPPORT_YUV422_ENCODE) != 0);
        cc.supportsYuv444         = (qCap(NV_ENC_CAPS_SUPPORT_YUV444_ENCODE) != 0);
        cc.supportsAsync          = (qCap(NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT) != 0);
        cc.supportsTemporalFilter = (qCap(NV_ENC_CAPS_SUPPORT_TEMPORAL_FILTER) != 0);
        cc.supportsLookahead      = (qCap(NV_ENC_CAPS_SUPPORT_LOOKAHEAD) != 0);
        cc.maxLookaheadLevel      = qCap(NV_ENC_CAPS_SUPPORT_LOOKAHEAD_LEVEL);
        cc.maxBFrames             = qCap(NV_ENC_CAPS_NUM_MAX_BFRAMES);

        int minW = qCap(NV_ENC_CAPS_WIDTH_MIN);
        int minH = qCap(NV_ENC_CAPS_HEIGHT_MIN);
        int maxW = qCap(NV_ENC_CAPS_WIDTH_MAX);
        int maxH = qCap(NV_ENC_CAPS_HEIGHT_MAX);
        cc.minWidth  = static_cast<uint32_t>(minW > 0 ? minW : 128);
        cc.minHeight = static_cast<uint32_t>(minH > 0 ? minH : 128);
        cc.maxWidth  = static_cast<uint32_t>(maxW > 0 ? maxW : 4096);
        cc.maxHeight = static_cast<uint32_t>(maxH > 0 ? maxH : 4096);

        uint32_t fmtCount = 0;
        if (fnList.nvEncGetInputFormatCount && fnList.nvEncGetInputFormats &&
            fnList.nvEncGetInputFormatCount(enc, codecGuid, &fmtCount) == NV_ENC_SUCCESS && fmtCount > 0 && fmtCount <= 64)
        {
            std::vector<NV_ENC_BUFFER_FORMAT> fmts(fmtCount);
            uint32_t fmtFetched = 0;
            if (fnList.nvEncGetInputFormats(enc, codecGuid, fmts.data(), fmtCount, &fmtFetched) == NV_ENC_SUCCESS) {
                for (uint32_t i = 0; i < fmtFetched; ++i) {
                    if (fmts[i] == NV_ENC_BUFFER_FORMAT_ARGB)   cc.supportsArgbInput   = true;
                    if (fmts[i] == NV_ENC_BUFFER_FORMAT_ABGR)   cc.supportsAbgrInput   = true;
                    if (fmts[i] == NV_ENC_BUFFER_FORMAT_ABGR10) cc.supportsAbgr10Input = true;
                }
            }
        }

        int eng = qCap(NV_ENC_CAPS_NUM_ENCODER_ENGINES);
        if (eng > caps.numNvencEngines) caps.numNvencEngines = eng;
        return cc;
    };

    caps.av1Caps  = queryCodecCaps(NV_ENC_CODEC_AV1_GUID);
    caps.hevcCaps = queryCodecCaps(NV_ENC_CODEC_HEVC_GUID);
    caps.h264Caps = queryCodecCaps(NV_ENC_CODEC_H264_GUID);

    fnList.nvEncDestroyEncoder(enc);
    probeCtx->Release();
    probeD3D11->Release();

    const bool anyCodecOk = caps.av1Caps.supported || caps.hevcCaps.supported || caps.h264Caps.supported;
    if (!hasDev5 || !anyCodecOk) {
        caps.zeroCopyGateReason = !hasDev5 ? "ID3D11Device5_shared_fence_unavailable" : "no_nvenc_codec_preset_validated";
        return;
    }

    caps.numNvencEngines       = std::max(1, caps.numNvencEngines);
    caps.supportsD3D12ZeroCopy = true;
    caps.supportsD3D11ZeroCopy = true;
    caps.zeroCopyGateReason    = "ready";

    const NvCodecCaps& primary = caps.av1Caps.supported ? caps.av1Caps : (caps.hevcCaps.supported ? caps.hevcCaps : caps.h264Caps);
    caps.supportsAv1            = caps.av1Caps.supported;
    caps.supportsHevc           = caps.hevcCaps.supported;
    caps.supports10Bit          = caps.av1Caps.supports10Bit || caps.hevcCaps.supports10Bit;
    caps.supportsYuv422         = caps.hevcCaps.supportsYuv422 || caps.h264Caps.supportsYuv422;
    caps.supportsYuv444         = caps.hevcCaps.supportsYuv444 || caps.h264Caps.supportsYuv444;
    caps.supportsUhqTuning      = caps.av1Caps.supportsUhq || caps.hevcCaps.supportsUhq;
    caps.supportsTemporalFilter = caps.av1Caps.supportsTemporalFilter || caps.hevcCaps.supportsTemporalFilter;
    caps.supportsAsyncEncode    = primary.supportsAsync;
    caps.maxLookaheadLevel      = std::max(caps.av1Caps.maxLookaheadLevel, caps.hevcCaps.maxLookaheadLevel);
    caps.maxWidth               = static_cast<int>(primary.maxWidth);
    caps.maxHeight              = static_cast<int>(primary.maxHeight);

    caps.recommendedSplitStrips = static_cast<uint32_t>(std::clamp(caps.numNvencEngines, 1, 4));
    caps.recommendedFastCodec   = caps.supportsAv1 ? "av1" : (caps.supportsHevc ? "hevc" : "h264");
}

void FinalizeRingDefaults(RuntimeGpuCapabilities& caps) {
    // Continuous scaling over effective VRAM capacity (`max(DedicatedVideoMemory, DXGI Local Budget)` so UMA/APUs
    // and any discrete VRAM size from 1 GiB to 128+ GiB scale smoothly without arbitrary bucket cliffs).
    const uint64_t effectiveMiB = std::max(caps.dedicatedVramBytes, caps.vramBudgetBytes) / (1024ULL * 1024ULL);
    caps.recommendedZeroCopyRingSlots = std::clamp<uint32_t>(static_cast<uint32_t>(3ULL + effectiveMiB / 7168ULL), 3u, 6u);
    caps.recommendedReadbackRingSlots = std::clamp<uint32_t>(static_cast<uint32_t>(4ULL + effectiveMiB / 5120ULL), 4u, 8u);
    if (caps.vendorId != 0x10DE) {
        caps.recommendedSplitStrips = 1;
        caps.recommendedFastCodec   = "hevc";
    }
}

} // namespace

const char* VramTierToString(VramTier tier) {
    switch (tier) {
        case VramTier::Compact_8GB:     return "compact_8gb";
        case VramTier::Standard_12GB:   return "standard_12gb";
        case VramTier::High_16GB:       return "high_16gb";
        case VramTier::Enthusiast_24GB: return "enthusiast_24gb";
        case VramTier::Flagship_32GB:   return "flagship_32gb_plus";
    }
    return "standard_12gb";
}

const NvCodecCaps& GetCodecCapsForName(const RuntimeGpuCapabilities& caps, const std::string& codec) {
    if (codec == "av1")  return caps.av1Caps;
    if (codec == "h264") return caps.h264Caps;
    return caps.hevcCaps;
}

namespace {
SRWLOCK        g_vramAdpLock = SRWLOCK_INIT;
LUID           g_vramAdpLuid{};
IDXGIAdapter3* g_vramAdp3    = nullptr;
} // namespace

void InvalidateCachedVramAdapter() {
    AcquireSRWLockExclusive(&g_vramAdpLock);
    IDXGIAdapter3* old = g_vramAdp3;
    g_vramAdp3 = nullptr;
    g_vramAdpLuid = LUID{};
    ReleaseSRWLockExclusive(&g_vramAdpLock);
    if (old) old->Release();
}

bool QueryLiveVramBudget(LUID adapterLuid, uint64_t& outBudgetBytes, uint64_t& outUsageBytes) {
    outBudgetBytes = 0;
    outUsageBytes  = 0;

    // Fast path (`PERF-06`): reuse cached IDXGIAdapter3 by Adapter LUID while still querying live DXGI memory info.
    IDXGIAdapter3* adp3 = nullptr;
    AcquireSRWLockShared(&g_vramAdpLock);
    if (g_vramAdp3 &&
        g_vramAdpLuid.LowPart == adapterLuid.LowPart &&
        g_vramAdpLuid.HighPart == adapterLuid.HighPart)
    {
        adp3 = g_vramAdp3;
        adp3->AddRef();
    }
    ReleaseSRWLockShared(&g_vramAdpLock);

    if (!adp3) {
        IDXGIFactory4* fac4 = OpenSystemDxgiFactory4(nullptr);
        if (!fac4) return false;
        IDXGIAdapter1* adp1 = nullptr;
        if (SUCCEEDED(fac4->EnumAdapterByLuid(adapterLuid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adp1))) && adp1) {
            adp1->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adp3));
            adp1->Release();
        }
        fac4->Release();
        if (!adp3) return false;

        AcquireSRWLockExclusive(&g_vramAdpLock);
        IDXGIAdapter3* prev = g_vramAdp3;
        g_vramAdp3    = adp3;
        g_vramAdp3->AddRef();
        g_vramAdpLuid = adapterLuid;
        ReleaseSRWLockExclusive(&g_vramAdpLock);
        if (prev) prev->Release();
    }

    DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
    const HRESULT hr = adp3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi);
    adp3->Release();
    if (SUCCEEDED(hr)) {
        outBudgetBytes = vmi.Budget;
        outUsageBytes  = vmi.CurrentUsage;
        return (vmi.Budget > 0);
    }

    InvalidateCachedVramAdapter();
    return false;
}

bool CanAllocateCaptureTexture(LUID luid, uint64_t bytes) {
    uint64_t budget = 0, usage = 0;
    return QueryLiveVramBudget(luid, budget, usage) && usage < budget &&
           bytes <= (budget - usage) * 3 / 4;
}

namespace {
std::atomic<bool>     g_testMemOverride{ false };
std::atomic<uint64_t> g_testAvailPhysBytes{ 0 };
std::atomic<uint64_t> g_testAvailCommitBytes{ 0 };
} // namespace

void SetTestSystemMemoryOverride(bool enabled, uint64_t availPhysBytes, uint64_t availCommitBytes) {
    g_testAvailPhysBytes.store(availPhysBytes, std::memory_order_relaxed);
    g_testAvailCommitBytes.store(availCommitBytes, std::memory_order_relaxed);
    g_testMemOverride.store(enabled, std::memory_order_release);
}

bool QuerySystemMemorySnapshot(SystemMemorySnapshot& outSnap) {
    outSnap = SystemMemorySnapshot{};
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        outSnap.valid            = true;
        outSnap.availPhysBytes   = static_cast<uint64_t>(ms.ullAvailPhys);
        outSnap.totalPhysBytes   = static_cast<uint64_t>(ms.ullTotalPhys);
        outSnap.availCommitBytes = static_cast<uint64_t>(ms.ullAvailPageFile);
        outSnap.totalCommitBytes = static_cast<uint64_t>(ms.ullTotalPageFile);
    }
    if (g_testMemOverride.load(std::memory_order_acquire)) {
        outSnap.valid            = true;
        outSnap.availPhysBytes   = g_testAvailPhysBytes.load(std::memory_order_relaxed);
        outSnap.availCommitBytes = g_testAvailCommitBytes.load(std::memory_order_relaxed);
    }
    return outSnap.valid;
}

bool CanAllocateReadbackBuffer(LUID luid, bool isUma, uint64_t bytes, SystemMemorySnapshot* outSnap) {
    if (outSnap) *outSnap = SystemMemorySnapshot{};
    if (isUma) {
        return CanAllocateCaptureTexture(luid, bytes);
    }
    // `D3D12_HEAP_TYPE_READBACK` and `D3D11_USAGE_STAGING` on discrete GPUs are backed by WDDM shared
    // system commit (RAM + pagefile, 0 bytes dedicated VRAM). On heavy AAA games Windows routinely keeps
    // `ullAvailPhys` near 100-600 MiB and trims idle background working sets to the pagefile only on demand;
    // therefore gate on system commit headroom (`ullAvailPageFile`) with a 256 MiB reserve and let the D3D
    // allocator (`CreateCommittedResource` / `CreateTexture2D`) remain authoritative if WDDM returns OOM.
    SystemMemorySnapshot snap{};
    if (!QuerySystemMemorySnapshot(snap)) {
        return true;
    }
    if (outSnap) *outSnap = snap;
    constexpr uint64_t kMinCommitReserve = 256ULL * 1024ULL * 1024ULL;
    auto hasHeadroom = [&](const SystemMemorySnapshot& s) -> bool {
        return s.availCommitBytes > kMinCommitReserve && bytes <= (s.availCommitBytes - kMinCommitReserve);
    };
    if (hasHeadroom(snap)) {
        return true;
    }
    // `GlobalMemoryStatusEx().ullAvailPageFile` reports only the *current* commit limit, not the maximum
    // expandable limit when Windows automatic/dynamic pagefile growth is enabled. On heavy games (e.g. E33
    // 5K readback), `availCommit` can briefly dip below `bytes + 256 MiB` right before Windows extends
    // `pagefile.sys` by ~1 GiB on the next commit request. Perform a bounded, zero-touch `VirtualAlloc`
    // probe for `bytes + kMinCommitReserve` (skipped under test memory overrides) and immediately release
    // it: on a fixed/exhausted pagefile it fails atomically with 0 bytes committed; on an expandable
    // pagefile it lets the OS extend the commit limit before we re-check headroom.
    constexpr uint64_t kMaxExpandProbeBytes = 512ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kProbeFailCooldownMs = 1000ULL;
    static std::atomic<uint64_t> s_lastProbeFailTickMs{ 0 };
    if (!g_testMemOverride.load(std::memory_order_acquire) && bytes <= kMaxExpandProbeBytes) {
        const uint64_t nowMs = GetTickCount64();
        const uint64_t lastFailMs = s_lastProbeFailTickMs.load(std::memory_order_relaxed);
        if (lastFailMs == 0 || nowMs < lastFailMs || (nowMs - lastFailMs) >= kProbeFailCooldownMs) {
            const SIZE_T probeBytes = static_cast<SIZE_T>((bytes > 0 ? bytes : 4096ULL) + kMinCommitReserve);
            if (void* probe = VirtualAlloc(nullptr, probeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
                VirtualFree(probe, 0, MEM_RELEASE);
                s_lastProbeFailTickMs.store(0, std::memory_order_relaxed);
                if (QuerySystemMemorySnapshot(snap) && outSnap) {
                    *outSnap = snap;
                }
            } else {
                s_lastProbeFailTickMs.store(nowMs ? nowMs : 1ULL, std::memory_order_relaxed);
            }
        }
    }
    return hasHeadroom(snap);
}

uint32_t ComputeBudgetAwareRingSlots(const RuntimeGpuCapabilities& caps, size_t bytesPerSlot, bool isZeroCopy, bool lowVram) {
    const uint32_t minSlots = 3u;
    const uint32_t baseRec  = isZeroCopy ? caps.recommendedZeroCopyRingSlots : caps.recommendedReadbackRingSlots;
    if (lowVram) return minSlots;

    uint64_t budget = 0, usage = 0;
    if (QueryLiveVramBudget(caps.adapterLuid, budget, usage) && budget > 0 && bytesPerSlot > 0) {
        const uint64_t headroom = (budget > usage) ? (budget - usage) : 0;
        // Proportional WDDM residency cushion (~6.25% of live DXGI budget, clamped [64 MiB, 512 MiB])
        // so arbitrary VRAM capacities (from 2 GiB iGPUs to 96 GiB workstation GPUs) scale continuously.
        const uint64_t cushion = std::clamp<uint64_t>(budget / 16ULL, 64ULL * 1024ULL * 1024ULL, 512ULL * 1024ULL * 1024ULL);
        if (headroom <= cushion + 3ULL * bytesPerSlot) {
            return minSlots;
        }
        const uint64_t usablePool = (headroom - cushion) / 4ULL;
        const uint32_t maxByHeadroom = static_cast<uint32_t>(std::max<uint64_t>(minSlots, usablePool / bytesPerSlot));
        return std::clamp<uint32_t>(std::min<uint32_t>(baseRec, maxByHeadroom), minSlots, 8u);
    }
    return std::clamp<uint32_t>(baseRec, minSlots, 8u);
}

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
    const ZeroCopyEncodeFootprintHints& encHints)
{
    SessionVramBudgetPlan plan{};
    const uint64_t outPx        = static_cast<uint64_t>(outW) * outH;
    const uint64_t slotBytes    = outPx * 4ULL;
    const uint64_t scratchBytes = needsScratchAndUav ? (static_cast<uint64_t>(srcW) * srcH * std::max(4u, srcBpp)) : 0ULL;
    const uint64_t uavBytes     = needsScratchAndUav ? slotBytes : 0ULL;

    // Scale NVENC internal working-set estimate continuously with `outW * outH` AND actual active encoder features
    // (compact single-pass vs P4..P7 HQ multi-ref/qres/AQ, full-res two-pass, temporal AQ, and 4:2:2/4:4:4 recon planes):
    uint64_t nvencBpp   = 3ULL;
    uint64_t nvencFixed = 24ULL * 1024ULL * 1024ULL;
    if (encHints.quarterResOrHq) {
        nvencBpp   += 3ULL;
        nvencFixed += 16ULL * 1024ULL * 1024ULL;
    }
    if (encHints.fullResMultipass) {
        nvencBpp   += 4ULL;
        nvencFixed += 16ULL * 1024ULL * 1024ULL;
    }
    if (encHints.temporalAq) {
        nvencBpp   += 3ULL;
        nvencFixed += 12ULL * 1024ULL * 1024ULL;
    }
    if (encHints.highChroma) {
        nvencBpp   += 4ULL;
        nvencFixed += 12ULL * 1024ULL * 1024ULL;
    }
    const uint64_t nvencBaseEst = wantZeroCopy ? (outPx * nvencBpp + nvencFixed) : 0ULL;
    const uint64_t uhqExtraEst  = (wantZeroCopy && wantUhq) ? (outPx * 24ULL + 96ULL * 1024ULL * 1024ULL) : 0ULL;

    const bool hasLive = QueryLiveVramBudget(caps.adapterLuid, plan.liveBudgetBytes, plan.liveUsageBytes) && plan.liveBudgetBytes > 0;
    if (hasLive) {
        plan.headroomBytes = (plan.liveBudgetBytes > plan.liveUsageBytes) ? (plan.liveBudgetBytes - plan.liveUsageBytes) : 0ULL;
    } else {
        plan.canFitZeroCopy = false;
        plan.ringSlots = 3;
        plan.allowUhqLookahead = false;
        plan.note = "live_vram_budget_unavailable";
        return plan;
    }

    const uint64_t safetyCushion = std::clamp<uint64_t>(plan.liveBudgetBytes / 16ULL, 64ULL * 1024ULL * 1024ULL, 384ULL * 1024ULL * 1024ULL);
    const uint64_t minZcReserve  = std::clamp<uint64_t>(plan.liveBudgetBytes / 64ULL, 16ULL * 1024ULL * 1024ULL, 64ULL * 1024ULL * 1024ULL);
    const uint64_t critThreshold = std::clamp<uint64_t>(plan.liveBudgetBytes / 32ULL, 32ULL * 1024ULL * 1024ULL, 160ULL * 1024ULL * 1024ULL);
    const uint64_t min3SlotZc    = 3ULL * slotBytes + scratchBytes + uavBytes + nvencBaseEst;

    if (hasLive && plan.headroomBytes < min3SlotZc + minZcReserve) {
        plan.canFitZeroCopy = false;
        plan.allowUhqLookahead = false;
        plan.ringSlots = 3;
        plan.budgetCritical = (plan.headroomBytes < critThreshold);
        plan.estimatedPoolBytes = scratchBytes + 3ULL * ((static_cast<uint64_t>(outW) * outH * 3ULL) / 2ULL);
        plan.note = plan.budgetCritical ? "vram_budget_critical_compact_nv12" : "vram_headroom_tight_downgrade_to_nv12";
        return plan;
    }

    plan.canFitZeroCopy = wantZeroCopy;
    if (lowVram) {
        plan.ringSlots         = 3;
        plan.allowUhqLookahead = false;
        plan.estimatedPoolBytes= 3ULL * slotBytes + scratchBytes + uavBytes + nvencBaseEst;
        return plan;
    }

    uint32_t recSlots = ComputeBudgetAwareRingSlots(caps, static_cast<size_t>( std::max<uint64_t>(1ULL, slotBytes) ), wantZeroCopy, false);
    if (wantUhq && caps.supportsUhqTuning) {
        const uint64_t uhqTotal = std::max<uint64_t>(5ULL, recSlots) * slotBytes + scratchBytes + uavBytes + nvencBaseEst + uhqExtraEst;
        if (plan.headroomBytes > uhqTotal + safetyCushion) {
            plan.allowUhqLookahead  = true;
            plan.ringSlots          = std::max<uint32_t>(5u, recSlots);
            plan.estimatedPoolBytes = uhqTotal;
            return plan;
        }
        plan.note = "uhq_downgraded_due_to_vram_budget";
    }

    plan.allowUhqLookahead  = false;
    plan.ringSlots          = recSlots;
    plan.estimatedPoolBytes = static_cast<uint64_t>(recSlots) * slotBytes + scratchBytes + uavBytes + nvencBaseEst;
    return plan;
}

RuntimeGpuCapabilities ProbeD3D12GpuCapabilities(ID3D12Device* device, IDXGISwapChain* swapChain) {
    static SRWLOCK s_lock = SRWLOCK_INIT;
    static std::vector<RuntimeGpuCapabilities> s_cache;

    if (!device) return RuntimeGpuCapabilities{};
    const LUID luid = device->GetAdapterLuid();

    AcquireSRWLockShared(&s_lock);
    for (const auto& entry : s_cache) {
        if (entry.adapterLuid.LowPart == luid.LowPart && entry.adapterLuid.HighPart == luid.HighPart &&
            (entry.supportsCopyQueue || entry.supportsComputePrepass))
        {
            RuntimeGpuCapabilities copy = entry;
            ReleaseSRWLockShared(&s_lock);
            return copy;
        }
    }
    ReleaseSRWLockShared(&s_lock);

    RuntimeGpuCapabilities caps{};
    PopulateAdapterInfoByLuid(luid, swapChain, caps);

    D3D12_FEATURE_DATA_ARCHITECTURE arch{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch)))) {
        caps.isUmaArchitecture = (arch.UMA == TRUE);
        caps.umaKnown = true;
    }

    auto checkTypedUavStore = [&](DXGI_FORMAT fmt) -> bool {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{ fmt, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE };
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs)))) return false;
        return (fs.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0 &&
               (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
    };
    caps.uavStoreRgba8 = checkTypedUavStore(DXGI_FORMAT_R8G8B8A8_UNORM);
    caps.uavStoreR10   = checkTypedUavStore(DXGI_FORMAT_R10G10B10A2_UNORM);
    caps.uavStoreBgra8 = checkTypedUavStore(DXGI_FORMAT_B8G8R8A8_UNORM);

    // Dedicated Copy Queue is beneficial on discrete GPUs; on UMA iGPUs/APUs single-queue avoids an extra memory hop (`P2`).
    if (!caps.isUmaArchitecture) {
        D3D12_COMMAND_QUEUE_DESC cqDesc{};
        cqDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        ID3D12CommandQueue* testCopyQ = nullptr;
        if (SUCCEEDED(device->CreateCommandQueue(&cqDesc, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&testCopyQ))) && testCopyQ) {
            caps.supportsCopyQueue = true;
            testCopyQ->Release();
        }
    }
    HMODULE hD3d12 = hook::LoadSystem32Module(L"d3d12.dll");
    caps.supportsComputePrepass = (hD3d12 != nullptr && GetProcAddress(hD3d12, "D3D12SerializeRootSignature") != nullptr);

    ProbeNvencOnAdapterLuid(luid, swapChain, caps);
    FinalizeRingDefaults(caps);

    AcquireSRWLockExclusive(&s_lock);
    bool updated = false;
    for (auto& entry : s_cache) {
        if (entry.adapterLuid.LowPart == luid.LowPart && entry.adapterLuid.HighPart == luid.HighPart) {
            entry = caps;
            updated = true;
            break;
        }
    }
    if (!updated) s_cache.push_back(caps);
    ReleaseSRWLockExclusive(&s_lock);
    return caps;
}

RuntimeGpuCapabilities ProbeD3D11GpuCapabilities(ID3D11Device* device, IDXGISwapChain* swapChain) {
    static SRWLOCK s_lock11 = SRWLOCK_INIT;
    static std::vector<RuntimeGpuCapabilities> s_cache11;

    if (!device) return RuntimeGpuCapabilities{};

    LUID luid{};
    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) && dxgiDev) {
        IDXGIAdapter* adp = nullptr;
        if (SUCCEEDED(dxgiDev->GetAdapter(&adp)) && adp) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adp->GetDesc(&desc))) {
                luid = desc.AdapterLuid;
            }
            adp->Release();
        }
        dxgiDev->Release();
    }

    AcquireSRWLockShared(&s_lock11);
    for (const auto& entry : s_cache11) {
        if (entry.adapterLuid.LowPart == luid.LowPart && entry.adapterLuid.HighPart == luid.HighPart) {
            RuntimeGpuCapabilities copy = entry;
            ReleaseSRWLockShared(&s_lock11);
            return copy;
        }
    }
    ReleaseSRWLockShared(&s_lock11);

    RuntimeGpuCapabilities caps{};
    PopulateAdapterInfoByLuid(luid, swapChain, caps);
    {
        D3D11_FEATURE_DATA_D3D11_OPTIONS2 opt2{};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &opt2, sizeof(opt2)))) {
            caps.isUmaArchitecture = (opt2.UnifiedMemoryArchitecture != FALSE);
            caps.umaKnown = true;
        }
    }

    auto typedStore = [device](DXGI_FORMAT format) {
        D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{format, 0};
        return SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) &&
               (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE);
    };
    caps.uavStoreRgba8 = typedStore(DXGI_FORMAT_R8G8B8A8_UNORM);
    caps.uavStoreBgra8 = typedStore(DXGI_FORMAT_B8G8R8A8_UNORM);
    caps.uavStoreR10 = typedStore(DXGI_FORMAT_R10G10B10A2_UNORM);
    ID3D11Device5* dev5 = nullptr;
    device->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&dev5));
    const bool gameSupportsFence11 = (dev5 != nullptr);
    if (dev5) dev5->Release();

    ProbeNvencOnAdapterLuid(luid, swapChain, caps);
    if (!gameSupportsFence11) {
        caps.supportsD3D11ZeroCopy = false;
    }
    FinalizeRingDefaults(caps);

    AcquireSRWLockExclusive(&s_lock11);
    s_cache11.push_back(caps);
    ReleaseSRWLockExclusive(&s_lock11);
    return caps;
}

std::string CapabilitiesToJson(const RuntimeGpuCapabilities& c) {
    std::ostringstream oss;
    oss << "{"
        << "\"vendor_id\":" << c.vendorId
        << ",\"device_id\":" << c.deviceId
        << ",\"vram_mib\":" << c.dedicatedVramMiB
        << ",\"vram_budget_mib\":" << (c.vramBudgetBytes / (1024ULL * 1024ULL))
        << ",\"vram_usage_mib\":" << (c.vramUsageBytes / (1024ULL * 1024ULL))
        << ",\"vram_tier\":\"" << VramTierToString(c.vramTier) << "\""
        << ",\"uma\":" << (c.isUmaArchitecture ? "true" : "false")
        << ",\"uma_known\":" << (c.umaKnown ? "true" : "false")
        << ",\"copy_queue\":" << (c.supportsCopyQueue ? "true" : "false")
        << ",\"compute_prepass\":" << (c.supportsComputePrepass ? "true" : "false")
        << ",\"uav_rgba8\":" << (c.uavStoreRgba8 ? "true" : "false")
        << ",\"uav_r10\":" << (c.uavStoreR10 ? "true" : "false")
        << ",\"uav_bgra8\":" << (c.uavStoreBgra8 ? "true" : "false")
        << ",\"nvenc_d3d12_zerocopy\":" << (c.supportsD3D12ZeroCopy ? "true" : "false")
        << ",\"nvenc_d3d11_zerocopy\":" << (c.supportsD3D11ZeroCopy ? "true" : "false")
        << ",\"zerocopy_gate\":\"" << c.zeroCopyGateReason << "\""
        << ",\"nvenc_api\":\"" << c.nvencDriverMajor << "." << c.nvencDriverMinor << "\""
        << ",\"nvenc_engines\":" << c.numNvencEngines
        << ",\"split_strips_cap\":" << c.recommendedSplitStrips
        << ",\"hw_av1\":" << (c.supportsAv1 ? "true" : "false")
        << ",\"hw_hevc\":" << (c.supportsHevc ? "true" : "false")
        << ",\"hw_10bit\":" << (c.supports10Bit ? "true" : "false")
        << ",\"hw_yuv422\":" << (c.supportsYuv422 ? "true" : "false")
        << ",\"hw_yuv444\":" << (c.supportsYuv444 ? "true" : "false")
        << ",\"hw_async\":" << (c.supportsAsyncEncode ? "true" : "false")
        << ",\"hw_uhq\":" << (c.supportsUhqTuning ? "true" : "false")
        << ",\"hw_temporal_filter\":" << (c.supportsTemporalFilter ? "true" : "false")
        << ",\"max_lookahead_level\":" << c.maxLookaheadLevel
        << ",\"max_encode_width\":" << c.maxWidth
        << ",\"max_encode_height\":" << c.maxHeight
        << ",\"codec_caps\":{"
        << "\"av1\":{\"supported\":" << (c.av1Caps.supported ? "true" : "false")
        << ",\"max_width\":" << c.av1Caps.maxWidth
        << ",\"max_height\":" << c.av1Caps.maxHeight
        << ",\"ten_bit\":" << (c.av1Caps.supports10Bit ? "true" : "false") << "}"
        << ",\"hevc\":{\"supported\":" << (c.hevcCaps.supported ? "true" : "false")
        << ",\"max_width\":" << c.hevcCaps.maxWidth
        << ",\"max_height\":" << c.hevcCaps.maxHeight
        << ",\"ten_bit\":" << (c.hevcCaps.supports10Bit ? "true" : "false") << "}"
        << ",\"h264\":{\"supported\":" << (c.h264Caps.supported ? "true" : "false")
        << ",\"max_width\":" << c.h264Caps.maxWidth
        << ",\"max_height\":" << c.h264Caps.maxHeight
        << ",\"ten_bit\":" << (c.h264Caps.supports10Bit ? "true" : "false") << "}"
        << "}"
        << ",\"zerocopy_ring_slots\":" << c.recommendedZeroCopyRingSlots
        << ",\"readback_ring_slots\":" << c.recommendedReadbackRingSlots
        << "}";
    return oss.str();
}

} // namespace uecap

#include "nvenc_d3d12_zerocopy.h"
#include "encoder_pipe.h"
#include "minhook_lite.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace uecap {

namespace {

inline uint32_t NvVer(uint32_t apiVer, uint32_t structVer, bool flagTopBit = false) {
    return apiVer | (structVer << 16) | (0x7u << 28) | (flagTopBit ? (0x1u << 31) : 0u);
}

std::wstring QuoteW(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    for (wchar_t c : a) {
        if (c == L'\"') q += L"\\\"";
        else q.push_back(c);
    }
    q += L"\"";
    return q;
}

std::wstring ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

NV_ENC_BUFFER_FORMAT MapDxgiToNvEncFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
            return NV_ENC_BUFFER_FORMAT_ARGB;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return NV_ENC_BUFFER_FORMAT_ABGR;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return NV_ENC_BUFFER_FORMAT_ABGR10;
        default:
            return NV_ENC_BUFFER_FORMAT_UNDEFINED;
    }
}

bool CodecSupportsInputFormat(const NvCodecCaps& cc, NV_ENC_BUFFER_FORMAT fmt) {
    if (fmt == NV_ENC_BUFFER_FORMAT_ARGB)   return cc.supportsArgbInput;
    if (fmt == NV_ENC_BUFFER_FORMAT_ABGR)   return cc.supportsAbgrInput;
    if (fmt == NV_ENC_BUFFER_FORMAT_ABGR10) return cc.supportsAbgr10Input;
    return false;
}

// Spawn child process with explicit `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` (`Practical-Note`):
// guarantees ONLY the exact specified pipe handles are inherited by child `ffmpeg.exe`!
BOOL SpawnChildWithExplicitHandles(
    const std::wstring& exePath,
    std::wstring        cmdLine,
    HANDLE              hStdIn,
    HANDLE              hStdOutErr,
    DWORD               creationFlags,
    PROCESS_INFORMATION& outPi)
{
    std::vector<wchar_t> mutableCmd(cmdLine.begin(), cmdLine.end());
    mutableCmd.push_back(L'\0');

    HANDLE inheritList[2]{};
    DWORD handleCount = 0;
    if (hStdIn) inheritList[handleCount++] = hStdIn;
    if (hStdOutErr && hStdOutErr != hStdIn) inheritList[handleCount++] = hStdOutErr;

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (!InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize)) {
        return FALSE;
    }

    if (handleCount > 0) {
        if (!UpdateProcThreadAttribute(
                attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                inheritList, handleCount * sizeof(HANDLE), nullptr, nullptr))
        {
            DeleteProcThreadAttributeList(attrList);
            return FALSE;
        }
    }

    STARTUPINFOEXW siEx{};
    siEx.StartupInfo.cb          = sizeof(STARTUPINFOEXW);
    siEx.StartupInfo.dwFlags     = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    siEx.StartupInfo.wShowWindow = SW_HIDE;
    siEx.StartupInfo.hStdInput   = hStdIn;
    siEx.StartupInfo.hStdOutput  = hStdOutErr;
    siEx.StartupInfo.hStdError   = hStdOutErr;
    siEx.lpAttributeList         = attrList;

    BOOL ok = CreateProcessW(
        exePath.c_str(),
        mutableCmd.data(),
        nullptr, nullptr,
        handleCount > 0 ? TRUE : FALSE,
        creationFlags | EXTENDED_STARTUPINFO_PRESENT,
        nullptr, nullptr,
        &siEx.StartupInfo,
        &outPi);

    DeleteProcThreadAttributeList(attrList);
    return ok;
}

bool CreateOverlappedMuxPipe(HANDLE& outRead, HANDLE& outWrite, SECURITY_ATTRIBUTES& inheritable) {
    static std::atomic<unsigned long> s_muxPipeSeq{ 0 };
    wchar_t pipeName[128]{};
    std::swprintf(pipeName, 128, L"\\\\.\\pipe\\uecap_zc_mux_%lu_%lu", GetCurrentProcessId(), ++s_muxPipeSeq);
    outWrite = CreateNamedPipeW(
        pipeName,
        PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS,
        1, 4 * 1024 * 1024, 0, 0, nullptr);
    if (outWrite == INVALID_HANDLE_VALUE) {
        outWrite = nullptr;
        return false;
    }
    outRead = CreateFileW(pipeName, GENERIC_READ, 0, &inheritable, OPEN_EXISTING, 0, nullptr);
    if (outRead == INVALID_HANDLE_VALUE) {
        outRead = nullptr;
        CloseHandle(outWrite);
        outWrite = nullptr;
        return false;
    }
    return true;
}

} // namespace

NvEncD3D12ZeroCopy::~NvEncD3D12ZeroCopy() {
    Stop(3000);
}

bool NvEncD3D12ZeroCopy::Start(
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
    std::string&                        outError)
{
    Stop(2000);
    if (!d3d12Device || !caps.supportsD3D12ZeroCopy || !vramRingTextures || numRingTextures == 0 || !gpuInputFence || !gpuReleaseFence) {
        outError = "D3D12 Zero-Copy prerequisites not met (" + caps.zeroCopyGateReason + ")";
        return false;
    }

    const uint32_t slotCount = std::min<uint32_t>(numRingTextures, kMaxZeroCopySlots);
    HANDLE hInFence  = nullptr;
    HANDLE hRelFence = nullptr;
    HANDLE hTex[kMaxZeroCopySlots]{};

    auto closeTempHandles = [&]() {
        if (hInFence)  { CloseHandle(hInFence);  hInFence  = nullptr; }
        if (hRelFence) { CloseHandle(hRelFence); hRelFence = nullptr; }
        for (uint32_t i = 0; i < slotCount; ++i) {
            if (hTex[i]) { CloseHandle(hTex[i]); hTex[i] = nullptr; }
        }
    };

    HRESULT hr = d3d12Device->CreateSharedHandle(gpuInputFence, nullptr, GENERIC_ALL, nullptr, &hInFence);
    if (FAILED(hr) || !hInFence) {
        outError = "CreateSharedHandle(inputFence) failed hr=" + std::to_string(hr);
        return false;
    }
    hr = d3d12Device->CreateSharedHandle(gpuReleaseFence, nullptr, GENERIC_ALL, nullptr, &hRelFence);
    if (FAILED(hr) || !hRelFence) {
        closeTempHandles();
        outError = "CreateSharedHandle(releaseFence) failed hr=" + std::to_string(hr);
        return false;
    }

    for (uint32_t i = 0; i < slotCount; ++i) {
        hr = d3d12Device->CreateSharedHandle(vramRingTextures[i], nullptr, GENERIC_ALL, nullptr, &hTex[i]);
        if (FAILED(hr) || !hTex[i]) {
            closeTempHandles();
            outError = "CreateSharedHandle(VRAM texture[" + std::to_string(i) + "]) failed hr=" + std::to_string(hr);
            return false;
        }
    }

    bool ok = StartCommonFromSharedHandles(
        d3d12Device->GetAdapterLuid(), caps, cfg, modRoot,
        hTex, slotCount, hInFence, hRelFence, onSlotReleased, outSummaryName, outError);
    closeTempHandles();
    return ok;
}

bool NvEncD3D12ZeroCopy::StartD3D11(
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
    std::string&                        outError)
{
    Stop(2000);
    if (!d3d11Device || !caps.supportsD3D11ZeroCopy || !vramRingTextures || numRingTextures == 0 || !gpuInputFence || !gpuReleaseFence) {
        outError = "D3D11 Zero-Copy prerequisites not met (" + caps.zeroCopyGateReason + ")";
        return false;
    }

    const uint32_t slotCount = std::min<uint32_t>(numRingTextures, kMaxZeroCopySlots);
    HANDLE hInFence  = nullptr;
    HANDLE hRelFence = nullptr;
    HANDLE hTex[kMaxZeroCopySlots]{};

    auto closeTempHandles = [&]() {
        if (hInFence)  { CloseHandle(hInFence);  hInFence  = nullptr; }
        if (hRelFence) { CloseHandle(hRelFence); hRelFence = nullptr; }
        for (uint32_t i = 0; i < slotCount; ++i) {
            if (hTex[i]) { CloseHandle(hTex[i]); hTex[i] = nullptr; }
        }
    };

    if (FAILED(gpuInputFence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hInFence)) || !hInFence ||
        FAILED(gpuReleaseFence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hRelFence)) || !hRelFence)
    {
        closeTempHandles();
        outError = "ID3D11Fence::CreateSharedHandle failed";
        return false;
    }

    for (uint32_t i = 0; i < slotCount; ++i) {
        IDXGIResource1* res1 = nullptr;
        if (FAILED(vramRingTextures[i]->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(&res1))) || !res1) {
            closeTempHandles();
            outError = "QueryInterface(IDXGIResource1) failed on D3D11 shared texture";
            return false;
        }
        HRESULT thr = res1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hTex[i]);
        res1->Release();
        if (FAILED(thr) || !hTex[i]) {
            closeTempHandles();
            outError = "IDXGIResource1::CreateSharedHandle failed";
            return false;
        }
    }

    bool ok = StartCommonFromSharedHandles(
        caps.adapterLuid, caps, cfg, modRoot,
        hTex, slotCount, hInFence, hRelFence, onSlotReleased, outSummaryName, outError);
    closeTempHandles();
    return ok;
}

bool NvEncD3D12ZeroCopy::StartCommonFromSharedHandles(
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
    std::string&                        outError)
{
    if (caps.nvencDriverMajor < 13) {
        outError = "Driver NVENC API < 13.0; using fallback";
        return false;
    }
    if (m_anySlotQuarantined.load(std::memory_order_acquire)) {
        outError = "Previous NVENC session left quarantined resources; using safe fallback";
        return false;
    }

    m_nvBufFmt = MapDxgiToNvEncFormat(cfg.inputFormat);
    if (m_nvBufFmt == NV_ENC_BUFFER_FORMAT_UNDEFINED) {
        outError = "Unsupported DXGI format for NVENC direct input";
        return false;
    }

    auto pickWorkingCodec = [&](const std::string& reqCodec) -> std::string {
        auto usable = [&](const std::string& name) -> bool {
            const NvCodecCaps& cc = GetCodecCapsForName(caps, name);
            if (!cc.supported || (cfg.allow10Bit && !cc.supports10Bit)) return false;
            if (cfg.width < cc.minWidth || cfg.height < cc.minHeight ||
                cfg.width > cc.maxWidth || cfg.height > cc.maxHeight) {
                return false;
            }
            return CodecSupportsInputFormat(cc, m_nvBufFmt);
        };
        if (reqCodec == "auto" || reqCodec.empty()) {
            if (usable("av1"))  return "av1";
            if (usable("hevc")) return "hevc";
            if (usable("h264")) return "h264";
            return "";
        }
        if (usable(reqCodec)) return reqCodec;
        if (reqCodec == "av1" && usable("hevc")) return "hevc";
        if ((reqCodec == "av1" || reqCodec == "hevc") && usable("h264")) return "h264";
        return "";
    };

    // Explicit codec dimension precheck (`Stage B2` / §5.1): fail fast with actionable diagnostics
    // when caller explicitly requests `h264` beyond NVENC H.264 hardware ceiling (e.g. >4096x4096).
    if (cfg.codec == "h264") {
        const NvCodecCaps& h264Cc = GetCodecCapsForName(caps, "h264");
        if (!h264Cc.supported || cfg.width > h264Cc.maxWidth || cfg.height > h264Cc.maxHeight) {
            outError = "nvenc_codec_resolution_exceeded: explicit h264 " +
                       std::to_string(cfg.width) + "x" + std::to_string(cfg.height) +
                       " exceeds NVENC H.264 limit " +
                       std::to_string(h264Cc.maxWidth) + "x" + std::to_string(h264Cc.maxHeight) +
                       " (use hevc or av1)";
            return false;
        }
    }

    m_codec = pickWorkingCodec(cfg.codec);
    if (m_codec.empty()) {
        outError = "nvenc_codec_resolution_exceeded: requested " +
                   std::to_string(cfg.width) + "x" + std::to_string(cfg.height) +
                   " (" + (cfg.codec.empty() ? "auto" : cfg.codec) +
                   ") exceeds per-codec NVENC hardware capabilities";
        return false;
    }
    const NvCodecCaps& cc = GetCodecCapsForName(caps, m_codec);
    m_realtimeTimeline    = cfg.realtimeTimeline;
    m_fps                 = (cfg.fps > 0.1) ? cfg.fps : 60.0;
    m_onSlotReleased      = onSlotReleased;

    HMODULE hDxgi  = hook::LoadSystem32Module(L"dxgi.dll");
    HMODULE hD3d11 = hook::LoadSystem32Module(L"d3d11.dll");
    HMODULE hNv    = hook::LoadSystem32Module(L"nvEncodeAPI64.dll");
    if (!hDxgi || !hD3d11 || !hNv) {
        outError = "Required system graphics/NVENC DLL missing";
        return false;
    }

    using PFN_CreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
    auto fnCreateFac   = reinterpret_cast<PFN_CreateDXGIFactory1>(GetProcAddress(hDxgi, "CreateDXGIFactory1"));
    auto fnD3D11Create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(hD3d11, "D3D11CreateDevice"));

    IDXGIAdapter1* targetAdapter = nullptr;
    IDXGIFactory4* fac4 = nullptr;
    if (fnCreateFac && SUCCEEDED(fnCreateFac(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&fac4))) && fac4) {
        fac4->EnumAdapterByLuid(adapterLuid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&targetAdapter));
        fac4->Release();
    }
    if (!targetAdapter) {
        outError = "EnumAdapterByLuid failed for isolated encoder device";
        return false;
    }

    ID3D11Device* baseDev = nullptr;
    ID3D11DeviceContext* baseCtx = nullptr;
    D3D_FEATURE_LEVEL flOut{};
    D3D_FEATURE_LEVEL flReq = D3D_FEATURE_LEVEL_11_1;
    HRESULT d11Hr = fnD3D11Create(
        targetAdapter,
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        &flReq, 1,
        D3D11_SDK_VERSION,
        &baseDev, &flOut, &baseCtx);
    targetAdapter->Release();

    if (FAILED(d11Hr) || !baseDev || !baseCtx) {
        outError = "Failed to create isolated D3D11.1 encoder device";
        return false;
    }

    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(baseDev->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }

    baseDev->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&m_encDev11));
    baseCtx->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void**>(&m_encCtx11));
    baseDev->Release();
    baseCtx->Release();
    if (!m_encDev11 || !m_encCtx11) {
        outError = "ID3D11Device5 / ID3D11DeviceContext4 unavailable";
        Stop();
        return false;
    }

    if (FAILED(m_encDev11->OpenSharedFence(sharedInputFenceHandle, __uuidof(ID3D11Fence), reinterpret_cast<void**>(&m_sharedInFence11))) || !m_sharedInFence11 ||
        FAILED(m_encDev11->OpenSharedFence(sharedReleaseFenceHandle, __uuidof(ID3D11Fence), reinterpret_cast<void**>(&m_sharedRelFence11))) || !m_sharedRelFence11)
    {
        outError = "OpenSharedFence(input/release) failed";
        Stop();
        return false;
    }

    m_numSlots = std::min<uint32_t>(numRingTextures, kMaxZeroCopySlots);
    for (uint32_t i = 0; i < m_numSlots; ++i) {
        HRESULT thr = m_encDev11->OpenSharedResource1(sharedTexHandles[i], __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&m_sharedTex11[i]));
        if (FAILED(thr) || !m_sharedTex11[i]) {
            outError = "OpenSharedResource1(VRAM texture[" + std::to_string(i) + "]) failed hr=" + std::to_string(thr);
            Stop();
            return false;
        }
    }

    using PFN_CreateInst = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
    auto fnCreate = reinterpret_cast<PFN_CreateInst>(GetProcAddress(hNv, "NvEncodeAPICreateInstance"));
    const uint32_t useMaj = 13u;
    const uint32_t useMin = (caps.nvencDriverMajor > 13 || caps.nvencDriverMinor >= 1) ? 1u : 0u;
    m_apiVer = useMaj | (useMin << 24);

    std::memset(&m_fn, 0, sizeof(m_fn));
    m_fn.version = NvVer(m_apiVer, 2, false);
    if (!fnCreate || fnCreate(&m_fn) != NV_ENC_SUCCESS) {
        outError = "NvEncodeAPICreateInstance failed";
        Stop();
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version    = NvVer(m_apiVer, 1, false);
    openParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    openParams.device     = m_encDev11;
    openParams.apiVersion = m_apiVer;

    NVENCSTATUS st = m_fn.nvEncOpenEncodeSessionEx(&openParams, &m_encoder);
    if (st != NV_ENC_SUCCESS || !m_encoder) {
        outError = "nvEncOpenEncodeSessionEx failed (" + std::to_string(static_cast<int>(st)) + ")";
        Stop();
        return false;
    }

    GUID encodeGuid = NV_ENC_CODEC_HEVC_GUID;
    if (m_codec == "av1")       encodeGuid = NV_ENC_CODEC_AV1_GUID;
    else if (m_codec == "h264") encodeGuid = NV_ENC_CODEC_H264_GUID;

    // Continuous live-headroom check (`Perf #3`): choose lean `P2` surface pool based on actual live DXGI VRAM
    // headroom relative to the session's per-frame byte footprint, rather than discrete VRAM-size buckets.
    const uint64_t frameBytes = static_cast<uint64_t>(cfg.width) * cfg.height * 4ULL;
    uint64_t liveBudget = 0, liveUsage = 0;
    const bool hasLiveBudget = QueryLiveVramBudget(caps.adapterLuid, liveBudget, liveUsage) && liveBudget > 0;
    const uint64_t liveHeadroom = (hasLiveBudget && liveBudget > liveUsage) ? (liveBudget - liveUsage) : 0ULL;
    const uint64_t compactCushion = hasLiveBudget
        ? std::clamp<uint64_t>(liveBudget / 16ULL, 64ULL * 1024ULL * 1024ULL, 384ULL * 1024ULL * 1024ULL)
        : (256ULL * 1024ULL * 1024ULL);
    const bool isCompactVram = cfg.lowVram ||
                               (hasLiveBudget && liveHeadroom < 20ULL * frameBytes + compactCushion);
    const bool useRealUhq = (cfg.qualityMode == "master_uhq") &&
                            cfg.allowUhqLookahead &&
                            cc.supportsUhq &&
                            !isCompactVram;

    GUID presetGuid = isCompactVram ? NV_ENC_PRESET_P2_GUID : NV_ENC_PRESET_P5_GUID;
    NV_ENC_TUNING_INFO tuning = NV_ENC_TUNING_INFO_HIGH_QUALITY;

    if (cfg.qp == 0 && m_codec != "av1") {
        tuning = NV_ENC_TUNING_INFO_LOSSLESS;
    } else if (cfg.qualityMode == "turbo_ull" || isCompactVram) {
        presetGuid = NV_ENC_PRESET_P2_GUID;
        tuning     = NV_ENC_TUNING_INFO_LOW_LATENCY;
    } else if (useRealUhq) {
        presetGuid = NV_ENC_PRESET_P6_GUID;
        tuning     = NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY;
    }

    if (!cfg.presetOverride.empty()) {
        if (cfg.presetOverride == "p1")      presetGuid = NV_ENC_PRESET_P1_GUID;
        else if (cfg.presetOverride == "p2") presetGuid = NV_ENC_PRESET_P2_GUID;
        else if (cfg.presetOverride == "p3") presetGuid = NV_ENC_PRESET_P3_GUID;
        else if (cfg.presetOverride == "p4") presetGuid = NV_ENC_PRESET_P4_GUID;
        else if (cfg.presetOverride == "p5") presetGuid = NV_ENC_PRESET_P5_GUID;
        else if (cfg.presetOverride == "p6") presetGuid = NV_ENC_PRESET_P6_GUID;
        else if (cfg.presetOverride == "p7") presetGuid = NV_ENC_PRESET_P7_GUID;
    }

    NV_ENC_PRESET_CONFIG presetCfg{};
    presetCfg.version           = NvVer(m_apiVer, 5, true);
    presetCfg.presetCfg.version = NvVer(m_apiVer, 9, true);
    st = m_fn.nvEncGetEncodePresetConfigEx(m_encoder, encodeGuid, presetGuid, tuning, &presetCfg);
    if (st != NV_ENC_SUCCESS && tuning == NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY) {
        tuning     = NV_ENC_TUNING_INFO_HIGH_QUALITY;
        presetGuid = NV_ENC_PRESET_P5_GUID;
        st = m_fn.nvEncGetEncodePresetConfigEx(m_encoder, encodeGuid, presetGuid, tuning, &presetCfg);
    }
    if (st != NV_ENC_SUCCESS) {
        outError = "nvEncGetEncodePresetConfigEx failed (" + std::to_string(static_cast<int>(st)) + ")";
        Stop();
        return false;
    }

    NV_ENC_CONFIG encCfg = presetCfg.presetCfg;
    const uint32_t gop = static_cast<uint32_t>(std::max(15, static_cast<int>(m_fps + 0.5)));
    encCfg.gopLength = gop;

    // Keep P-frame presentation-order monotonicity (`frameIntervalP = 1`) for universal IVF PTS===DTS framing (`Correctness #4`),
    // while enabling bounded UHQ Lookahead when `allowUhqLookahead` & ring depth permit!
    encCfg.frameIntervalP = 1;
    m_asyncMode = cc.supportsAsync && (m_fn.nvEncRegisterAsyncEvent != nullptr) && (m_fn.nvEncUnregisterAsyncEvent != nullptr);
    // The input ring uses presentation order (IP only). UHQ presets may enable temporal
    // filtering, which the SDK allows only with frameIntervalP >= 5.
    if (m_codec == "hevc") {
        encCfg.encodeCodecConfig.hevcConfig.tfLevel = NV_ENC_TEMPORAL_FILTER_LEVEL_0;
        encCfg.encodeCodecConfig.hevcConfig.useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_DISABLED;
    } else if (m_codec == "av1") {
        encCfg.encodeCodecConfig.av1Config.tfLevel = NV_ENC_TEMPORAL_FILTER_LEVEL_0;
        encCfg.encodeCodecConfig.av1Config.useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_DISABLED;
    }
    encCfg.rcParams.lookaheadLevel = NV_ENC_LOOKAHEAD_LEVEL_0;
    encCfg.rcParams.lookaheadDepth = 0;
    int activeLookahead = 0;
    if (m_asyncMode && useRealUhq && cc.supportsLookahead && m_numSlots >= 5) {
        activeLookahead = std::min<int>(2, static_cast<int>(m_numSlots) - 3);
        encCfg.rcParams.enableLookahead = (activeLookahead > 0) ? 1u : 0u;
        encCfg.rcParams.lookaheadDepth  = static_cast<uint16_t>(activeLookahead);
    } else {
        encCfg.rcParams.enableLookahead = 0;
    }

    const double pxPerSec = static_cast<double>(std::max<uint32_t>(64u, cfg.width)) *
                            static_cast<double>(std::max<uint32_t>(64u, cfg.height)) *
                            std::clamp(m_fps, 1.0, 240.0);
    const uint32_t autoMaxKbps = static_cast<uint32_t>(std::clamp<long long>(
        std::llround(std::pow(pxPerSec / (1920.0 * 1080.0 * 60.0), 0.72) * 60000.0),
        20000LL, 400000LL));
    const uint32_t autoMaxBps  = autoMaxKbps * 1000u;
    auto calcVbvBits = [](uint32_t maxBps) -> uint32_t {
        return static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(maxBps) * 2ULL, 0xFFF00000ULL));
    };
    const uint32_t clampedQp = static_cast<uint32_t>(std::clamp(cfg.qp, 0, 51));
    if (cfg.rcOverride == "constqp" || cfg.rcOverride == "cqp") {
        encCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
        encCfg.rcParams.constQP         = { clampedQp, clampedQp, clampedQp };
    } else if (cfg.rcOverride == "cbr") {
        encCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        const uint32_t br = (cfg.bitrateKbps > 0) ? (static_cast<uint32_t>(cfg.bitrateKbps) * 1000u) : std::max<uint32_t>(10000000u, autoMaxBps / 2u);
        encCfg.rcParams.averageBitRate  = br;
        encCfg.rcParams.maxBitRate      = br;
        encCfg.rcParams.vbvBufferSize   = calcVbvBits(br);
    } else if (cfg.rcOverride == "vbr") {
        encCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
        encCfg.rcParams.targetQuality   = static_cast<uint8_t>(std::clamp<uint32_t>(clampedQp, 1, 51));
        encCfg.rcParams.averageBitRate  = (cfg.bitrateKbps > 0) ? (static_cast<uint32_t>(cfg.bitrateKbps) * 1000u) : 0u;
        encCfg.rcParams.maxBitRate      = (cfg.maxrateKbps > 0) ? (static_cast<uint32_t>(cfg.maxrateKbps) * 1000u) : std::max<uint32_t>(autoMaxBps, encCfg.rcParams.averageBitRate);
        encCfg.rcParams.vbvBufferSize   = calcVbvBits(encCfg.rcParams.maxBitRate);
        encCfg.rcParams.enableAQ        = 1;
    } else if (isCompactVram || tuning == NV_ENC_TUNING_INFO_LOW_LATENCY) {
        encCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
        encCfg.rcParams.constQP         = { clampedQp, clampedQp, clampedQp };
    } else if (tuning != NV_ENC_TUNING_INFO_LOSSLESS) {
        encCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
        encCfg.rcParams.targetQuality   = static_cast<uint8_t>(std::clamp<uint32_t>(clampedQp, 1, 51));
        encCfg.rcParams.averageBitRate  = (cfg.bitrateKbps > 0) ? (static_cast<uint32_t>(cfg.bitrateKbps) * 1000u) : 0u;
        encCfg.rcParams.maxBitRate      = (cfg.maxrateKbps > 0) ? (static_cast<uint32_t>(cfg.maxrateKbps) * 1000u) : std::max<uint32_t>(autoMaxBps, encCfg.rcParams.averageBitRate);
        encCfg.rcParams.vbvBufferSize   = calcVbvBits(encCfg.rcParams.maxBitRate);
        encCfg.rcParams.enableAQ        = 1;
    }
    if (cfg.multipassOverride == "disabled")     encCfg.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;
    else if (cfg.multipassOverride == "qres")    encCfg.rcParams.multiPass = NV_ENC_TWO_PASS_QUARTER_RESOLUTION;
    else if (cfg.multipassOverride == "fullres") encCfg.rcParams.multiPass = NV_ENC_TWO_PASS_FULL_RESOLUTION;
    if (cfg.spatialAq == 0 || cfg.spatialAq == 1) {
        encCfg.rcParams.enableAQ = static_cast<uint32_t>(cfg.spatialAq);
    }
    if (cfg.temporalAq == 0 || cfg.temporalAq == 1) {
        NV_ENC_CAPS_PARAM taqCap{};
        taqCap.version     = NvVer(m_apiVer, 1, false);
        taqCap.capsToQuery = NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ;
        int taqSupported = 0;
        if (m_fn.nvEncGetEncodeCaps(m_encoder, encodeGuid, &taqCap, &taqSupported) == NV_ENC_SUCCESS && taqSupported != 0) {
            encCfg.rcParams.enableTemporalAQ = static_cast<uint32_t>(cfg.temporalAq);
        }
    }

    const bool inputIs10Bit  = (m_nvBufFmt == NV_ENC_BUFFER_FORMAT_ABGR10);
    const bool outputIs10Bit = cfg.allow10Bit && cc.supports10Bit && inputIs10Bit;

    uint32_t chromaIdc = 1;
    m_effectiveChroma = "420";
    m_chromaFallbackReason.clear();
    if (cfg.chroma == "444") {
        if (m_codec == "av1") {
            m_chromaFallbackReason = "av1_zerocopy_420_only";
        } else if (!cc.supportsYuv444) {
            m_chromaFallbackReason = "gpu_codec_no_yuv444_support";
        } else {
            chromaIdc = 3;
            m_effectiveChroma = "444";
        }
    } else if (cfg.chroma == "422") {
        if (m_codec != "hevc" && m_codec != "h264") {
            m_chromaFallbackReason = "codec_zerocopy_no_yuv422";
        } else if (!cc.supportsYuv422) {
            m_chromaFallbackReason = "gpu_codec_no_yuv422_support";
        } else {
            chromaIdc = 2;
            m_effectiveChroma = "422";
        }
    }

    const auto vuiPrim   = cfg.isHdr10Pq ? NV_ENC_VUI_COLOR_PRIMARIES_BT2020           : NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    const auto vuiTrc    = cfg.isHdr10Pq ? NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SMPTE2084 : NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
    const auto vuiMatrix = cfg.isHdr10Pq ? NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL         : NV_ENC_VUI_MATRIX_COEFFS_BT709;

    if (m_codec == "hevc") {
        if (chromaIdc > 1)      encCfg.profileGUID = NV_ENC_HEVC_PROFILE_FREXT_GUID;
        else if (outputIs10Bit) encCfg.profileGUID = NV_ENC_HEVC_PROFILE_MAIN10_GUID;
        else                    encCfg.profileGUID = NV_ENC_HEVC_PROFILE_MAIN_GUID;

        auto& hc = encCfg.encodeCodecConfig.hevcConfig;
        hc.idrPeriod       = gop;
        hc.repeatSPSPPS    = 1;
        hc.chromaFormatIDC = chromaIdc;
        hc.inputBitDepth   = inputIs10Bit  ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        hc.outputBitDepth  = outputIs10Bit ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        hc.hevcVUIParameters.videoSignalTypePresentFlag   = 1;
        hc.hevcVUIParameters.colourDescriptionPresentFlag = 1;
        hc.hevcVUIParameters.videoFullRangeFlag = 0;
        hc.hevcVUIParameters.colourPrimaries              = vuiPrim;
        hc.hevcVUIParameters.transferCharacteristics      = vuiTrc;
        hc.hevcVUIParameters.colourMatrix                 = vuiMatrix;
    } else if (m_codec == "av1") {
        encCfg.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
        auto& ac = encCfg.encodeCodecConfig.av1Config;
        ac.idrPeriod               = gop;
        ac.repeatSeqHdr            = 1;
        ac.chromaFormatIDC         = 1;
        ac.inputBitDepth           = inputIs10Bit  ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        ac.outputBitDepth          = outputIs10Bit ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        ac.colorPrimaries          = vuiPrim;
        ac.transferCharacteristics = vuiTrc;
        ac.matrixCoefficients      = vuiMatrix;
        ac.colorRange              = 0;
    } else {
        encCfg.profileGUID = (chromaIdc == 3) ? NV_ENC_H264_PROFILE_HIGH_444_GUID : NV_ENC_H264_PROFILE_HIGH_GUID;
        auto& h4 = encCfg.encodeCodecConfig.h264Config;
        h4.idrPeriod       = gop;
        h4.repeatSPSPPS    = 1;
        h4.chromaFormatIDC = chromaIdc;
        h4.h264VUIParameters.videoSignalTypePresentFlag   = 1;
        h4.h264VUIParameters.colourDescriptionPresentFlag = 1;
        h4.h264VUIParameters.videoFullRangeFlag = 0;
        h4.h264VUIParameters.colourPrimaries              = vuiPrim;
        h4.h264VUIParameters.transferCharacteristics      = vuiTrc;
        h4.h264VUIParameters.colourMatrix                 = vuiMatrix;
    }

    // Split-Frame Gating uses ONLY the bound swapchain's actual accepted submit rate (`cfg.liveSubmitFps`) (`Perf #1`)!
    // Use one shared formula for init and dynamic reconfiguration; apply 10% down-scale hysteresis only on dynamic updates.
    auto selectAutoSplit = [](uint32_t w, uint32_t h, double rate, int maxEngines) -> NV_ENC_SPLIT_ENCODE_MODE {
        if (maxEngines < 2 || rate <= 0.0) return NV_ENC_SPLIT_DISABLE_MODE;
        constexpr double kPerEngine = 2560.0 * 1440.0 * 90.0;
        const double pixels = static_cast<double>(w) * static_cast<double>(h) * rate;
        const int strips = std::min(maxEngines, static_cast<int>(std::min(4.0, std::ceil(pixels / kPerEngine))));
        if (strips >= 4) return NV_ENC_SPLIT_FOUR_FORCED_MODE;
        if (strips == 3) return NV_ENC_SPLIT_THREE_FORCED_MODE;
        if (strips == 2) return NV_ENC_SPLIT_TWO_FORCED_MODE;
        return NV_ENC_SPLIT_DISABLE_MODE;
    };
    m_submitRate = cfg.liveSubmitFps;
    m_splitReconfigAttempts.store(0, std::memory_order_relaxed);
    m_splitReconfigSuccesses.store(0, std::memory_order_relaxed);
    m_splitReconfigLastStatus.store(0, std::memory_order_relaxed);
    const double effectiveSubmitFps = m_submitRate ? m_submitRate->load() : 0.0;

    NV_ENC_SPLIT_ENCODE_MODE splitMode = NV_ENC_SPLIT_DISABLE_MODE;
    if (m_codec != "h264" && caps.numNvencEngines >= 2 && cfg.height >= 720) {
        if (cfg.forceSplitStrips >= 2) {
            int strips = std::min(cfg.forceSplitStrips, caps.numNvencEngines);
            if (strips >= 4)      splitMode = NV_ENC_SPLIT_FOUR_FORCED_MODE;
            else if (strips == 3) splitMode = NV_ENC_SPLIT_THREE_FORCED_MODE;
            else                  splitMode = NV_ENC_SPLIT_TWO_FORCED_MODE;
        } else if (!useRealUhq) {
            splitMode = selectAutoSplit(cfg.width, cfg.height, effectiveSubmitFps, caps.numNvencEngines);
        }
    }



    NV_ENC_INITIALIZE_PARAMS initParams{};
    initParams.version           = NvVer(m_apiVer, 7, true);
    initParams.encodeGUID        = encodeGuid;
    initParams.presetGUID        = presetGuid;
    initParams.tuningInfo        = tuning;
    initParams.encodeWidth       = cfg.width;
    initParams.encodeHeight      = cfg.height;
    initParams.darWidth          = cfg.width;
    initParams.darHeight         = cfg.height;
    uint32_t fpsNum = cfg.fpsNum;
    uint32_t fpsDen = cfg.fpsDen;
    if (fpsNum == 0u || fpsDen == 0u) {
        NormalizeFpsToRational(m_fps, fpsNum, fpsDen);
    }
    initParams.frameRateNum      = fpsNum;
    initParams.frameRateDen      = fpsDen;
    initParams.enableEncodeAsync = m_asyncMode ? 1u : 0u;
    initParams.enablePTD         = 1u;
    initParams.splitEncodeMode   = static_cast<uint32_t>(splitMode);
    initParams.encodeConfig      = &encCfg;

    st = m_fn.nvEncInitializeEncoder(m_encoder, &initParams);
    if (st != NV_ENC_SUCCESS && splitMode != NV_ENC_SPLIT_DISABLE_MODE) {
        initParams.splitEncodeMode = NV_ENC_SPLIT_AUTO_MODE;
        st = m_fn.nvEncInitializeEncoder(m_encoder, &initParams);
        if (st != NV_ENC_SUCCESS) {
            initParams.splitEncodeMode = NV_ENC_SPLIT_DISABLE_MODE;
            st = m_fn.nvEncInitializeEncoder(m_encoder, &initParams);
        }
    }
    if (st != NV_ENC_SUCCESS) {
        const char* detail = m_fn.nvEncGetLastErrorString ? m_fn.nvEncGetLastErrorString(m_encoder) : "";
        outError = "nvEncInitializeEncoder failed (" + std::to_string(static_cast<int>(st)) + ") " + (detail ? detail : "");
        Stop();
        return false;
    }
    m_activeSplitMode = static_cast<int>(initParams.splitEncodeMode);

    m_initialConfig = encCfg;
    m_initialParams = initParams;
    m_initialParams.encodeConfig = &m_initialConfig;
    m_splitEngines = (cfg.forceSplitStrips < 2 && !useRealUhq && m_codec != "h264" && cfg.height >= 720)
                    ? caps.numNvencEngines : 0;
    m_nextSplitCheck = 1;
    for (uint32_t i = 0; i < m_numSlots; ++i) {
        NV_ENC_REGISTER_RESOURCE reg{};
        reg.version            = NvVer(m_apiVer, 5, false);
        reg.resourceType       = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        reg.width              = cfg.width;
        reg.height             = cfg.height;
        reg.pitch              = cfg.width;
        reg.resourceToRegister = m_sharedTex11[i];
        reg.bufferFormat       = m_nvBufFmt;
        reg.bufferUsage        = NV_ENC_INPUT_IMAGE;

        st = m_fn.nvEncRegisterResource(m_encoder, &reg);
        if (st != NV_ENC_SUCCESS || !reg.registeredResource) {
            outError = "nvEncRegisterResource(VRAM slot[" + std::to_string(i) + "]) failed";
            Stop();
            return false;
        }
        m_regInputs[i] = reg.registeredResource;
    }

    m_numIoBufs = std::clamp<uint32_t>(std::max<uint32_t>(6u, m_numSlots + static_cast<uint32_t>(activeLookahead) + 2u), 6u, kMaxIoBuffers);
    m_nextIoIdx = 0;
    m_sent = 0;
    m_readyPackets = 0;
    m_lookaheadDepth = static_cast<size_t>(activeLookahead);

    auto registerEvt = [&](HANDLE& outEvt) -> bool {
        outEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!outEvt) return false;
        NV_ENC_EVENT_PARAMS ep{};
        ep.version         = NvVer(m_apiVer, 2, false);
        ep.completionEvent = outEvt;
        if (m_fn.nvEncRegisterAsyncEvent(m_encoder, &ep) != NV_ENC_SUCCESS) {
            CloseHandle(outEvt);
            outEvt = nullptr;
            return false;
        }
        return true;
    };

    for (uint32_t i = 0; i < m_numIoBufs; ++i) {
        NV_ENC_CREATE_BITSTREAM_BUFFER createBs{};
        createBs.version = NvVer(m_apiVer, 1, false);
        st = m_fn.nvEncCreateBitstreamBuffer(m_encoder, &createBs);
        if (st != NV_ENC_SUCCESS || !createBs.bitstreamBuffer) {
            outError = "nvEncCreateBitstreamBuffer failed (" + std::to_string(static_cast<int>(st)) + ")";
            Stop();
            return false;
        }
        m_bitstreamBufs[i] = createBs.bitstreamBuffer;

        if (m_asyncMode && !registerEvt(m_asyncEvents[i])) {
            outError = "nvEncRegisterAsyncEvent failed";
            Stop();
            return false;
        }
    }
    if (m_asyncMode && !registerEvt(m_eosEvent)) {
        outError = "nvEncRegisterAsyncEvent(EOS) failed";
        Stop();
        return false;
    }

    std::wstring ffExe = EncoderPipe::ResolveTrustedFfmpegExecutable(cfg.ffmpegPath, modRoot);
    if (ffExe.empty() || !SpawnCopyMuxer(ffExe, cfg, m_codec, outError)) {
        Stop();
        return false;
    }

    m_muxWriteIdx = m_muxReadIdx = m_muxReadyCount = 0;
    m_muxQueueHighWatermark.store(0, std::memory_order_relaxed);
    if (m_completionScratchPkt.capacity() > (4u << 20)) {
        std::vector<uint8_t>().swap(m_completionScratchPkt);
    } else {
        m_completionScratchPkt.clear();
    }
    AcquireSRWLockExclusive(&m_muxLock);
    for (uint32_t i = 0; i < kMuxQueueCap; ++i) {
        if (m_muxRing[i].bytes.capacity() > (4u << 20)) {
            std::vector<uint8_t>().swap(m_muxRing[i].bytes);
        } else {
            m_muxRing[i].bytes.clear();
        }
        m_muxRing[i].len   = 0;
        m_muxRing[i].ready = false;
    }
    m_muxWriteIdx = m_muxReadIdx = m_muxReadyCount = 0;
    ReleaseSRWLockExclusive(&m_muxLock);
    m_muxStop.store(false, std::memory_order_release);
    m_muxFailed.store(false, std::memory_order_release);
    m_eosRequested.store(false, std::memory_order_release);
    m_completionFailed.store(false, std::memory_order_release);

    m_stopAbortEvt    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_pendingWakeEvt  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_pendingSpaceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_muxWakeEvt      = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_muxSpaceEvt     = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    m_muxThread        = CreateThread(nullptr, 0, MuxThreadProc, this, 0, nullptr);
    m_completionThread = CreateThread(nullptr, 0, CompletionThreadProc, this, 0, nullptr);

    // Universal IVF timestamp framing for ALL THREE CODECS (`AV01`, `HEVC`, `H264`) (`Correctness #4`):
    // Preserves exact 64-bit microsecond `PTS` in `realtime` mode and exact frame index in CFR mode!
    const char* fourcc = (m_codec == "av1") ? "AV01" : (m_codec == "h264" ? "H264" : "HEVC");
    if (m_realtimeTimeline) {
        EnqueueIvfFileHeader(fourcc, cfg.width, cfg.height, 1000000u, 1u);
    } else {
        EnqueueIvfFileHeader(fourcc, cfg.width, cfg.height, initParams.frameRateNum, initParams.frameRateDen);
    }

    m_width  = cfg.width;
    m_height = cfg.height;
    m_packetsLocked.store(0, std::memory_order_relaxed);
    m_packetsMuxed.store(0, std::memory_order_relaxed);
    m_compressedBytes.store(0, std::memory_order_relaxed);
    m_active.store(true, std::memory_order_release);

    const char* chromaTag = (chromaIdc == 3) ? "444" : (chromaIdc == 2 ? "422" : "420");
    std::string splitTag  = "off";
    if (m_activeSplitMode == static_cast<int>(NV_ENC_SPLIT_AUTO_MODE))              splitTag = "auto";
    else if (m_activeSplitMode == static_cast<int>(NV_ENC_SPLIT_TWO_FORCED_MODE))   splitTag = "2";
    else if (m_activeSplitMode == static_cast<int>(NV_ENC_SPLIT_THREE_FORCED_MODE)) splitTag = "3";
    else if (m_activeSplitMode == static_cast<int>(NV_ENC_SPLIT_FOUR_FORCED_MODE))  splitTag = "4";

    outSummaryName = "nvenc_vram_zerocopy(" + m_codec +
                     (outputIs10Bit ? "_10bit_" : "_8bit_") + chromaTag +
                     ",engines=" + std::to_string(caps.numNvencEngines) +
                     ",split=" + splitTag +
                     (m_asyncMode ? ",async" : ",sync") + ")";
    return true;
}

bool NvEncD3D12ZeroCopy::SpawnCopyMuxer(
    const std::wstring& ffmpegExe,
    const NvZeroCopyConfig& cfg,
    const std::string& resolvedCodec,
    std::string& outErr)
{
    size_t slash = cfg.outputPath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        std::wstring parent = cfg.outputPath.substr(0, slash);
        std::wstring accum;
        for (wchar_t ch : parent) {
            accum.push_back(ch);
            if ((ch == L'\\' || ch == L'/') && accum.size() > 3) CreateDirectoryW(accum.c_str(), nullptr);
        }
        CreateDirectoryW(parent.c_str(), nullptr);
    }

    // Universal IVF demuxer with explicit `-c:v <av1|hevc|h264>` preserves exact packet PTS for ALL codecs (`Correctness #4`)!
    std::wstring cmd = QuoteW(ffmpegExe) +
        L" -y -hide_banner -loglevel error" +
        L" -f ivf -c:v " + ToWide(resolvedCodec) +
        L" -i - -c:v copy -fps_mode passthrough ";

    if (m_realtimeTimeline) {
        const uint64_t defFrameUs = static_cast<uint64_t>(std::max<long long>(
            1LL, std::llround(1000000.0 / std::clamp(m_fps, 1.0, 240.0))));
        const std::wstring defUsW = std::to_wstring(defFrameUs);
        // IVF carries packet PTS without duration, so MP4 muxing can otherwise emit a 1 us
        // (or unset) final sample duration under 1 MHz timescale. Preserve real PTS deltas and
        // supply a bounded fallback duration only when packet duration is missing/<=1 us.
        cmd += L"-bsf:v \"setts=duration=if(gt(DURATION\\,1)\\,DURATION\\,"
               L"if(eq(PREV_INPTS\\,NOPTS)\\," + defUsW +
               L"\\,if(gt(PTS-PREV_INPTS\\,1)\\,min(PTS-PREV_INPTS\\,1000000)\\," + defUsW + L")))\" ";
        cmd += L"-video_track_timescale 1000000 ";
    } else {
        uint32_t fpsNum = cfg.fpsNum;
        uint32_t fpsDen = cfg.fpsDen;
        if (fpsNum == 0u || fpsDen == 0u) {
            NormalizeFpsToRational(m_fps, fpsNum, fpsDen);
        }
        const uint32_t cfrTs = (fpsDen == 1u && fpsNum > 0u && (60000u % fpsNum) == 0u)
            ? 60000u
            : (fpsNum >= 1000u ? fpsNum : (fpsNum > 0u ? fpsNum * 1000u : 60000u));
        cmd += L"-video_track_timescale " + std::to_wstring(cfrTs) + L" ";
    }

    if (cfg.isHdr10Pq) {
        cmd += L"-color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc ";
    } else {
        cmd += L"-color_primaries bt709 -color_trc bt709 -colorspace bt709 ";
    }

    m_outputPath = cfg.outputPath;
    const bool isMp4 = (cfg.outputPath.size() >= 4 &&
                        _wcsicmp(cfg.outputPath.c_str() + cfg.outputPath.size() - 4, L".mp4") == 0);
    if (isMp4 && cfg.crashSafeMp4 && !cfg.faststartMp4) {
        cmd += L"-movflags +frag_keyframe+empty_moov+default_base_moof ";
    } else if (isMp4 && cfg.faststartMp4) {
        cmd += L"-movflags +faststart ";
    }
    cmd += QuoteW(cfg.outputPath);

    SECURITY_ATTRIBUTES sa{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    HANDLE inRd = nullptr, inWr = nullptr;
    if (!CreateOverlappedMuxPipe(inRd, inWr, sa)) {
        outErr = "CreateOverlappedMuxPipe(muxer) failed";
        return false;
    }
    SetHandleInformation(inWr, HANDLE_FLAG_INHERIT, 0);

    PROCESS_INFORMATION pi{};
    BOOL ok = SpawnChildWithExplicitHandles(ffmpegExe, cmd, inRd, nullptr, CREATE_NO_WINDOW, pi);
    CloseHandle(inRd);
    if (!ok) {
        CloseHandle(inWr);
        outErr = "Failed to spawn lightweight -c:v copy MP4 muxer";
        return false;
    }
    CloseHandle(pi.hThread);
    AcquireSRWLockExclusive(&m_procLock);
    m_muxStdin = inWr;
    m_muxProc  = pi.hProcess;
    m_outputBarrierPending = true;
    ReleaseSRWLockExclusive(&m_procLock);
    return true;
}

void NvEncD3D12ZeroCopy::ForceTerminateMuxChild() {
    AcquireSRWLockShared(&m_procLock);
    if (m_muxProc) TerminateProcess(m_muxProc, 1);
    if (m_muxStdin) CancelIoEx(m_muxStdin, nullptr);
    ReleaseSRWLockShared(&m_procLock);
}

void NvEncD3D12ZeroCopy::EnqueueIvfFileHeader(const char fourcc[4], uint32_t w, uint32_t h, uint32_t tbNum, uint32_t tbDen) {
    uint8_t hdr[32]{};
    std::memcpy(hdr + 0, "DKIF", 4);
    uint16_t ver = 0, hdrLen = 32;
    std::memcpy(hdr + 4, &ver, 2);
    std::memcpy(hdr + 6, &hdrLen, 2);
    std::memcpy(hdr + 8, fourcc, 4);
    uint16_t w16 = static_cast<uint16_t>(w), h16 = static_cast<uint16_t>(h);
    std::memcpy(hdr + 12, &w16, 2);
    std::memcpy(hdr + 14, &h16, 2);
    std::memcpy(hdr + 16, &tbNum, 4);
    std::memcpy(hdr + 20, &tbDen, 4);
    EnqueueMuxChunk(hdr, sizeof(hdr), 0, false);
}

bool NvEncD3D12ZeroCopy::EnqueueMuxChunk(const void* data, size_t len, int64_t ptsUs, bool isFramePacket) {
    if (len == 0 || m_muxFailed.load(std::memory_order_acquire)) return false;

    // Bounded wait (`<= 3000 ms` total) so a stalled child FFmpeg can NEVER deadlock completion/stop (`Safety #7`)!
    for (int waitIter = 0; waitIter < 300; ++waitIter) {
        if (m_muxStop.load(std::memory_order_acquire) || m_muxFailed.load(std::memory_order_acquire)) {
            return false;
        }
        AcquireSRWLockExclusive(&m_muxLock);
        if (m_muxReadyCount < kMuxQueueCap) {
            MuxChunk& c = m_muxRing[m_muxWriteIdx];
            if (c.bytes.size() < len) {
                try {
                    c.bytes.resize(len);
                } catch (const std::bad_alloc&) {
                    m_muxFailed.store(true, std::memory_order_release);
                    ReleaseSRWLockExclusive(&m_muxLock);
                    return false;
                }
            }
            std::memcpy(c.bytes.data(), data, len);
            c.len           = len;
            c.ptsUs         = ptsUs;
            c.isFramePacket = isFramePacket;
            c.ready         = true;
            m_muxWriteIdx   = (m_muxWriteIdx + 1) % kMuxQueueCap;
            ++m_muxReadyCount;
            uint32_t prevHw = m_muxQueueHighWatermark.load(std::memory_order_relaxed);
            if (m_muxReadyCount > prevHw) m_muxQueueHighWatermark.store(m_muxReadyCount, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&m_muxLock);
            if (m_muxWakeEvt) SetEvent(m_muxWakeEvt);
            return true;
        }
        ReleaseSRWLockExclusive(&m_muxLock);

        HANDLE waits[2] = { m_muxSpaceEvt, m_stopAbortEvt };
        if (WaitForMultipleObjects(2, waits, FALSE, 10) == WAIT_OBJECT_0 + 1) {
            return false;
        }
    }

    // Mux child stopped reading stdin for >3s: mark failed & break pipe via child termination!
    m_muxFailed.store(true, std::memory_order_release);
    ForceTerminateMuxChild();
    return false;
}

bool NvEncD3D12ZeroCopy::EnqueueMuxChunkMove(std::vector<uint8_t>& buf, size_t len, int64_t ptsUs, bool isFramePacket) {
    if (len == 0 || len > buf.size() || m_muxFailed.load(std::memory_order_acquire)) return false;

    // Bounded wait (`<= 3000 ms` total) so a stalled child FFmpeg can NEVER deadlock completion/stop (`Safety #7`)!
    for (int waitIter = 0; waitIter < 300; ++waitIter) {
        if (m_muxStop.load(std::memory_order_acquire) || m_muxFailed.load(std::memory_order_acquire)) {
            return false;
        }
        AcquireSRWLockExclusive(&m_muxLock);
        if (m_muxReadyCount < kMuxQueueCap) {
            MuxChunk& c = m_muxRing[m_muxWriteIdx];
            // O(1) ownership swap (`PERF-02`): eliminates second memcpy & recycles slot's existing vector capacity!
            c.bytes.swap(buf);
            c.len           = len;
            c.ptsUs         = ptsUs;
            c.isFramePacket = isFramePacket;
            c.ready         = true;
            m_muxWriteIdx   = (m_muxWriteIdx + 1) % kMuxQueueCap;
            ++m_muxReadyCount;
            uint32_t prevHw = m_muxQueueHighWatermark.load(std::memory_order_relaxed);
            if (m_muxReadyCount > prevHw) m_muxQueueHighWatermark.store(m_muxReadyCount, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&m_muxLock);
            if (m_muxWakeEvt) SetEvent(m_muxWakeEvt);
            return true;
        }
        ReleaseSRWLockExclusive(&m_muxLock);

        HANDLE waits[2] = { m_muxSpaceEvt, m_stopAbortEvt };
        if (WaitForMultipleObjects(2, waits, FALSE, 10) == WAIT_OBJECT_0 + 1) {
            return false;
        }
    }

    m_muxFailed.store(true, std::memory_order_release);
    ForceTerminateMuxChild();
    return false;
}

bool NvEncD3D12ZeroCopy::WriteMuxPipeRaw(const void* data, size_t len, HANDLE reusableOvEvt) {
    if (!m_muxStdin || len == 0) return false;
    bool ownsEvt = false;
    HANDLE ovEvt = reusableOvEvt;
    if (!ovEvt) {
        ovEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ovEvt) return false;
        ownsEvt = true;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t off = 0;
    bool ok = true;
    while (off < len) {
        ResetEvent(ovEvt);
        OVERLAPPED ov{};
        ov.hEvent = ovEvt;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - off, 1024 * 1024));
        DWORD wr = 0;
        if (!WriteFile(m_muxStdin, p + off, chunk, &wr, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) {
                ok = false;
                break;
            }
            HANDLE waits[2] = { ovEvt, m_stopAbortEvt };
            const DWORD count = m_stopAbortEvt ? 2u : 1u;
            const DWORD w = WaitForMultipleObjects(count, waits, FALSE, 3000);
            if (w != WAIT_OBJECT_0 || !GetOverlappedResult(m_muxStdin, &ov, &wr, FALSE)) {
                CancelIoEx(m_muxStdin, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(m_muxStdin, &ov, &dummy, TRUE);
                ForceTerminateMuxChild();
                ok = false;
                break;
            }
        }
        if (wr == 0) {
            ok = false;
            break;
        }
        off += wr;
    }
    if (ownsEvt) CloseHandle(ovEvt);
    return ok;
}

DWORD WINAPI NvEncD3D12ZeroCopy::MuxThreadProc(LPVOID param) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    auto* self = static_cast<NvEncD3D12ZeroCopy*>(param);
    HANDLE muxWriteOvEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    while (true) {
        AcquireSRWLockExclusive(&self->m_muxLock);
        if (self->m_muxReadyCount == 0) {
            const bool done = self->m_muxStop.load(std::memory_order_acquire);
            ReleaseSRWLockExclusive(&self->m_muxLock);
            if (done) break;
            WaitForSingleObject(self->m_muxWakeEvt, 20);
            continue;
        }
        uint32_t rIdx       = self->m_muxReadIdx;
        MuxChunk& c         = self->m_muxRing[rIdx];
        const uint8_t* ptr  = c.bytes.data();
        const size_t   len  = c.len;
        const bool     isPkt= c.isFramePacket;
        ReleaseSRWLockExclusive(&self->m_muxLock);

        if (!self->m_muxFailed.load(std::memory_order_relaxed)) {
            if (!self->WriteMuxPipeRaw(ptr, len, muxWriteOvEvt)) {
                self->m_muxFailed.store(true, std::memory_order_release);
            } else if (isPkt) {
                self->m_packetsMuxed.fetch_add(1, std::memory_order_relaxed);
            }
        }

        AcquireSRWLockExclusive(&self->m_muxLock);
        self->m_muxRing[rIdx].ready = false;
        self->m_muxReadIdx = (self->m_muxReadIdx + 1) % kMuxQueueCap;
        if (self->m_muxReadyCount > 0) --self->m_muxReadyCount;
        ReleaseSRWLockExclusive(&self->m_muxLock);
        if (self->m_muxSpaceEvt) SetEvent(self->m_muxSpaceEvt);
    }
    if (muxWriteOvEvt) CloseHandle(muxWriteOvEvt);
    return 0;
}

bool NvEncD3D12ZeroCopy::ProcessSingleCompletedPacket(PendingPacket& pkt) {
    if (m_asyncMode) {
        HANDLE waits[2] = { m_asyncEvents[pkt.ioIdx], m_stopAbortEvt };
        DWORD w = WaitForMultipleObjects(2, waits, FALSE, 4000);
        if (w != WAIT_OBJECT_0) {
            // Quarantine slot (`Safety #4`): NEVER force-unmap or release texture without proof NVENC finished!
            m_completionFailed.store(true, std::memory_order_release);
            m_anySlotQuarantined.store(true, std::memory_order_release);
            if (m_onSlotReleased) m_onSlotReleased(pkt.ringSlot, 0, true);
            return false;
        }
    }

    NV_ENC_LOCK_BITSTREAM lockBs{};
    lockBs.version         = NvVer(m_apiVer, 2, true);
    lockBs.outputBitstream = m_bitstreamBufs[pkt.ioIdx];
    if (m_fn.nvEncLockBitstream(m_encoder, &lockBs) != NV_ENC_SUCCESS) {
        m_completionFailed.store(true, std::memory_order_release);
        m_anySlotQuarantined.store(true, std::memory_order_release);
        if (m_onSlotReleased) m_onSlotReleased(pkt.ringSlot, 0, true);
        return false;
    }

    // Copy compressed packet into CompletionThread-owned reusable buffer FIRST so we can unlock/unmap & release the
    // GPU VRAM slot IMMEDIATELY BEFORE touching the mux queue (`Perf #1` + `PERF-02`: single copy + O(1) swap into MuxRing!)
    size_t framedLen = 0;
    uint64_t pktIdx = 0;
    bool scratchAllocOk = true;
    if (lockBs.bitstreamBufferPtr && lockBs.bitstreamSizeInBytes > 0) {
        pktIdx = m_packetsLocked.fetch_add(1, std::memory_order_relaxed);
        m_compressedBytes.fetch_add(lockBs.bitstreamSizeInBytes, std::memory_order_relaxed);

        const uint32_t sz32 = lockBs.bitstreamSizeInBytes;
        const uint64_t ivfPts = m_realtimeTimeline
            ? static_cast<uint64_t>(std::max<int64_t>(0, static_cast<int64_t>(lockBs.outputTimeStamp)))
            : pktIdx;
        framedLen = 12u + sz32;
        try {
            if (m_completionScratchPkt.size() < framedLen) m_completionScratchPkt.resize(framedLen);
            std::memcpy(m_completionScratchPkt.data() + 0, &sz32, 4);
            std::memcpy(m_completionScratchPkt.data() + 4, &ivfPts, 8);
            std::memcpy(m_completionScratchPkt.data() + 12, lockBs.bitstreamBufferPtr, sz32);
        } catch (const std::bad_alloc&) {
            scratchAllocOk = false;
            framedLen = 0;
        }
    }

    const NVENCSTATUS unlSt = m_fn.nvEncUnlockBitstream(m_encoder, m_bitstreamBufs[pkt.ioIdx]);
    NVENCSTATUS unmapSt = NV_ENC_SUCCESS;
    if (pkt.mappedInput) {
        unmapSt = m_fn.nvEncUnmapInputResource(m_encoder, pkt.mappedInput);
        if (unmapSt == NV_ENC_SUCCESS) pkt.mappedInput = nullptr;
    }

    HRESULT sigHr = E_FAIL;
    if (unlSt == NV_ENC_SUCCESS && unmapSt == NV_ENC_SUCCESS && m_encCtx11 && m_sharedRelFence11) {
        AcquireSRWLockExclusive(&m_ctx11Lock);
        if (pkt.releaseSignalVal > 0) {
            sigHr = m_encCtx11->Signal(m_sharedRelFence11, pkt.releaseSignalVal);
            m_encCtx11->Flush();
        } else {
            sigHr = S_OK;
        }
        ReleaseSRWLockExclusive(&m_ctx11Lock);
    }

    // Closed Bidirectional Fence Proof (`Safety #4`): ONLY release slot for reuse when alloc + unlock + unmap + Signal ALL succeeded!
    if (!scratchAllocOk || unlSt != NV_ENC_SUCCESS || unmapSt != NV_ENC_SUCCESS || FAILED(sigHr)) {
        m_completionFailed.store(true, std::memory_order_release);
        m_anySlotQuarantined.store(true, std::memory_order_release);
        if (m_onSlotReleased) m_onSlotReleased(pkt.ringSlot, 0, true);
        return false;
    }

    if (m_onSlotReleased) {
        m_onSlotReleased(pkt.ringSlot, pkt.releaseSignalVal, false);
    }

    if (framedLen > 0) {
        if (!EnqueueMuxChunkMove(m_completionScratchPkt, framedLen, pkt.ptsUs, true)) {
            m_completionFailed.store(true, std::memory_order_release);
            return false;
        }
    }
    return true;
}

DWORD WINAPI NvEncD3D12ZeroCopy::CompletionThreadProc(LPVOID param) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    auto* self = static_cast<NvEncD3D12ZeroCopy*>(param);

    while (true) {
        PendingPacket pkt{};
        bool hasPkt = false;

        AcquireSRWLockExclusive(&self->m_pendingLock);
        if (!self->m_pending.empty()) {
            pkt    = self->m_pending.front();
            hasPkt = (self->m_readyPackets > 0 && self->m_pending.size() > self->m_lookaheadDepth) || self->m_eosRequested.load() ||
                     WaitForSingleObject(self->m_stopAbortEvt, 0) == WAIT_OBJECT_0;
            if (hasPkt && self->m_readyPackets) --self->m_readyPackets;
        } else if (self->m_eosRequested.load(std::memory_order_acquire) ||
                   WaitForSingleObject(self->m_stopAbortEvt, 0) == WAIT_OBJECT_0)
        {
            ReleaseSRWLockExclusive(&self->m_pendingLock);
            break;
        }
        ReleaseSRWLockExclusive(&self->m_pendingLock);

        if (!hasPkt) {
            HANDLE waits[2] = { self->m_pendingWakeEvt, self->m_stopAbortEvt };
            WaitForMultipleObjects(2, waits, FALSE, 15);
            continue;
        }

        const bool ok = self->ProcessSingleCompletedPacket(pkt);

        AcquireSRWLockExclusive(&self->m_pendingLock);
        if (!self->m_pending.empty()) self->m_pending.pop_front();
        ReleaseSRWLockExclusive(&self->m_pendingLock);
        if (self->m_pendingSpaceEvt) SetEvent(self->m_pendingSpaceEvt);

        if (!ok) {
            // Quarantine remaining pending items without unsafe forced unmap!
            AcquireSRWLockExclusive(&self->m_pendingLock);
            while (!self->m_pending.empty()) {
                PendingPacket rem = self->m_pending.front();
                self->m_pending.pop_front();
                self->m_anySlotQuarantined.store(true, std::memory_order_release);
                if (self->m_onSlotReleased) self->m_onSlotReleased(rem.ringSlot, 0, true);
            }
            ReleaseSRWLockExclusive(&self->m_pendingLock);
            if (self->m_pendingSpaceEvt) SetEvent(self->m_pendingSpaceEvt);
            break;
        }
    }

    if (self->m_eosRequested.load(std::memory_order_acquire) &&
        !self->m_completionFailed.load(std::memory_order_acquire) &&
        self->m_asyncMode && self->m_eosEvent)
    {
        WaitForSingleObject(self->m_eosEvent, 1000);
    }
    return 0;
}

bool NvEncD3D12ZeroCopy::EncodeVramSlot(
    uint32_t     ringSlot,
    uint64_t     waitFenceVal,
    uint64_t     releaseSignalVal,
    uint64_t     frameIndex,
    int64_t      ptsUs,
    bool&        outAcceptedByEncoder,
    std::string& outError)
{
    outAcceptedByEncoder = false;
    if (!m_active.load(std::memory_order_acquire) || !m_encoder || !m_encCtx11 || !m_sharedInFence11) {
        outError = "Zero-Copy encoder is not active";
        return false;
    }
    if (m_completionFailed.load(std::memory_order_acquire) || m_muxFailed.load(std::memory_order_acquire)) {
        outError = "Async NVENC completion or mux failed";
        return false;
    }

    if (m_splitEngines >= 2 && m_submitRate && m_sent >= m_nextSplitCheck && m_fn.nvEncReconfigureEncoder) {
        const double rate = m_submitRate->load();
        if (rate > 0) {
            constexpr double kPerEngine = 2560.0 * 1440.0 * 90.0;
            const double pixels = double(m_width) * m_height * rate;
            int strips = std::min(m_splitEngines, static_cast<int>(std::min(4.0, std::ceil(pixels / kPerEngine))));
            const int curMode = m_activeSplitMode.load(std::memory_order_relaxed);
            const int curStrips = (curMode == static_cast<int>(NV_ENC_SPLIT_FOUR_FORCED_MODE)) ? 4 :
                                  (curMode == static_cast<int>(NV_ENC_SPLIT_THREE_FORCED_MODE)) ? 3 :
                                  (curMode == static_cast<int>(NV_ENC_SPLIT_TWO_FORCED_MODE)) ? 2 : 1;
            // Apply 10% down-scale hysteresis to avoid repeated reconfiguration jitter right on the 40 fps 4K boundary.
            if (strips < curStrips && pixels >= static_cast<double>(curStrips - 1) * kPerEngine * 0.90) {
                strips = curStrips;
            }
            const auto mode = strips >= 4 ? NV_ENC_SPLIT_FOUR_FORCED_MODE : strips == 3 ? NV_ENC_SPLIT_THREE_FORCED_MODE :
                              strips == 2 ? NV_ENC_SPLIT_TWO_FORCED_MODE : NV_ENC_SPLIT_DISABLE_MODE;
            if (curMode != static_cast<int>(mode)) {
                NV_ENC_RECONFIGURE_PARAMS update{};
                update.version = NvVer(m_apiVer, 2, true);
                update.reInitEncodeParams = m_initialParams;
                update.reInitEncodeParams.splitEncodeMode = mode;
                m_splitReconfigAttempts.fetch_add(1, std::memory_order_relaxed);
                const NVENCSTATUS rcSt = m_fn.nvEncReconfigureEncoder(m_encoder, &update);
                m_splitReconfigLastStatus.store(static_cast<int>(rcSt), std::memory_order_relaxed);
                if (rcSt == NV_ENC_SUCCESS) {
                    m_activeSplitMode.store(static_cast<int>(mode), std::memory_order_relaxed);
                    m_splitReconfigSuccesses.fetch_add(1, std::memory_order_relaxed);
                }
            }
            m_nextSplitCheck = m_sent + 30;
        }
    }
    const uint32_t s = ringSlot % m_numSlots;

    // Bounded wait if IO buffer ring is full (`<= 3000 ms`, abortable via `m_stopAbortEvt`)
    for (int w = 0; w < 300; ++w) {
        AcquireSRWLockShared(&m_pendingLock);
        const size_t pendCount = m_pending.size();
        ReleaseSRWLockShared(&m_pendingLock);
        if (pendCount < m_numIoBufs - 1) break;
        if (m_completionFailed.load(std::memory_order_acquire) || m_muxFailed.load(std::memory_order_acquire)) {
            outError = "Encoder backpressure aborted due to error";
            return false;
        }
        HANDLE waits[2] = { m_pendingSpaceEvt, m_stopAbortEvt };
        if (WaitForMultipleObjects(2, waits, FALSE, 10) == WAIT_OBJECT_0 + 1) {
            outError = "Stop aborted pending wait";
            return false;
        }
    }

    AcquireSRWLockShared(&m_pendingLock);
    const bool stillFull = (m_pending.size() >= m_numIoBufs - 1);
    ReleaseSRWLockShared(&m_pendingLock);
    if (stillFull) {
        outError = "NVENC IO buffer queue timed out";
        return false;
    }

    AcquireSRWLockExclusive(&m_ctx11Lock);
    HRESULT waitHr = m_encCtx11->Wait(m_sharedInFence11, waitFenceVal);
    ReleaseSRWLockExclusive(&m_ctx11Lock);
    if (FAILED(waitHr)) {
        outError = "ID3D11DeviceContext4::Wait(sharedFence) failed hr=" + std::to_string(waitHr);
        return false;
    }

    NV_ENC_MAP_INPUT_RESOURCE mapIn{};
    mapIn.version            = NvVer(m_apiVer, 4, false);
    mapIn.registeredResource = m_regInputs[s];
    if (m_fn.nvEncMapInputResource(m_encoder, &mapIn) != NV_ENC_SUCCESS || !mapIn.mappedResource) {
        outError = "nvEncMapInputResource(shared VRAM) failed";
        return false;
    }

    const uint32_t ioIdx = m_nextIoIdx;
    m_nextIoIdx = (m_nextIoIdx + 1) % m_numIoBufs;

    NV_ENC_PIC_PARAMS pic{};
    pic.version         = NvVer(m_apiVer, 7, true);
    pic.inputWidth      = m_width;
    pic.inputHeight     = m_height;
    pic.inputPitch      = m_width;
    pic.frameIdx        = static_cast<uint32_t>(m_sent);
    pic.inputTimeStamp  = m_realtimeTimeline ? static_cast<uint64_t>(std::max<int64_t>(0, ptsUs)) : m_sent;
    pic.inputDuration   = 1;
    pic.inputBuffer     = mapIn.mappedResource;
    pic.outputBitstream = m_bitstreamBufs[ioIdx];
    pic.completionEvent = m_asyncMode ? m_asyncEvents[ioIdx] : nullptr;
    pic.bufferFmt       = mapIn.mappedBufferFmt;
    pic.pictureStruct   = NV_ENC_PIC_STRUCT_FRAME;

    NVENCSTATUS st = m_fn.nvEncEncodePicture(m_encoder, &pic);
    if (st != NV_ENC_SUCCESS && st != NV_ENC_ERR_NEED_MORE_INPUT) {
        if (m_fn.nvEncUnmapInputResource(m_encoder, mapIn.mappedResource) != NV_ENC_SUCCESS) {
            // Unmap failed -> quarantine slot so caller never reuses it!
            outAcceptedByEncoder = true;
            m_anySlotQuarantined.store(true, std::memory_order_release);
            if (m_onSlotReleased) m_onSlotReleased(s, 0, true);
        }
        const char* detail = m_fn.nvEncGetLastErrorString ? m_fn.nvEncGetLastErrorString(m_encoder) : "";
        outError = "nvEncEncodePicture failed (" + std::to_string(static_cast<int>(st)) + ") " + (detail ? detail : "");
        return false;
    }

    // Slot is now officially owned by NVENC (`outAcceptedByEncoder = true`); caller MUST NOT discard/recycle it until `m_onSlotReleased` fires!
    outAcceptedByEncoder = true;
    ++m_sent;

    PendingPacket pkt{};
    pkt.ringSlot         = s;
    pkt.ioIdx            = ioIdx;
    pkt.mappedInput      = mapIn.mappedResource;
    pkt.releaseSignalVal = releaseSignalVal;
    pkt.frameIndex       = frameIndex;
    pkt.ptsUs            = ptsUs;

    AcquireSRWLockExclusive(&m_pendingLock);
    m_pending.push_back(pkt);
    if (st == NV_ENC_SUCCESS) ++m_readyPackets;
    ReleaseSRWLockExclusive(&m_pendingLock);
    if (m_pendingWakeEvt) SetEvent(m_pendingWakeEvt);
    return true;
}

bool NvEncD3D12ZeroCopy::Stop(uint32_t timeoutMs) {
    bool cleanStop = true;

    if (m_active.exchange(false, std::memory_order_acq_rel) && m_encoder) {
        NV_ENC_PIC_PARAMS eos{};
        eos.version         = NvVer(m_apiVer, 7, true);
        eos.encodePicFlags  = NV_ENC_PIC_FLAG_EOS;
        eos.completionEvent = m_asyncMode ? m_eosEvent : nullptr;
        if (m_fn.nvEncEncodePicture(m_encoder, &eos) != NV_ENC_SUCCESS) {
            cleanStop = false;
            SetEvent(m_stopAbortEvt);
        }
        m_eosRequested.store(true, std::memory_order_release);
        if (m_pendingWakeEvt) SetEvent(m_pendingWakeEvt);
    } else if (m_stopAbortEvt) {
        SetEvent(m_stopAbortEvt);
    }

    // 1. Wait for `CompletionThreadProc` to PROVABLY exit BEFORE touching NVENC resources (`Safety #4`, `Safety #7`)!
    bool completionExited = true;
    if (m_completionThread) {
        DWORD wc = WaitForSingleObject(m_completionThread, timeoutMs);
        if (wc == WAIT_TIMEOUT) {
            if (m_stopAbortEvt) SetEvent(m_stopAbortEvt);
            ForceTerminateMuxChild();
            wc = WaitForSingleObject(m_completionThread, 5000);
            cleanStop = false;
        }
        if (wc == WAIT_OBJECT_0) {
            CloseHandle(m_completionThread);
            m_completionThread = nullptr;
        } else {
            completionExited = false;
            m_anySlotQuarantined.store(true, std::memory_order_release);
            cleanStop = false;
        }
    }

    // 2. Drain & wait for `MuxThreadProc` to PROVABLY exit before closing `m_muxStdin` (`Safety #7`)!
    bool muxExited = true;
    m_muxStop.store(true, std::memory_order_release);
    if (m_muxWakeEvt) SetEvent(m_muxWakeEvt);
    if (m_muxThread) {
        DWORD wm = WaitForSingleObject(m_muxThread, timeoutMs);
        if (wm == WAIT_TIMEOUT) {
            ForceTerminateMuxChild();
            wm = WaitForSingleObject(m_muxThread, 5000);
            cleanStop = false;
        }
        if (wm == WAIT_OBJECT_0) {
            CloseHandle(m_muxThread);
            m_muxThread = nullptr;
        } else {
            muxExited = false;
            m_anySlotQuarantined.store(true, std::memory_order_release);
            cleanStop = false;
        }
    }

    if (!completionExited || !muxExited) {
        return false;
    }

    if (m_pendingWakeEvt)  { CloseHandle(m_pendingWakeEvt);  m_pendingWakeEvt  = nullptr; }
    if (m_pendingSpaceEvt) { CloseHandle(m_pendingSpaceEvt); m_pendingSpaceEvt = nullptr; }
    if (m_stopAbortEvt)    { CloseHandle(m_stopAbortEvt);    m_stopAbortEvt    = nullptr; }
    if (m_muxWakeEvt)      { CloseHandle(m_muxWakeEvt);      m_muxWakeEvt      = nullptr; }
    if (m_muxSpaceEvt)     { CloseHandle(m_muxSpaceEvt);     m_muxSpaceEvt     = nullptr; }
    if (m_completionScratchPkt.capacity() > (4u << 20)) {
        std::vector<uint8_t>().swap(m_completionScratchPkt);
    } else {
        m_completionScratchPkt.clear();
    }
    AcquireSRWLockExclusive(&m_muxLock);
    for (uint32_t i = 0; i < kMuxQueueCap; ++i) {
        if (m_muxRing[i].bytes.capacity() > (4u << 20)) {
            std::vector<uint8_t>().swap(m_muxRing[i].bytes);
        } else {
            m_muxRing[i].bytes.clear();
        }
        m_muxRing[i].len   = 0;
        m_muxRing[i].ready = false;
    }
    m_muxWriteIdx = m_muxReadIdx = m_muxReadyCount = 0;
    ReleaseSRWLockExclusive(&m_muxLock);

    AcquireSRWLockExclusive(&m_procLock);
    HANDLE stdinToClose = m_muxStdin;
    m_muxStdin = nullptr;
    HANDLE procToWait = m_muxProc;
    const bool checkBarrier = (procToWait != nullptr) && m_outputBarrierPending;
    if (procToWait) m_outputBarrierPending = false;
    ReleaseSRWLockExclusive(&m_procLock);

    if (stdinToClose) {
        CloseHandle(stdinToClose);
    }
    if (procToWait) {
        DWORD w = WaitForSingleObject(procToWait, timeoutMs);
        if (w == WAIT_TIMEOUT) {
            TerminateProcess(procToWait, 1);
            WaitForSingleObject(procToWait, 1000);
            cleanStop = false;
        } else {
            DWORD code = 0;
            if (GetExitCodeProcess(procToWait, &code) && code != 0) cleanStop = false;
        }
        AcquireSRWLockExclusive(&m_procLock);
        m_muxProc = nullptr;
        CloseHandle(procToWait);
        ReleaseSRWLockExclusive(&m_procLock);
    }

    // Output File Flush & Exclusive-Write-Release Barrier:
    // Opening with `dwShareMode = FILE_SHARE_READ` (omitting `FILE_SHARE_WRITE`) succeeds ONLY after ffmpeg.exe
    // has released every write handle to the MP4/MKV file (including `+faststart` moov atom relocation)!
    // Bind the exclusive-write-release barrier strictly to the mux child actually reaped in this
    // Stop() call so repeated Stop() calls on later readback sessions never re-check an archived MP4.
    if (checkBarrier && cleanStop && !m_outputPath.empty() && m_packetsMuxed.load(std::memory_order_acquire) > 0) {
        bool fileReady = false;
        for (int attempt = 0; attempt < 50; ++attempt) {
            HANDLE hf = CreateFileW(m_outputPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER fsz{};
                BOOL okSz = GetFileSizeEx(hf, &fsz);
                CloseHandle(hf);
                if (okSz && fsz.QuadPart > 0) {
                    fileReady = true;
                    break;
                }
            }
            Sleep(20);
        }
        if (!fileReady) cleanStop = false;
    }

    // 3. Only unregister/destroy NVENC & shared D3D11 textures when ZERO slots were quarantined (`Safety #4`)!
    // If an encoder hang quarantined a slot, keep encoder/device objects alive rather than tearing down an unconfirmed surface.
    if (!m_anySlotQuarantined.load(std::memory_order_acquire)) {
        if (m_encoder) {
            if (m_asyncMode && m_fn.nvEncUnregisterAsyncEvent) {
                for (uint32_t i = 0; i < m_numIoBufs; ++i) {
                    if (m_asyncEvents[i]) {
                        NV_ENC_EVENT_PARAMS ep{};
                        ep.version         = NvVer(m_apiVer, 2, false);
                        ep.completionEvent = m_asyncEvents[i];
                        m_fn.nvEncUnregisterAsyncEvent(m_encoder, &ep);
                        CloseHandle(m_asyncEvents[i]);
                        m_asyncEvents[i] = nullptr;
                    }
                }
                if (m_eosEvent) {
                    NV_ENC_EVENT_PARAMS ep{};
                    ep.version         = NvVer(m_apiVer, 2, false);
                    ep.completionEvent = m_eosEvent;
                    m_fn.nvEncUnregisterAsyncEvent(m_encoder, &ep);
                    CloseHandle(m_eosEvent);
                    m_eosEvent = nullptr;
                }
            }
            for (uint32_t i = 0; i < m_numSlots; ++i) {
                if (m_regInputs[i]) { m_fn.nvEncUnregisterResource(m_encoder, m_regInputs[i]); m_regInputs[i] = nullptr; }
            }
            for (uint32_t i = 0; i < m_numIoBufs; ++i) {
                if (m_bitstreamBufs[i]) { m_fn.nvEncDestroyBitstreamBuffer(m_encoder, m_bitstreamBufs[i]); m_bitstreamBufs[i] = nullptr; }
            }
            m_fn.nvEncDestroyEncoder(m_encoder);
            m_encoder = nullptr;
        }
        m_numIoBufs = 0;

        for (uint32_t i = 0; i < kMaxZeroCopySlots; ++i) {
            if (m_sharedTex11[i]) { m_sharedTex11[i]->Release(); m_sharedTex11[i] = nullptr; }
        }
        m_numSlots = 0;

        if (m_sharedRelFence11) { m_sharedRelFence11->Release(); m_sharedRelFence11 = nullptr; }
        if (m_sharedInFence11)  { m_sharedInFence11->Release();  m_sharedInFence11  = nullptr; }
        if (m_encCtx11)         { m_encCtx11->Release();         m_encCtx11         = nullptr; }
        if (m_encDev11)         { m_encDev11->Release();         m_encDev11         = nullptr; }
    } else {
        cleanStop = false;
    }

    if (m_muxFailed.load(std::memory_order_acquire) || m_completionFailed.load(std::memory_order_acquire)) {
        cleanStop = false;
    }
    return cleanStop;
}

} // namespace uecap

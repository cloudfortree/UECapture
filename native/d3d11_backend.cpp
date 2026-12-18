#include "qpc_clock.h"
#include "d3d11_backend.h"
#include "minhook_lite.h"
#include "simd_pack.h"

#include <d3d10.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

using Microsoft::WRL::ComPtr;

namespace uecap {

namespace {

uint64_t QpcUs11() { return QpcMicroseconds(); }

DXGI_FORMAT TypelessToUnorm11(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:   return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:   return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return fmt;
    }
}

bool CheckFence11Done(ID3D11Device* dev, ID3D11Fence* fence, uint64_t targetFv, std::atomic<HRESULT>& devRemovedHr) {
    if (!fence || targetFv == 0) return true;
    const uint64_t done = fence->GetCompletedValue();
    if (done == UINT64_MAX) {
        HRESULT r = dev ? dev->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
        devRemovedHr.store(FAILED(r) ? r : DXGI_ERROR_DEVICE_REMOVED, std::memory_order_relaxed);
        return false;
    }
    return done >= targetFv;
}

#pragma pack(push, 1)
struct Cs11Params {
    uint32_t srcW          = 0;
    uint32_t srcH          = 0;
    uint32_t dstW          = 0;
    uint32_t dstH          = 0;
    uint32_t srcColorKind  = 0; // 0=SDR, 1=ScRGB FP16, 2=HDR10 PQ
    uint32_t outputHdr10Pq = 0; // 1 = preserve PQ ST.2084, 0 = BT.709 sRGB
    float    exposureScale = 0.4f;
    uint32_t padding       = 0;
};
#pragma pack(pop)

// Saves and restores the host game's ImmediateContext Compute Shader bindings (`FD3D11StateCache` safety!).
struct ScopedD3D11ComputeState {
    ID3D11DeviceContext*       ctx    = nullptr;
    ID3D11ComputeShader*       prevCs = nullptr;
    ID3D11ClassInstance*       cls[16]{};
    UINT                       numCls = 16;
    ID3D11Buffer*              prevCb = nullptr;
    ID3D11ShaderResourceView*  prevSrv= nullptr;
    ID3D11UnorderedAccessView* prevUav= nullptr;

    explicit ScopedD3D11ComputeState(ID3D11DeviceContext* c) : ctx(c) {
        if (!ctx) return;
        ctx->CSGetShader(&prevCs, cls, &numCls);
        ctx->CSGetConstantBuffers(0, 1, &prevCb);
        ctx->CSGetShaderResources(0, 1, &prevSrv);
        ctx->CSGetUnorderedAccessViews(0, 1, &prevUav);
    }

    ~ScopedD3D11ComputeState() {
        if (!ctx) return;
        UINT initCount = UINT(-1);
        ctx->CSSetUnorderedAccessViews(0, 1, &prevUav, &initCount);
        ctx->CSSetShaderResources(0, 1, &prevSrv);
        ctx->CSSetConstantBuffers(0, 1, &prevCb);
        ctx->CSSetShader(prevCs, cls, numCls);
        if (prevUav) prevUav->Release();
        if (prevSrv) prevSrv->Release();
        if (prevCb)  prevCb->Release();
        for (UINT i = 0; i < numCls; ++i) {
            if (cls[i]) cls[i]->Release();
        }
        if (prevCs) prevCs->Release();
    }
};

// Build-time precompiled Shader Model 5.0 (`cs_5_0`) DXBC from `native/shaders/uecap_d3d11_cs.hlsl`.
#include "uecap_cs_convert11.h"
#include "uecap_cs_telemetry11.h"

} // namespace

D3D11Backend::D3D11Backend() {
    m_cpuSpaceEvt    = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_zcWaitEvt      = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_presentWaitEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_slotFreeEvt    = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

D3D11Backend::~D3D11Backend() {
    Shutdown();
    if (m_cpuSpaceEvt)    { CloseHandle(m_cpuSpaceEvt);    m_cpuSpaceEvt    = nullptr; }
    if (m_zcWaitEvt)      { CloseHandle(m_zcWaitEvt);      m_zcWaitEvt      = nullptr; }
    if (m_presentWaitEvt) { CloseHandle(m_presentWaitEvt); m_presentWaitEvt = nullptr; }
    if (m_slotFreeEvt)    { CloseHandle(m_slotFreeEvt);    m_slotFreeEvt    = nullptr; }
}

uint32_t D3D11Backend::GetAdapterVendorId() const {
    AcquireSRWLockShared(&m_metaLock);
    uint32_t v = m_caps.vendorId;
    ReleaseSRWLockShared(&m_metaLock);
    return v;
}

std::string D3D11Backend::GetAdapterName() const {
    AcquireSRWLockShared(&m_metaLock);
    std::string n = m_gpuName;
    ReleaseSRWLockShared(&m_metaLock);
    return n;
}

RuntimeGpuCapabilities D3D11Backend::GetCapabilities() const {
    AcquireSRWLockShared(&m_metaLock);
    RuntimeGpuCapabilities c = m_caps;
    ReleaseSRWLockShared(&m_metaLock);
    return c;
}

uint32_t D3D11Backend::GetActiveSlotCount() const {
    AcquireSRWLockShared(&m_d11Lock);
    const uint32_t slots = m_zeroCopyActive.load(std::memory_order_acquire) ? m_zcSlotCount : m_activeStagingSlots;
    ReleaseSRWLockShared(&m_d11Lock);
    return slots;
}

std::string D3D11Backend::GetZeroCopyEncoderSummary() const {
    AcquireSRWLockShared(&m_metaLock);
    std::string s = m_zcSummary;
    ReleaseSRWLockShared(&m_metaLock);
    return s;
}

std::string D3D11Backend::GetZeroCopyFallbackReason() const {
    AcquireSRWLockShared(&m_metaLock);
    std::string s = m_zcFallbackReason;
    ReleaseSRWLockShared(&m_metaLock);
    return s;
}

static constexpr GUID captureColorSpaceId{0xf43e3775,0xd706,0x4052,{0x99,0xac,0x14,0xeb,0x9c,0xfa,0x06,0xb7}};
static constexpr GUID probedColorSpaceId {0x8e61a904,0x43a2,0x4d77,{0xa2,0x19,0x55,0xc1,0x8b,0x4e,0x21,0x93}};

void D3D11Backend::SetSwapChainColorSpace(IDXGISwapChain* swapChain, DXGI_COLOR_SPACE_TYPE colorSpace) {
    if (!swapChain) return;
    swapChain->SetPrivateData(captureColorSpaceId, sizeof(colorSpace), &colorSpace);
}

bool D3D11Backend::HasExplicitSwapChainColorSpace(IDXGISwapChain* swapChain) const {
    if (!swapChain) return false;
    DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    UINT csBytes = sizeof(cs);
    return SUCCEEDED(swapChain->GetPrivateData(captureColorSpaceId, &csBytes, &cs)) && csBytes == sizeof(cs);
}

DXGI_COLOR_SPACE_TYPE D3D11Backend::GetSwapChainColorSpace(IDXGISwapChain* swapChain) {
    if (!swapChain) return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    UINT csBytes = sizeof(cs);
    if (SUCCEEDED(swapChain->GetPrivateData(captureColorSpaceId, &csBytes, &cs)) && csBytes == sizeof(cs)) {
        return cs;
    }
    csBytes = sizeof(cs);
    if (SUCCEEDED(swapChain->GetPrivateData(probedColorSpaceId, &csBytes, &cs)) && csBytes == sizeof(cs)) {
        return cs;
    }
    DXGI_SWAP_CHAIN_DESC sd{};
    if (SUCCEEDED(swapChain->GetDesc(&sd))) {
        const DXGI_FORMAT fmt = TypelessToUnorm11(sd.BufferDesc.Format);
        if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
            cs = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        }
        // `UC-2`: Do NOT promote `R10G10B10A2_UNORM` to `G2084_P2020` from `IDXGIOutput6::GetDesc1()`
        // because Windows System HDR reports `G2084` for all SDR windows on an HDR desktop.
    }
    swapChain->SetPrivateData(probedColorSpaceId, sizeof(cs), &cs);
    return cs;
}

void D3D11Backend::SetSessionEngineColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace) {
    AcquireSRWLockExclusive(&m_d11Lock);
    m_sessOpts.engineDetectedColorSpace = colorSpace;
    ReleaseSRWLockExclusive(&m_d11Lock);
}

bool D3D11Backend::ProbeCapabilitiesFromSwapChain(IDXGISwapChain* sc) {
    if (!sc) return false;
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev) return false;
    RuntimeGpuCapabilities caps = ProbeD3D11GpuCapabilities(dev, sc);
    dev->Release();

    AcquireSRWLockExclusive(&m_metaLock);
    m_caps    = caps;
    m_gpuName = caps.adapterName;
    m_hasCaps.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&m_metaLock);
    return true;
}

void D3D11Backend::ComputeResources::Initialize(ID3D11Device* device) {
    device->CreateComputeShader(g_uecap_cs_convert11, sizeof(g_uecap_cs_convert11), nullptr, &convert);
    device->CreateComputeShader(g_uecap_cs_telemetry11, sizeof(g_uecap_cs_telemetry11), nullptr, &telemetry);

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(Cs11Params);
    cbd.Usage     = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    device->CreateBuffer(&cbd, nullptr, &constants);

    D3D11_BUFFER_DESC ubd{};
    ubd.ByteWidth = 64 * sizeof(uint32_t);
    ubd.Usage     = D3D11_USAGE_DEFAULT;
    ubd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (SUCCEEDED(device->CreateBuffer(&ubd, nullptr, &telemetryBuffer)) && telemetryBuffer) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uvd{};
        uvd.Format              = DXGI_FORMAT_R32_UINT;
        uvd.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
        uvd.Buffer.FirstElement = 0;
        uvd.Buffer.NumElements  = 64;
        device->CreateUnorderedAccessView(telemetryBuffer.Get(), &uvd, &telemetryView);
    }
}

bool D3D11Backend::EnsureComputeResourcesLocked(ComputeResources* staged) {
    if (!m_csInitAttempted && m_device) {
        ComputeResources local;
        if (!staged) {
            local.Initialize(m_device);
            staged = &local;
        }
        m_csInitAttempted = true;
        m_csConvert = staged->convert.Detach();
        m_csTelemetry = staged->telemetry.Detach();
        m_csConstBuf = staged->constants.Detach();
        m_telUavBuf = staged->telemetryBuffer.Detach();
        m_telUav = staged->telemetryView.Detach();
    }
    return (m_csConvert != nullptr) && (m_csTelemetry != nullptr) && (m_csConstBuf != nullptr) && (m_telUav != nullptr);
}

ID3D11ShaderResourceView* D3D11Backend::PrepareSourceSrvLocked(
    ID3D11Resource* copySource,
    uint32_t        w,
    uint32_t        h,
    DXGI_FORMAT     cleanFmt,
    UINT            srcBindFlags)
{
    if (!m_device || !m_ctx || !copySource) return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC svd{};
    svd.Format                    = cleanFmt;
    svd.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    svd.Texture2D.MostDetailedMip = 0;
    svd.Texture2D.MipLevels       = 1;

    // Cached plugin-owned SRV fast paths (`PERF-04`): avoid per-frame CreateShaderResourceView on stable plugin textures
    // while keeping host game BackBuffer SRVs strictly short-lived.
    if (copySource == m_msaaResolve && m_msaaResolve && m_resolveFmt == cleanFmt) {
        if (!m_msaaResolveSrv) {
            if (FAILED(m_device->CreateShaderResourceView(m_msaaResolve, &svd, &m_msaaResolveSrv))) {
                return nullptr;
            }
        }
        m_msaaResolveSrv->AddRef();
        return m_msaaResolveSrv;
    }
    for (uint32_t i = 0; i < NvEncD3D12ZeroCopy::kMaxZeroCopySlots; ++i) {
        ZeroCopySlot11& zs = m_zcSlots[i];
        if (copySource == zs.tex && zs.tex && zs.format == cleanFmt) {
            if (!zs.srv) {
                if (FAILED(m_device->CreateShaderResourceView(zs.tex, &svd, &zs.srv))) {
                    return nullptr;
                }
            }
            zs.srv->AddRef();
            return zs.srv;
        }
    }

    ID3D11Resource* srvRes = copySource;
    if ((srcBindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) {
        if (!m_srcSrvScratch || m_srcSrvW != w || m_srcSrvH != h || m_srcSrvFmt != cleanFmt) {
            if (!CanAllocateCaptureTexture(m_caps.adapterLuid, uint64_t(w) * h * simd::BytesPerPixel(cleanFmt))) return nullptr;
            if (m_srcSrvScratchSrv) { m_srcSrvScratchSrv->Release(); m_srcSrvScratchSrv = nullptr; }
            if (m_srcSrvScratch)    { m_srcSrvScratch->Release();    m_srcSrvScratch    = nullptr; }
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width      = w;
            sd.Height     = h;
            sd.MipLevels  = 1;
            sd.ArraySize  = 1;
            sd.Format     = cleanFmt;
            sd.SampleDesc = { 1, 0 };
            sd.Usage      = D3D11_USAGE_DEFAULT;
            sd.BindFlags  = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(m_device->CreateTexture2D(&sd, nullptr, &m_srcSrvScratch)) || !m_srcSrvScratch) {
                return nullptr;
            }
            m_srcSrvW   = w;
            m_srcSrvH   = h;
            m_srcSrvFmt = cleanFmt;
        }
        m_ctx->CopyResource(m_srcSrvScratch, copySource);
        if (!m_srcSrvScratchSrv) {
            if (FAILED(m_device->CreateShaderResourceView(m_srcSrvScratch, &svd, &m_srcSrvScratchSrv))) {
                return nullptr;
            }
        }
        m_srcSrvScratchSrv->AddRef();
        return m_srcSrvScratchSrv;
    }

    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(m_device->CreateShaderResourceView(srvRes, &svd, &srv))) {
        return nullptr;
    }
    return srv;
}

bool D3D11Backend::DispatchConvert11Locked(
    ID3D11ShaderResourceView* srcSrv,
    uint32_t                  srcW,
    uint32_t                  srcH,
    DXGI_FORMAT               srcFmt,
    DXGI_COLOR_SPACE_TYPE     srcCs,
    ID3D11Texture2D*          dstSharedTex)
{
    if (!m_csConvert || !m_csConstBuf || !srcSrv || !dstSharedTex) return false;

    // Shared NT-handle textures disallow UAV on older drivers unless created separately: use dedicated typed UAV texture (`R8G8B8A8` or `R10G10B10A2`)!
    const DXGI_FORMAT uavFmt = m_zcFormat;

    if (!m_csUavOutTex || !m_csUavOutView || m_csUavW != m_zcWidth || m_csUavH != m_zcHeight || m_csUavFmt != uavFmt) {
        if (!CanAllocateCaptureTexture(m_caps.adapterLuid, uint64_t(m_zcWidth) * m_zcHeight * 4)) return false;
        if (m_csUavOutView) { m_csUavOutView->Release(); m_csUavOutView = nullptr; }
        if (m_csUavOutTex)  { m_csUavOutTex->Release();  m_csUavOutTex  = nullptr; }
        D3D11_TEXTURE2D_DESC td{};
        td.Width      = m_zcWidth;
        td.Height     = m_zcHeight;
        td.MipLevels  = 1;
        td.ArraySize  = 1;
        td.Format     = uavFmt;
        td.SampleDesc = { 1, 0 };
        td.Usage      = D3D11_USAGE_DEFAULT;
        td.BindFlags  = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_csUavOutTex)) || !m_csUavOutTex) return false;

        D3D11_UNORDERED_ACCESS_VIEW_DESC uvd{};
        uvd.Format             = uavFmt;
        uvd.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE2D;
        uvd.Texture2D.MipSlice = 0;
        if (FAILED(m_device->CreateUnorderedAccessView(m_csUavOutTex, &uvd, &m_csUavOutView)) || !m_csUavOutView) return false;

        m_csUavW   = m_zcWidth;
        m_csUavH   = m_zcHeight;
        m_csUavFmt = uavFmt;
    }

    Cs11Params p{};
    p.srcW          = srcW;
    p.srcH          = srcH;
    p.dstW          = m_zcWidth;
    p.dstH          = m_zcHeight;
    p.srcColorKind  = static_cast<uint32_t>(simd::ClassifySourceColor(srcFmt, srcCs));
    p.outputHdr10Pq = m_zcIsHdr10Pq ? 1u : 0u;
    p.exposureScale = 80.0f / std::max(80.0f, m_sessOpts.hdrPaperWhiteNits);

    {
        ScopedD3D11ComputeState stateGuard(m_ctx);
        m_ctx->UpdateSubresource(m_csConstBuf, 0, nullptr, &p, 0, 0);
        UINT initCnt = UINT(-1);
        m_ctx->CSSetShader(m_csConvert, nullptr, 0);
        m_ctx->CSSetConstantBuffers(0, 1, &m_csConstBuf);
        m_ctx->CSSetShaderResources(0, 1, &srcSrv);
        m_ctx->CSSetUnorderedAccessViews(0, 1, &m_csUavOutView, &initCnt);
        m_ctx->Dispatch((m_zcWidth + 15u) / 16u, (m_zcHeight + 15u) / 16u, 1u);
    }

    m_ctx->CopyResource(dstSharedTex, m_csUavOutTex);
    return true;
}

bool D3D11Backend::DispatchTelemetry11Locked(
    ID3D11ShaderResourceView* srcSrv,
    uint32_t                  srcW,
    uint32_t                  srcH,
    DXGI_FORMAT               srcFmt,
    DXGI_COLOR_SPACE_TYPE     srcCs,
    ID3D11Buffer*             dstStageBuf)
{
    if (!m_csTelemetry || !m_csConstBuf || !m_telUav || !m_telUavBuf || !srcSrv || !dstStageBuf) return false;

    Cs11Params p{};
    p.srcW          = srcW;
    p.srcH          = srcH;
    p.dstW          = 8;
    p.dstH          = 8;
    p.srcColorKind  = static_cast<uint32_t>(simd::ClassifySourceColor(srcFmt, srcCs));
    p.outputHdr10Pq = m_zcIsHdr10Pq ? 1u : 0u;
    p.exposureScale = 80.0f / std::max(80.0f, m_sessOpts.hdrPaperWhiteNits);

    {
        ScopedD3D11ComputeState stateGuard(m_ctx);
        m_ctx->UpdateSubresource(m_csConstBuf, 0, nullptr, &p, 0, 0);
        UINT initCnt = UINT(-1);
        m_ctx->CSSetShader(m_csTelemetry, nullptr, 0);
        m_ctx->CSSetConstantBuffers(0, 1, &m_csConstBuf);
        m_ctx->CSSetShaderResources(0, 1, &srcSrv);
        m_ctx->CSSetUnorderedAccessViews(0, 1, &m_telUav, &initCnt);
        m_ctx->Dispatch(1u, 1u, 1u);
    }

    m_ctx->CopyResource(dstStageBuf, m_telUavBuf);
    return true;
}

bool D3D11Backend::EnsureDeviceLocked(ID3D11Device* dev, IDXGISwapChain* sc, ComputeResources* staged) {
    if (!dev) return false;
    if (dev == m_device && m_ctx) {
        HRESULT rem = m_device->GetDeviceRemovedReason();
        if (FAILED(rem)) {
            m_deviceRemovedHr.store(rem, std::memory_order_relaxed);
            return false;
        }
        if (m_sessionArmed && !m_mtProtected) {
            SetContextMultithreadProtectionLocked(true);
        }
        return true;
    }

    ReleaseStagingResourcesLocked(true);

    m_device = dev;
    m_device->AddRef();
    m_device->GetImmediateContext(&m_ctx);
    m_mtProtected    = false;
    m_origMtCaptured = false;
    m_origMtState    = FALSE;

    if (m_sessionArmed) {
        SetContextMultithreadProtectionLocked(true);
    }

    m_device->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&m_device5));
    if (m_ctx) m_ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void**>(&m_ctx4));
    if (m_device5 && m_ctx4) {
        m_device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), reinterpret_cast<void**>(&m_zcInFence));
        m_device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), reinterpret_cast<void**>(&m_zcRelFence));
    }

    EnsureComputeResourcesLocked(staged);

    RuntimeGpuCapabilities caps = ProbeD3D11GpuCapabilities(dev, sc);
    AcquireSRWLockExclusive(&m_metaLock);
    m_caps    = caps;
    m_gpuName = caps.adapterName;
    m_hasCaps.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&m_metaLock);

    return m_ctx != nullptr;
}

void D3D11Backend::SetContextMultithreadProtectionLocked(bool enableForSession) {
    if (!m_device) return;
    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(m_device->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt))) && mt) {
        if (enableForSession) {
            if (!m_origMtCaptured) {
                m_origMtState    = mt->GetMultithreadProtected();
                m_origMtCaptured = true;
            }
            mt->SetMultithreadProtected(TRUE);
            m_mtProtected = (mt->GetMultithreadProtected() != FALSE);
        } else if (m_origMtCaptured) {
            mt->SetMultithreadProtected(m_origMtState);
            m_mtProtected    = (mt->GetMultithreadProtected() != FALSE);
            m_origMtCaptured = false;
        }
        mt->Release();
    }
}

bool D3D11Backend::WarmupDevice(ID3D11Device* dev, ComputeResources& staged) {
    if (!dev) return false;
    AcquireSRWLockShared(&m_d11Lock);
    const bool cold = !m_sessionArmed && (m_device != dev || !m_ctx);
    ReleaseSRWLockShared(&m_d11Lock);
    if (cold) staged.Initialize(dev);
    return cold;
}

void D3D11Backend::PublishWarmup(ID3D11Device* dev, ComputeResources& staged) {
    AcquireSRWLockExclusive(&m_d11Lock);
    if (!m_sessionArmed && SUCCEEDED(dev->GetDeviceRemovedReason()))
        EnsureDeviceLocked(dev, nullptr, &staged);
    ReleaseSRWLockExclusive(&m_d11Lock);
}

bool D3D11Backend::BeginSession(
    const D3D12SessionOptions&  opts,
    const PrewarmSwapChainHint* prewarmHint,
    HANDLE                      sessionStopEvt)
{
    m_nvZeroCopy.Stop(5000);

    AcquireSRWLockExclusive(&m_d11Lock);
    ++m_sessionGen;
    m_sessOpts       = opts;
    m_sessionStopEvt = sessionStopEvt;
    m_harvestFailed = false;
    m_lastHarvestError.clear();
    m_sessionArmed   = true;
    m_zeroCopyActive.store(false, std::memory_order_release);
    m_zcAttempted    = false;
    m_zcIsHdr10Pq    = false;
    m_zcHasPrev      = false;
    m_ringWaitSumUs.store(0, std::memory_order_relaxed);
    m_ringWaitMaxUs.store(0, std::memory_order_relaxed);
    m_zcWrite = m_zcRead = m_zcInFlight = 0;
    m_ringSkips.store(0, std::memory_order_relaxed);
    m_deviceRemovedHr.store(S_OK, std::memory_order_relaxed);

    AcquireSRWLockExclusive(&m_metaLock);
    m_zcSummary.clear();
    m_zcFallbackReason = opts.wantZeroCopy ? "" : "disabled_by_request";
    ReleaseSRWLockExclusive(&m_metaLock);

    for (uint32_t i = 0; i < kStagingSlots; ++i) m_staging[i].queued = false;
    m_stWrite = m_stRead = m_stQueued = 0;
    {
        RuntimeGpuCapabilities curCaps = GetCapabilities();
        const size_t estSlotBytes = (prewarmHint && prewarmHint->width >= 64 && prewarmHint->height >= 64)
            ? (static_cast<size_t>(prewarmHint->width) * prewarmHint->height * 4u)
            : (1920u * 1080u * 4u);
        m_activeStagingSlots = std::clamp<uint32_t>(
            ComputeBudgetAwareRingSlots(curCaps, estSlotBytes, false, opts.nvCfg.lowVram), 4u, kStagingSlots);
    }

    for (uint32_t i = 0; i < NvEncD3D12ZeroCopy::kMaxZeroCopySlots; ++i) {
        m_zcSlots[i].inFlight        = false;
        m_zcSlots[i].handedToEncoder = false;
        m_zcSlots[i].hasGpuTelemetry = false;
    }

    AcquireSRWLockExclusive(&m_cpuLock);
    m_activeCpuSlots = opts.nvCfg.lowVram ? std::min<uint32_t>(kCpuQueueSlots, 4u) : kCpuQueueSlots;
    for (uint32_t i = 0; i < kCpuQueueSlots; ++i) {
        m_cpuRing[i].ready = false;
        m_cpuRing[i].validBytes = 0;
        if (i >= m_activeCpuSlots && !m_cpuRing[i].bytes.empty()) {
            std::vector<uint8_t>().swap(m_cpuRing[i].bytes);
        }
    }
    m_cpuWrite = m_cpuRead = m_cpuReady = 0;
    ReleaseSRWLockExclusive(&m_cpuLock);

    // Safe pre-warm using refcounted `ID3D11Device` snapshot (`Safety #6` + `Perf #B`: eliminates Frame-0 Present stall!)
    if (prewarmHint && prewarmHint->dev11 && prewarmHint->width >= 64 && prewarmHint->height >= 64) {
        m_colorSpace = ResolveEffectiveSourceColorSpace(
            opts.sourceColorSpaceOverride, opts.engineDetectedColorSpace,
            prewarmHint->colorSpace, prewarmHint->colorSpaceExplicit);
        if (EnsureDeviceLocked(prewarmHint->dev11.Get(), nullptr) &&
            opts.allowEagerPrewarm && prewarmHint->canPrewarmEncoder)
        {
            const DXGI_FORMAT cleanHintFmt = TypelessToUnorm11(prewarmHint->format);
            if (simd::IsSupportedBackBufferFormat(cleanHintFmt)) {
                RuntimeGpuCapabilities curCaps = GetCapabilities();
                const size_t hintBytes = static_cast<size_t>(prewarmHint->width) * prewarmHint->height * simd::BytesPerPixel(cleanHintFmt);
                m_activeStagingSlots = std::clamp<uint32_t>(
                    ComputeBudgetAwareRingSlots(curCaps, hintBytes, false, opts.nvCfg.lowVram), 4u, kStagingSlots);
                EnsureZeroCopyStartedLocked(prewarmHint->width, prewarmHint->height, cleanHintFmt, m_colorSpace);
            }
        }
    } else if (m_device) {
        SetContextMultithreadProtectionLocked(true);
    }

    ReleaseSRWLockExclusive(&m_d11Lock);
    return true;
}

bool D3D11Backend::PrepareZeroCopyEncoder(const PrewarmSwapChainHint& prewarmHint) {
    if (!prewarmHint.dev11 || prewarmHint.width < 64 || prewarmHint.height < 64 ||
        !prewarmHint.canPrewarmEncoder)
    {
        return false;
    }
    const DXGI_FORMAT cleanHintFmt = TypelessToUnorm11(prewarmHint.format);
    if (!simd::IsSupportedBackBufferFormat(cleanHintFmt)) return false;

    AcquireSRWLockExclusive(&m_d11Lock);
    if (!m_sessionArmed || m_zcAttempted || !m_sessOpts.wantZeroCopy) {
        const bool already = m_zeroCopyActive.load(std::memory_order_acquire);
        ReleaseSRWLockExclusive(&m_d11Lock);
        return already;
    }
    if (m_sessOpts.requiredSourceWidth > 0 && m_sessOpts.requiredSourceHeight > 0 &&
        (prewarmHint.width != m_sessOpts.requiredSourceWidth || prewarmHint.height != m_sessOpts.requiredSourceHeight))
    {
        ReleaseSRWLockExclusive(&m_d11Lock);
        return false;
    }
    m_colorSpace = ResolveEffectiveSourceColorSpace(
        m_sessOpts.sourceColorSpaceOverride, m_sessOpts.engineDetectedColorSpace,
        prewarmHint.colorSpace, prewarmHint.colorSpaceExplicit);
    bool ok = false;
    if (EnsureDeviceLocked(prewarmHint.dev11.Get(), nullptr)) {
        RuntimeGpuCapabilities curCaps = GetCapabilities();
        const size_t hintBytes = static_cast<size_t>(prewarmHint.width) * prewarmHint.height * simd::BytesPerPixel(cleanHintFmt);
        m_activeStagingSlots = std::clamp<uint32_t>(
            ComputeBudgetAwareRingSlots(curCaps, hintBytes, false, m_sessOpts.nvCfg.lowVram), 4u, kStagingSlots);
        ok = EnsureZeroCopyStartedLocked(prewarmHint.width, prewarmHint.height, cleanHintFmt, m_colorSpace);
    }
    ReleaseSRWLockExclusive(&m_d11Lock);
    return ok;
}

void D3D11Backend::ResetPrewarmedZeroCopyIfIdle() {
    AcquireSRWLockExclusive(&m_d11Lock);
    if (!m_sessionArmed || m_zcInFlight > 0) {
        ReleaseSRWLockExclusive(&m_d11Lock);
        return;
    }
    const bool wasZc = m_zeroCopyActive.exchange(false, std::memory_order_acq_rel);
    m_zcAttempted = false;
    m_zcIsHdr10Pq = false;
    m_zcWidth     = 0;
    m_zcHeight    = 0;
    m_zcFormat    = DXGI_FORMAT_UNKNOWN;
    ReleaseSRWLockExclusive(&m_d11Lock);
    if (wasZc) {
        m_nvZeroCopy.Stop(2000);
    }
    AcquireSRWLockExclusive(&m_metaLock);
    m_zcSummary.clear();
    m_zcFallbackReason.clear();
    ReleaseSRWLockExclusive(&m_metaLock);
}

bool D3D11Backend::IsResizing() const {
    AcquireSRWLockShared(&m_d11Lock);
    const bool r = (m_resizeDepth > 0);
    ReleaseSRWLockShared(&m_d11Lock);
    return r;
}

void D3D11Backend::CompleteZeroCopySlot(uint32_t slotIdx, uint64_t expectedGen, uint64_t relFv, bool quarantine) {
    AcquireSRWLockExclusive(&m_d11Lock);
    if (slotIdx < NvEncD3D12ZeroCopy::kMaxZeroCopySlots) {
        ZeroCopySlot11& s = m_zcSlots[slotIdx];
        if (s.sessionGen == expectedGen) {
            if (quarantine) {
                if (!s.quarantined) {
                    s.quarantined = true;
                    if (s.srv) {
                        s.srv->Release();
                        s.srv = nullptr;
                    }
                    if (s.tex) {
                        m_quarantinedLeaks.push_back(s.tex);
                        s.tex = nullptr;
                    }
                }
            } else if (relFv > s.releaseTargetFv) {
                s.releaseTargetFv = relFv;
            }
            if (s.inFlight || s.handedToEncoder) {
                s.inFlight        = false;
                s.handedToEncoder = false;
                if (m_zcInFlight > 0) --m_zcInFlight;
            }
        }
    }
    ReleaseSRWLockExclusive(&m_d11Lock);
    if (m_slotFreeEvt) SetEvent(m_slotFreeEvt);
}

bool D3D11Backend::EndSession(bool trimIdlePool) {
    AcquireSRWLockExclusive(&m_d11Lock);
    m_sessionArmed = false;
    const bool wasZc = m_zeroCopyActive.load(std::memory_order_acquire);
    ReleaseSRWLockExclusive(&m_d11Lock);

    bool stopOk = true;
    if (wasZc) {
        stopOk = m_nvZeroCopy.Stop(15000) && !m_nvZeroCopy.HadQuarantinedSlots();
    } else {
        m_nvZeroCopy.Stop(2000);
    }

    AcquireSRWLockExclusive(&m_d11Lock);
    m_zeroCopyActive.store(false, std::memory_order_release);
    if (trimIdlePool) {
        ReleaseStagingResourcesLocked(false);
    }
    SetContextMultithreadProtectionLocked(false);
    ReleaseSRWLockExclusive(&m_d11Lock);
    return stopOk;
}

bool D3D11Backend::EnsureZeroCopyStartedLocked(
    uint32_t              srcW,
    uint32_t              srcH,
    DXGI_FORMAT           cleanFmt,
    DXGI_COLOR_SPACE_TYPE colorSpace)
{
    m_zcAttempted = true;
    RuntimeGpuCapabilities caps = GetCapabilities();
    auto setFallback = [&](const std::string& r) {
        AcquireSRWLockExclusive(&m_metaLock);
        m_zcFallbackReason = r;
        ReleaseSRWLockExclusive(&m_metaLock);
    };

    if (!m_sessOpts.wantZeroCopy) {
        setFallback("disabled_by_request");
        return false;
    }
    if (!caps.supportsD3D11ZeroCopy || !m_device5 || !m_ctx4 || !m_zcInFence || !m_zcRelFence) {
        setFallback(caps.zeroCopyGateReason.empty() ? "d3d11_fence_or_nvenc_unavailable" : caps.zeroCopyGateReason);
        return false;
    }

    uint32_t targetW = srcW & ~1u;
    uint32_t targetH = srcH & ~1u;
    if (m_sessOpts.downscaleFactor == 2) {
        targetW = (targetW / 2u) & ~1u;
        targetH = (targetH / 2u) & ~1u;
    }
    if (m_sessOpts.lockedWidth >= 64 && m_sessOpts.lockedHeight >= 64) {
        targetW = m_sessOpts.lockedWidth & ~1u;
        targetH = m_sessOpts.lockedHeight & ~1u;
    }
    if (targetW < 128 || targetH < 128) {
        setFallback("d3d11_dimensions_below_nvenc_min");
        return false;
    }

    const bool hasCs11 = EnsureComputeResourcesLocked();
    if (m_sessOpts.needTelemetry && !hasCs11) {
        setFallback("d3d11_telemetry_shader_unavailable_using_staging");
        return false;
    }

    const bool allow10 = m_sessOpts.nvCfg.allow10Bit && (m_sessOpts.nvCfg.codec != "h264");
    const simd::ColorPipelinePlan colorPlan = simd::NegotiateColorPlan(cleanFmt, colorSpace, allow10, m_sessOpts.preserveHdr10Pq);

    const bool needsInitialCs =
        (cleanFmt == DXGI_FORMAT_B8G8R8A8_UNORM && !caps.uavStoreBgra8) ||
        colorPlan.needsHdrTonemap ||
        (cleanFmt == DXGI_FORMAT_R10G10B10A2_UNORM && !colorPlan.output10Bit) ||
        (targetW != srcW) || (targetH != srcH);

    if (needsInitialCs && !hasCs11) {
        setFallback("d3d11_cs_convert_unavailable_using_staging");
        return false;
    }

    DXGI_FORMAT vramFmt = cleanFmt;
    if (needsInitialCs || cleanFmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        vramFmt = colorPlan.output10Bit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    ZeroCopyEncodeFootprintHints zcHints{};
    const std::string& pOv  = m_sessOpts.nvCfg.presetOverride;
    const std::string& rcOv = m_sessOpts.nvCfg.rcOverride;
    const bool compactPreset = m_sessOpts.nvCfg.lowVram || m_sessOpts.nvCfg.qualityMode == "turbo_ull" ||
                               pOv == "p1" || pOv == "p2" || pOv == "p3";
    const bool effVbr = (rcOv == "vbr") ||
                        (rcOv.empty() && !m_sessOpts.nvCfg.lowVram && m_sessOpts.nvCfg.qualityMode != "turbo_ull" &&
                         !(m_sessOpts.nvCfg.qp == 0 && m_sessOpts.nvCfg.codec != "av1"));
    const bool effSpatialAq = (m_sessOpts.nvCfg.spatialAq == 1) || (m_sessOpts.nvCfg.spatialAq != 0 && effVbr);
    zcHints.quarterResOrHq   = !compactPreset || (m_sessOpts.nvCfg.multipassOverride == "qres") || effSpatialAq;
    zcHints.fullResMultipass = (m_sessOpts.nvCfg.multipassOverride == "fullres");
    zcHints.temporalAq       = (m_sessOpts.nvCfg.temporalAq == 1);
    zcHints.highChroma       = (m_sessOpts.nvCfg.chroma == "444" || m_sessOpts.nvCfg.chroma == "422");

    // Hard Real Session VRAM Budget Evaluation (`Perf #3`)!
    const SessionVramBudgetPlan budgetPlan = EvaluateSessionVramBudget(
        caps, srcW, srcH, simd::BytesPerPixel(cleanFmt), targetW, targetH,
        true, needsInitialCs, m_sessOpts.nvCfg.qualityMode == "master_uhq", m_sessOpts.nvCfg.lowVram, zcHints);

    if (!budgetPlan.canFitZeroCopy) {
        setFallback(budgetPlan.note.empty() ? "insufficient_vram_budget_for_d3d11_zerocopy" : budgetPlan.note);
        return false;
    }

    m_zcSlotCount = std::clamp<uint32_t>(budgetPlan.ringSlots, 3u, NvEncD3D12ZeroCopy::kMaxZeroCopySlots);
    ID3D11Texture2D* ptrs[NvEncD3D12ZeroCopy::kMaxZeroCopySlots]{};
    for (uint32_t i = 0; i < m_zcSlotCount; ++i) {
        ZeroCopySlot11& zs = m_zcSlots[i];
        zs.quarantined = false;
        if (!zs.tex || zs.width != targetW || zs.height != targetH || zs.format != vramFmt) {
            if (zs.srv) { zs.srv->Release(); zs.srv = nullptr; }
            if (zs.tex) {
                if (CheckFence11Done(m_device, m_zcRelFence, zs.releaseTargetFv, m_deviceRemovedHr)) {
                    zs.tex->Release();
                } else {
                    m_quarantinedLeaks.push_back(zs.tex);
                }
                zs.tex = nullptr;
            }
            D3D11_TEXTURE2D_DESC td{};
            td.Width      = targetW;
            td.Height     = targetH;
            td.MipLevels  = 1;
            td.ArraySize  = 1;
            td.Format     = vramFmt;
            td.SampleDesc = { 1, 0 };
            td.Usage      = D3D11_USAGE_DEFAULT;
            td.BindFlags  = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            td.MiscFlags  = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
            if (FAILED(m_device->CreateTexture2D(&td, nullptr, &zs.tex)) || !zs.tex) {
                setFallback("d3d11_shared_tex_alloc_failed");
                return false;
            }
            zs.width           = targetW;
            zs.height          = targetH;
            zs.format          = vramFmt;
            zs.releaseTargetFv = 0;
        }
        if (!zs.telStagingBuf && hasCs11) {
            D3D11_BUFFER_DESC sbd{};
            sbd.ByteWidth      = 64 * sizeof(uint32_t);
            sbd.Usage          = D3D11_USAGE_STAGING;
            sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            m_device->CreateBuffer(&sbd, nullptr, &zs.telStagingBuf);
        }
        ptrs[i] = zs.tex;
    }

    NvZeroCopyConfig zcfg   = m_sessOpts.nvCfg;
    zcfg.width              = targetW;
    zcfg.height             = targetH;
    zcfg.inputFormat        = vramFmt;
    zcfg.allow10Bit         = colorPlan.output10Bit && (vramFmt == DXGI_FORMAT_R10G10B10A2_UNORM);
    zcfg.isHdr10Pq          = colorPlan.outputHdr10Pq && zcfg.allow10Bit;
    zcfg.allowUhqLookahead  = budgetPlan.allowUhqLookahead;

    const uint64_t expectedGen = m_sessionGen;
    std::string summary, err;
    if (!m_nvZeroCopy.StartD3D11(
            m_device5, caps, zcfg, m_sessOpts.modRoot, ptrs, m_zcSlotCount, m_zcInFence, m_zcRelFence,
            [this, expectedGen](uint32_t idx, uint64_t rfv, bool quarantine) {
                CompleteZeroCopySlot(idx, expectedGen, rfv, quarantine);
            },
            summary, err))
    {
        setFallback(err.empty() ? "nvenc_start_d3d11_failed" : err);
        return false;
    }

    m_zcWidth     = targetW;
    m_zcHeight    = targetH;
    m_zcFormat    = vramFmt;
    m_zcIsHdr10Pq = zcfg.isHdr10Pq;
    m_zeroCopyActive.store(true, std::memory_order_release);
    AcquireSRWLockExclusive(&m_metaLock);
    m_zcSummary        = summary;
    m_zcFallbackReason = budgetPlan.note;
    ReleaseSRWLockExclusive(&m_metaLock);
    return true;
}

uint32_t D3D11Backend::HarvestStagingBatchLocked(bool drainReadyWithoutLag, uint32_t maxFramesToHarvest) {
    if (!m_ctx || m_stQueued == 0 || maxFramesToHarvest == 0) return 0;

    uint32_t harvested = 0;
    const uint32_t minThreshold = drainReadyWithoutLag ? 1u : kReadbackLag;

    if (drainReadyWithoutLag && m_stQueued > 0) {
        m_ctx->Flush();
    }

    while (m_stQueued >= minThreshold && harvested < maxFramesToHarvest) {
        StagingSlot& rs = m_staging[m_stRead];
        if (!rs.queued || !rs.tex) {
            m_harvestFailed = true;
            rs.queued = false;
            m_stRead  = (m_stRead + 1) % m_activeStagingSlots;
            --m_stQueued;
            continue;
        }

        AcquireSRWLockExclusive(&m_cpuLock);
        const uint32_t cpuCap = m_activeCpuSlots ? m_activeCpuSlots : kCpuQueueSlots;
        const bool cpuFull = (m_cpuReady >= cpuCap);
        ReleaseSRWLockExclusive(&m_cpuLock);
        if (cpuFull) {
            // NEVER wait on `m_cpuSpaceEvt` inside `HarvestStagingBatchLocked` — caller `ConsumeFrames` immediately
            // drains `m_cpuRing` and loops back without self-deadlock (`Correctness #1`)!
            break;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT mhr = m_ctx->Map(rs.tex, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (mhr == DXGI_ERROR_WAS_STILL_DRAWING) break;
        if (FAILED(mhr) || !mapped.pData) m_harvestFailed = true;

        if (SUCCEEDED(mhr) && mapped.pData) {
            const uint32_t bpp        = simd::BytesPerPixel(rs.format);
            const uint32_t tightPitch = rs.width * bpp;
            const size_t   totalBytes = static_cast<size_t>(tightPitch) * rs.height;

            AcquireSRWLockExclusive(&m_cpuLock);
            const uint32_t writeIdx = m_cpuWrite;
            const uint32_t cpuCapNow = m_activeCpuSlots ? m_activeCpuSlots : kCpuQueueSlots;
            CpuFrameSlot& cs = m_cpuRing[writeIdx];
            const size_t curSize = cs.bytes.size();
            const size_t curCap  = cs.bytes.capacity();
            ReleaseSRWLockExclusive(&m_cpuLock);

            bool allocOk = true;
            if (curSize < totalBytes) {
                const uint64_t deltaBytes = (totalBytes > curCap) ? static_cast<uint64_t>(totalBytes - curCap) : 0ULL;
                SystemMemorySnapshot memSnap{};
                if (deltaBytes > 0 &&
                    !CanAllocateReadbackBuffer(m_caps.adapterLuid, m_caps.isUmaArchitecture, deltaBytes, &memSnap))
                {
                    allocOk = false;
                    char msg[256]{};
                    const unsigned long long reqMib = static_cast<unsigned long long>((deltaBytes + (1024ULL * 1024ULL - 1ULL)) >> 20);
                    if (m_caps.isUmaArchitecture || !memSnap.valid) {
                        std::snprintf(msg, sizeof(msg), "D3D11 CPU readback buffer (%llu MiB) exceeds available %s budget",
                                      reqMib, m_caps.isUmaArchitecture ? "UMA VRAM" : "system commit");
                    } else {
                        std::snprintf(msg, sizeof(msg),
                                      "D3D11 CPU readback buffer (%llu MiB) exceeds available system commit budget (availPhys=%llu MiB, availCommit=%llu/%llu MiB)",
                                      reqMib,
                                      static_cast<unsigned long long>(memSnap.availPhysBytes >> 20),
                                      static_cast<unsigned long long>(memSnap.availCommitBytes >> 20),
                                      static_cast<unsigned long long>(memSnap.totalCommitBytes >> 20));
                    }
                    if (m_lastHarvestError.empty()) m_lastHarvestError = msg;
                } else {
                    try {
                        cs.bytes.resize(totalBytes);
                    } catch (const std::bad_alloc&) {
                        allocOk = false;
                        if (m_lastHarvestError.empty()) {
                            const unsigned long long reqMib = static_cast<unsigned long long>((totalBytes + (1024ULL * 1024ULL - 1ULL)) >> 20);
                            char msg[160]{};
                            std::snprintf(msg, sizeof(msg), "D3D11 CPU readback buffer (%llu MiB) allocation failed (std::bad_alloc)", reqMib);
                            m_lastHarvestError = msg;
                        }
                    }
                }
            }

            if (!allocOk) {
                m_ctx->Unmap(rs.tex, 0);
                m_harvestFailed = true;
                rs.queued = false;
                m_stRead  = (m_stRead + 1) % m_activeStagingSlots;
                --m_stQueued;
                break;
            }

            simd::StreamCopyRowsUSWC(
                cs.bytes.data(),
                tightPitch,
                static_cast<const uint8_t*>(mapped.pData),
                mapped.RowPitch,
                rs.height);

            m_ctx->Unmap(rs.tex, 0);

            AcquireSRWLockExclusive(&m_cpuLock);
            cs.validBytes = totalBytes;
            cs.width      = rs.width;
            cs.height     = rs.height;
            cs.rowPitch   = tightPitch;
            cs.format     = rs.format;
            cs.colorSpace = rs.colorSpace;
            cs.sessionGen = rs.sessionGen;
            cs.frameIndex = rs.frameIndex;
            cs.captureQpcUs      = rs.captureQpcUs;
            cs.ready      = true;
            m_cpuWrite    = (writeIdx + 1) % cpuCapNow;
            ++m_cpuReady;
            ReleaseSRWLockExclusive(&m_cpuLock);
            ++harvested;
        } else if (mhr == DXGI_ERROR_DEVICE_REMOVED || mhr == DXGI_ERROR_DEVICE_RESET) {
            m_deviceRemovedHr.store(mhr, std::memory_order_relaxed);
        }

        rs.queued = false;
        m_stRead  = (m_stRead + 1) % m_activeStagingSlots;
        --m_stQueued;
    }
    return harvested;
}

uint64_t D3D11Backend::GetResizeGeneration() const {
    AcquireSRWLockShared(&m_d11Lock);
    const uint64_t gen = m_resizeGen;
    ReleaseSRWLockShared(&m_d11Lock);
    return gen;
}

bool D3D11Backend::EnqueuePresentAndHarvestLagged(
    IDXGISwapChain*        swapChain,
    uint64_t               frameIndex,
    int64_t                captureQpcUs,
    bool                   strictNoDrop,
    HANDLE                 workerWakeEvt,
    uint64_t&              outPresentWorkUs,
    char*                  errBuf,
    size_t                 errCap,
    EnqueueSourceFeedback* outSourceFeedback)
{
    if (outSourceFeedback) *outSourceFeedback = EnqueueSourceFeedback{};
    uint64_t t0 = QpcUs11();
    ComPtr<ID3D11Device> dev;
    if (FAILED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(dev.GetAddressOf()))) || !dev) {
        return false;
    }

    HRESULT rem = dev->GetDeviceRemovedReason();
    if (FAILED(rem)) {
        m_deviceRemovedHr.store(rem, std::memory_order_relaxed);
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D11 DeviceRemoved (0x%08X)", static_cast<unsigned>(rem));
        return false;
    }

    AcquireSRWLockExclusive(&m_d11Lock);
    if (!m_sessionArmed || m_resizeDepth > 0 || !EnsureDeviceLocked(dev.Get(), swapChain)) {
        if (!m_sessionArmed && errBuf && errCap) std::snprintf(errBuf, errCap, "session_stopping");
        ReleaseSRWLockExclusive(&m_d11Lock);
        return false;
    }
    dev.Reset();

    DXGI_COLOR_SPACE_TYPE explicitCs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    UINT csBytes = sizeof(explicitCs);
    const bool hasExplicitCs = SUCCEEDED(swapChain->GetPrivateData(captureColorSpaceId, &csBytes, &explicitCs)) && csBytes == sizeof(explicitCs);
    m_colorSpace = ResolveEffectiveSourceColorSpace(
        m_sessOpts.sourceColorSpaceOverride,
        m_sessOpts.engineDetectedColorSpace,
        hasExplicitCs ? explicitCs : GetSwapChainColorSpace(swapChain),
        hasExplicitCs);
    const uint64_t startResizeGen = m_resizeGen;

    // ComPtr-managed `backBuffer` (`Safety #2`: `backBuffer.Reset()` guarantees zero double-Release on wait/abort!)
    ComPtr<ID3D11Texture2D> backBuffer;
    HRESULT hr = swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(backBuffer.GetAddressOf()));
    if (FAILED(hr) || !backBuffer) {
        ReleaseSRWLockExclusive(&m_d11Lock);
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D11 GetBuffer(0) failed (0x%08X)", static_cast<unsigned>(hr));
        return false;
    }

    D3D11_TEXTURE2D_DESC bbDesc{};
    backBuffer->GetDesc(&bbDesc);
    DXGI_FORMAT cleanFmt = TypelessToUnorm11(bbDesc.Format);
    if (!simd::IsSupportedBackBufferFormat(cleanFmt) || bbDesc.Width < 2 || bbDesc.Height < 2) {
        backBuffer.Reset();
        ReleaseSRWLockExclusive(&m_d11Lock);
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "Unsupported D3D11 BackBuffer format %d", static_cast<int>(bbDesc.Format));
        return false;
    }

    // Strict source-size contract (`PERF-29`): reuse already-read `bbDesc` & locked `m_resizeGen` (zero extra GetDesc/lock),
    // failing closed BEFORE Zero-Copy CS scaling or Staging readback!
    auto checkStrictSourceSizeLocked = [&](uint32_t actualW, uint32_t actualH) -> bool {
        if (outSourceFeedback) {
            outSourceFeedback->srcW = actualW;
            outSourceFeedback->srcH = actualH;
            outSourceFeedback->resizeGeneration = m_resizeGen;
            outSourceFeedback->sourceSizeMismatch = false;
        }
        if (m_sessOpts.requiredSourceWidth > 0 && m_sessOpts.requiredSourceHeight > 0 &&
            (actualW != m_sessOpts.requiredSourceWidth || actualH != m_sessOpts.requiredSourceHeight))
        {
            if (outSourceFeedback) outSourceFeedback->sourceSizeMismatch = true;
            if (errBuf && errCap) {
                std::snprintf(errBuf, errCap, "source_size_mismatch: expected %ux%u, got %ux%u",
                    m_sessOpts.requiredSourceWidth, m_sessOpts.requiredSourceHeight, actualW, actualH);
            }
            return false;
        }
        return true;
    };
    if (!checkStrictSourceSizeLocked(bbDesc.Width, bbDesc.Height)) {
        backBuffer.Reset();
        ReleaseSRWLockExclusive(&m_d11Lock);
        return false;
    }

    if (m_sessionArmed && !m_zcAttempted) {
        EnsureZeroCopyStartedLocked(bbDesc.Width, bbDesc.Height, cleanFmt, m_colorSpace);
    }

    // PATH A: D3D11 In-VRAM Zero-Copy (with automatic `CS_Convert11` for mid-session resizes / FP16 / HDR10->SDR + `CS_Telemetry11`!)
    if (m_zeroCopyActive.load(std::memory_order_relaxed)) {
        auto targetSlotBusyLocked = [&]() -> bool {
            const ZeroCopySlot11& cur = m_zcSlots[m_zcWrite];
            return (m_zcInFlight >= m_zcSlotCount) || cur.inFlight || cur.handedToEncoder;
        };
        if (targetSlotBusyLocked()) {
            // Reset `backBuffer` BEFORE waiting (`Safety #2` + `P1 #2`: also verify target slot `!inFlight && !handedToEncoder`)!
            backBuffer.Reset();
            if (!strictNoDrop) {
                m_ringSkips.fetch_add(1, std::memory_order_relaxed);
                ReleaseSRWLockExclusive(&m_d11Lock);
                return false;
            }
            const uint64_t savedGen = m_sessionGen;
            const uint64_t ringWaitStartUs = QpcUs11();
            const auto spaceDeadline = GetTickCount64() + 15000;
            while (GetTickCount64() < spaceDeadline && m_sessionArmed && m_sessionGen == savedGen && targetSlotBusyLocked()) {
                if (m_sessionStopEvt && WaitForSingleObject(m_sessionStopEvt, 0) == WAIT_OBJECT_0) {
                    break;
                }
                ReleaseSRWLockExclusive(&m_d11Lock);
                if (m_sessionStopEvt) {
                    HANDLE waits[2] = { m_slotFreeEvt, m_sessionStopEvt };
                    if (WaitForMultipleObjects(2, waits, FALSE, 10) == WAIT_OBJECT_0 + 1) {
                        AcquireSRWLockExclusive(&m_d11Lock);
                        break;
                    }
                } else {
                    WaitForSingleObject(m_slotFreeEvt, 10);
                }
                AcquireSRWLockExclusive(&m_d11Lock);
            }
            {
                const uint64_t waitEndUs = QpcUs11();
                const uint64_t waitedUs = (waitEndUs >= ringWaitStartUs) ? (waitEndUs - ringWaitStartUs) : 0;
                m_ringWaitSumUs.fetch_add(waitedUs, std::memory_order_relaxed);
                uint64_t prevMax = m_ringWaitMaxUs.load(std::memory_order_relaxed);
                while (waitedUs > prevMax && !m_ringWaitMaxUs.compare_exchange_weak(prevMax, waitedUs, std::memory_order_relaxed)) {}
            }
            const bool stoppedZcWait = !m_sessionArmed || m_sessionGen != savedGen ||
                                       (m_sessionStopEvt && WaitForSingleObject(m_sessionStopEvt, 0) == WAIT_OBJECT_0);
            if (stoppedZcWait) {
                backBuffer.Reset();
                if (errBuf && errCap) std::snprintf(errBuf, errCap, "session_stopping");
                ReleaseSRWLockExclusive(&m_d11Lock);
                return false;
            }
            if (m_resizeDepth > 0 || m_resizeGen != startResizeGen ||
                targetSlotBusyLocked() ||
                FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(backBuffer.GetAddressOf()))) || !backBuffer)
            {
                backBuffer.Reset();
                m_ringSkips.fetch_add(1, std::memory_order_relaxed);
                ReleaseSRWLockExclusive(&m_d11Lock);
                return false;
            }
            backBuffer->GetDesc(&bbDesc);
            cleanFmt = TypelessToUnorm11(bbDesc.Format);
            if (!simd::IsSupportedBackBufferFormat(cleanFmt) || bbDesc.Width < 2 || bbDesc.Height < 2 ||
                !checkStrictSourceSizeLocked(bbDesc.Width, bbDesc.Height))
            {
                backBuffer.Reset();
                ReleaseSRWLockExclusive(&m_d11Lock);
                return false;
            }
        }

        // Resolve MSAA if needed
        ID3D11Resource* copySource = backBuffer.Get();
        UINT copySrcBindFlags      = bbDesc.BindFlags;
        if (bbDesc.SampleDesc.Count > 1) {
            if (!m_msaaResolve || m_resolveW != bbDesc.Width || m_resolveH != bbDesc.Height || m_resolveFmt != cleanFmt) {
                if (!CanAllocateCaptureTexture(m_caps.adapterLuid, uint64_t(bbDesc.Width) * bbDesc.Height * simd::BytesPerPixel(cleanFmt))) {
                    backBuffer.Reset();
                    ReleaseSRWLockExclusive(&m_d11Lock);
                    if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D11 MSAA resolve texture exceeds VRAM budget");
                    return false;
                }
                if (m_msaaResolveSrv) { m_msaaResolveSrv->Release(); m_msaaResolveSrv = nullptr; }
                if (m_msaaResolve)    { m_msaaResolve->Release();    m_msaaResolve    = nullptr; }
                D3D11_TEXTURE2D_DESC resDesc{};
                resDesc.Width      = bbDesc.Width;
                resDesc.Height     = bbDesc.Height;
                resDesc.MipLevels  = 1;
                resDesc.ArraySize  = 1;
                resDesc.Format     = cleanFmt;
                resDesc.SampleDesc = { 1, 0 };
                resDesc.Usage      = D3D11_USAGE_DEFAULT;
                resDesc.BindFlags  = D3D11_BIND_SHADER_RESOURCE;
                if (SUCCEEDED(m_device->CreateTexture2D(&resDesc, nullptr, &m_msaaResolve))) {
                    m_resolveW   = bbDesc.Width;
                    m_resolveH   = bbDesc.Height;
                    m_resolveFmt = cleanFmt;
                }
            }
            if (!m_msaaResolve) {
                backBuffer.Reset();
                ReleaseSRWLockExclusive(&m_d11Lock);
                if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D11 MSAA resolve texture allocation failed");
                return false;
            }
            m_ctx->ResolveSubresource(m_msaaResolve, 0, backBuffer.Get(), 0, cleanFmt);
            copySource       = m_msaaResolve;
            copySrcBindFlags = D3D11_BIND_SHADER_RESOURCE;
        }

        ZeroCopySlot11& zs = m_zcSlots[m_zcWrite];
        if (zs.quarantined || !zs.tex || zs.inFlight || zs.handedToEncoder) {
            backBuffer.Reset();
            m_ringSkips.fetch_add(1, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&m_d11Lock);
            if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D11 Zero-Copy slot unavailable");
            return false;
        }

        if (!CheckFence11Done(m_device, m_zcRelFence, zs.releaseTargetFv, m_deviceRemovedHr)) {
            if (!strictNoDrop) {
                backBuffer.Reset();
                m_ringSkips.fetch_add(1, std::memory_order_relaxed);
                ReleaseSRWLockExclusive(&m_d11Lock);
                return false;
            }
            m_zcRelFence->SetEventOnCompletion(zs.releaseTargetFv, m_presentWaitEvt);
            WaitForSingleObject(m_presentWaitEvt, 120);
            if (!CheckFence11Done(m_device, m_zcRelFence, zs.releaseTargetFv, m_deviceRemovedHr)) {
                backBuffer.Reset();
                m_ringSkips.fetch_add(1, std::memory_order_relaxed);
                ReleaseSRWLockExclusive(&m_d11Lock);
                return false;
            }
        }

        const simd::SourceColorKind srcKind = simd::ClassifySourceColor(cleanFmt, m_colorSpace);
        const bool needCsConvert =
            (bbDesc.Width != m_zcWidth) ||
            (bbDesc.Height != m_zcHeight) ||
            (cleanFmt != m_zcFormat) ||
            (srcKind == simd::SourceColorKind::HdrScRgbLinear) ||
            ((srcKind == simd::SourceColorKind::Hdr10PqBt2020) != m_zcIsHdr10Pq);

        ComPtr<ID3D11ShaderResourceView> srcSrv;
        if (needCsConvert) {
            srcSrv.Attach(PrepareSourceSrvLocked(copySource, bbDesc.Width, bbDesc.Height, cleanFmt, copySrcBindFlags));
            if (!srcSrv || !DispatchConvert11Locked(srcSrv.Get(), bbDesc.Width, bbDesc.Height, cleanFmt, m_colorSpace, zs.tex)) {
                backBuffer.Reset();
                m_ringSkips.fetch_add(1, std::memory_order_relaxed);
                ReleaseSRWLockExclusive(&m_d11Lock);
                if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D11 CS_Convert11 failed during Zero-Copy resize/tonemap");
                return false;
            }
        } else {
            m_ctx->CopyResource(zs.tex, copySource);
            if (zs.telStagingBuf && m_csTelemetry)
                srcSrv.Attach(PrepareSourceSrvLocked(zs.tex, zs.width, zs.height, zs.format, D3D11_BIND_SHADER_RESOURCE));
        }

        zs.hasGpuTelemetry = false;
        if (srcSrv && zs.telStagingBuf && m_csTelemetry) {
            zs.hasGpuTelemetry = DispatchTelemetry11Locked(srcSrv.Get(), bbDesc.Width, bbDesc.Height, cleanFmt, m_colorSpace, zs.telStagingBuf);
        }

        const uint64_t ifv = ++m_nextInFv;
        HRESULT sigHr = m_ctx4->Signal(m_zcInFence, ifv);
        backBuffer.Reset();

        if (FAILED(sigHr)) {
            m_deviceRemovedHr.store(m_device->GetDeviceRemovedReason(), std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&m_d11Lock);
            if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D11 Signal(m_zcInFence) failed (0x%08X)", static_cast<unsigned>(sigHr));
            return false;
        }
        if (workerWakeEvt) m_zcInFence->SetEventOnCompletion(ifv, workerWakeEvt);

        zs.sessionGen      = m_sessionGen;
        zs.inputFv         = ifv;
        zs.frameIndex      = frameIndex;
        zs.captureQpcUs    = captureQpcUs;
        zs.inFlight        = true;
        zs.handedToEncoder = false;

        m_zcWrite = (m_zcWrite + 1) % m_zcSlotCount;
        ++m_zcInFlight;

        ReleaseSRWLockExclusive(&m_d11Lock);
        outPresentWorkUs = QpcUs11() - t0;
        return true;
    }

    // PATH B: Universal D3D11 Staging Ring
    ID3D11Resource* copySource = backBuffer.Get();
    if (bbDesc.SampleDesc.Count > 1) {
        if (!m_msaaResolve || m_resolveW != bbDesc.Width || m_resolveH != bbDesc.Height || m_resolveFmt != cleanFmt) {
            if (!CanAllocateCaptureTexture(m_caps.adapterLuid, uint64_t(bbDesc.Width) * bbDesc.Height * simd::BytesPerPixel(cleanFmt))) {
                backBuffer.Reset();
                ReleaseSRWLockExclusive(&m_d11Lock);
                if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D11 MSAA resolve texture exceeds VRAM budget");
                return false;
            }
            if (m_msaaResolveSrv) { m_msaaResolveSrv->Release(); m_msaaResolveSrv = nullptr; }
            if (m_msaaResolve) { m_msaaResolve->Release(); m_msaaResolve = nullptr; }
            D3D11_TEXTURE2D_DESC resDesc{};
            resDesc.Width      = bbDesc.Width;
            resDesc.Height     = bbDesc.Height;
            resDesc.MipLevels  = 1;
            resDesc.ArraySize  = 1;
            resDesc.Format     = cleanFmt;
            resDesc.SampleDesc = { 1, 0 };
            resDesc.Usage      = D3D11_USAGE_DEFAULT;
            if (SUCCEEDED(m_device->CreateTexture2D(&resDesc, nullptr, &m_msaaResolve))) {
                m_resolveW   = bbDesc.Width;
                m_resolveH   = bbDesc.Height;
                m_resolveFmt = cleanFmt;
            }
        }
        if (!m_msaaResolve) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_d11Lock);
            if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D11 MSAA resolve texture allocation failed");
            return false;
        }
        m_ctx->ResolveSubresource(m_msaaResolve, 0, backBuffer.Get(), 0, cleanFmt);
        copySource = m_msaaResolve;
    }

    HarvestStagingBatchLocked(false, kCpuQueueSlots);
    if (m_harvestFailed) {
        if (errBuf && errCap && !m_lastHarvestError.empty()) {
            std::snprintf(errBuf, errCap, "%s", m_lastHarvestError.c_str());
        }
        backBuffer.Reset();
        ReleaseSRWLockExclusive(&m_d11Lock);
        return false;
    }

    if (m_stQueued >= m_activeStagingSlots) {
        backBuffer.Reset();
        if (!strictNoDrop) {
            m_ringSkips.fetch_add(1, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&m_d11Lock);
            return false;
        }
        const uint64_t savedGen = m_sessionGen;
        const uint64_t waitStartUs = QpcUs11();
        const auto spaceDeadline = GetTickCount64() + 20000;
        while (GetTickCount64() < spaceDeadline && m_sessionArmed && m_sessionGen == savedGen && m_stQueued >= m_activeStagingSlots) {
            HarvestStagingBatchLocked(true, kCpuQueueSlots);
            if (m_harvestFailed) break;
            if (m_stQueued < m_activeStagingSlots) break;
            ReleaseSRWLockExclusive(&m_d11Lock);
            if (workerWakeEvt) SetEvent(workerWakeEvt);
            if (m_sessionStopEvt) {
                HANDLE waits[2] = { m_cpuSpaceEvt, m_sessionStopEvt };
                if (WaitForMultipleObjects(2, waits, FALSE, 10) == WAIT_OBJECT_0 + 1) {
                    AcquireSRWLockExclusive(&m_d11Lock);
                    break;
                }
            } else {
                WaitForSingleObject(m_cpuSpaceEvt, 10);
            }
            AcquireSRWLockExclusive(&m_d11Lock);
        }
        const uint64_t waitEndUs = QpcUs11();
        if (waitEndUs > waitStartUs) {
            const uint64_t waitedUs = waitEndUs - waitStartUs;
            m_ringWaitSumUs.fetch_add(waitedUs, std::memory_order_relaxed);
            uint64_t prevMax = m_ringWaitMaxUs.load(std::memory_order_relaxed);
            while (waitedUs > prevMax && !m_ringWaitMaxUs.compare_exchange_weak(prevMax, waitedUs, std::memory_order_relaxed)) {}
        }
        const bool stoppedStWait = !m_sessionArmed || m_sessionGen != savedGen ||
                                   (m_sessionStopEvt && WaitForSingleObject(m_sessionStopEvt, 0) == WAIT_OBJECT_0);
        if (stoppedStWait) {
            backBuffer.Reset();
            if (errBuf && errCap) std::snprintf(errBuf, errCap, "session_stopping");
            ReleaseSRWLockExclusive(&m_d11Lock);
            return false;
        }
        if (m_harvestFailed) {
            backBuffer.Reset();
            if (errBuf && errCap && !m_lastHarvestError.empty()) {
                std::snprintf(errBuf, errCap, "%s", m_lastHarvestError.c_str());
            }
            ReleaseSRWLockExclusive(&m_d11Lock);
            return false;
        }
        if (m_resizeDepth > 0 || m_resizeGen != startResizeGen ||
            m_stQueued >= m_activeStagingSlots ||
            FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(backBuffer.GetAddressOf()))) || !backBuffer)
        {
            backBuffer.Reset();
            m_ringSkips.fetch_add(1, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&m_d11Lock);
            return false;
        }
        backBuffer->GetDesc(&bbDesc);
        cleanFmt = TypelessToUnorm11(bbDesc.Format);
        if (!checkStrictSourceSizeLocked(bbDesc.Width, bbDesc.Height)) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_d11Lock);
            return false;
        }
        if (bbDesc.SampleDesc.Count > 1) {
            m_ctx->ResolveSubresource(m_msaaResolve, 0, backBuffer.Get(), 0, cleanFmt);
            copySource = m_msaaResolve;
        } else {
            copySource = backBuffer.Get();
        }
    }

    StagingSlot& ws = m_staging[m_stWrite];
    if (!ws.tex || ws.width != bbDesc.Width || ws.height != bbDesc.Height || ws.format != cleanFmt) {
        const uint64_t stagingBytes = uint64_t(bbDesc.Width) * bbDesc.Height * simd::BytesPerPixel(cleanFmt);
        SystemMemorySnapshot memSnap{};
        if (!CanAllocateReadbackBuffer(m_caps.adapterLuid, m_caps.isUmaArchitecture, stagingBytes, &memSnap)) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_d11Lock);
            if (errBuf && errCap) {
                const unsigned long long reqMib = static_cast<unsigned long long>((stagingBytes + (1024ULL * 1024ULL - 1ULL)) >> 20);
                if (m_caps.isUmaArchitecture || !memSnap.valid) {
                    std::snprintf(errBuf, errCap, "D3D11 staging buffer (%llu MiB) exceeds available %s budget",
                                  reqMib, m_caps.isUmaArchitecture ? "UMA VRAM" : "system commit");
                } else {
                    std::snprintf(errBuf, errCap,
                                  "D3D11 staging buffer (%llu MiB) exceeds available system commit budget (availPhys=%llu MiB, availCommit=%llu/%llu MiB)",
                                  reqMib,
                                  static_cast<unsigned long long>(memSnap.availPhysBytes >> 20),
                                  static_cast<unsigned long long>(memSnap.availCommitBytes >> 20),
                                  static_cast<unsigned long long>(memSnap.totalCommitBytes >> 20));
                }
            }
            return false;
        }
        if (ws.tex) { ws.tex->Release(); ws.tex = nullptr; }
        D3D11_TEXTURE2D_DESC stDesc{};
        stDesc.Width          = bbDesc.Width;
        stDesc.Height         = bbDesc.Height;
        stDesc.MipLevels      = 1;
        stDesc.ArraySize      = 1;
        stDesc.Format         = cleanFmt;
        stDesc.SampleDesc     = { 1, 0 };
        stDesc.Usage          = D3D11_USAGE_STAGING;
        stDesc.BindFlags      = 0;
        stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = m_device->CreateTexture2D(&stDesc, nullptr, &ws.tex);
        if (FAILED(hr) || !ws.tex) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_d11Lock);
            if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D11 CreateTexture2D STAGING failed (0x%08X)", static_cast<unsigned>(hr));
            return false;
        }
    }

    m_ctx->CopyResource(ws.tex, copySource);
    backBuffer.Reset();

    ws.width      = bbDesc.Width;
    ws.height     = bbDesc.Height;
    ws.format     = cleanFmt;
    ws.colorSpace = m_colorSpace;
    ws.sessionGen = m_sessionGen;
    ws.frameIndex = frameIndex;
    ws.captureQpcUs      = captureQpcUs;
    ws.queued     = true;

    m_stWrite = (m_stWrite + 1) % m_activeStagingSlots;
    ++m_stQueued;

    ReleaseSRWLockExclusive(&m_d11Lock);
    if (workerWakeEvt) SetEvent(workerWakeEvt);
    outPresentWorkUs = QpcUs11() - t0;
    return true;
}

uint32_t D3D11Backend::FlushAllStagingFrames() {
    AcquireSRWLockExclusive(&m_d11Lock);
    uint32_t n = m_mtProtected ? HarvestStagingBatchLocked(true, kCpuQueueSlots) : 0;
    ReleaseSRWLockExclusive(&m_d11Lock);
    return n;
}

bool D3D11Backend::ConsumeFrames(
    bool                         flushAll,
    const FrameReadyCallback&    readbackCb,
    const ZeroCopyFrameCallback& zeroCopyCb)
{
    auto deadline = GetTickCount64() + 5000;

    // 1. Drain any completed Zero-Copy slots (including real `8x8` GPU telemetry when `hasGpuTelemetry` is true!)
    if (m_zeroCopyActive.load(std::memory_order_acquire)) {
        while (true) {
            AcquireSRWLockExclusive(&m_d11Lock);
            if (!m_zcInFence || m_zcInFlight == 0) {
                ReleaseSRWLockExclusive(&m_d11Lock);
                break;
            }
            const uint32_t idx = m_zcRead;
            ZeroCopySlot11& zs = m_zcSlots[idx];
            if (!zs.inFlight || zs.handedToEncoder) {
                ReleaseSRWLockExclusive(&m_d11Lock);
                break;
            }
            if (!CheckFence11Done(m_device, m_zcInFence, zs.inputFv, m_deviceRemovedHr)) {
                if (FAILED(m_deviceRemovedHr.load(std::memory_order_relaxed))) {
                    ReleaseSRWLockExclusive(&m_d11Lock);
                    break;
                }
                if (!flushAll && m_zcSlotCount > 1 && m_zcInFlight < m_zcSlotCount - 1) {
                    ReleaseSRWLockExclusive(&m_d11Lock);
                    break;
                }
                const uint64_t waitFv = zs.inputFv;
                const uint64_t expectedGen = zs.sessionGen;
                const ULONGLONG waitDeadline = GetTickCount64() + (flushAll ? 5000ULL : 20ULL);
                while (!CheckFence11Done(m_device, m_zcInFence, waitFv, m_deviceRemovedHr)) {
                    const ULONGLONG nowTick = GetTickCount64();
                    if (nowTick >= waitDeadline || FAILED(m_deviceRemovedHr.load(std::memory_order_relaxed))) break;
                    const DWORD remMs = static_cast<DWORD>(waitDeadline - nowTick);
                    if (m_zcWaitEvt) ResetEvent(m_zcWaitEvt);
                    m_zcInFence->SetEventOnCompletion(waitFv, m_zcWaitEvt);
                    if (CheckFence11Done(m_device, m_zcInFence, waitFv, m_deviceRemovedHr)) break;
                    ReleaseSRWLockExclusive(&m_d11Lock);
                    WaitForSingleObject(m_zcWaitEvt, remMs);
                    AcquireSRWLockExclusive(&m_d11Lock);
                    if (!m_zcSlots[idx].inFlight || m_zcSlots[idx].handedToEncoder ||
                        m_zcSlots[idx].sessionGen != expectedGen || !flushAll)
                    {
                        break;
                    }
                }
                if (!m_zcSlots[idx].inFlight || m_zcSlots[idx].handedToEncoder ||
                    m_zcSlots[idx].sessionGen != expectedGen ||
                    !CheckFence11Done(m_device, m_zcInFence, waitFv, m_deviceRemovedHr))
                {
                    ReleaseSRWLockExclusive(&m_d11Lock);
                    break;
                }
            }

            ZeroCopyReadyFrame zf{};
            zf.vramSlot   = idx;
            zf.gpuReadyFv = zs.inputFv;
            zf.releaseFv  = zs.releaseTargetFv;
            zf.sessionGen = zs.sessionGen;
            zf.frameIndex = zs.frameIndex;
            zf.captureQpcUs      = zs.captureQpcUs;

            if (zs.hasGpuTelemetry && zs.telStagingBuf && m_mtProtected && m_ctx) {
                D3D11_MAPPED_SUBRESOURCE tm{};
                HRESULT mhr = m_ctx->Map(zs.telStagingBuf, 0, D3D11_MAP_READ,
                                         flushAll ? 0u : D3D11_MAP_FLAG_DO_NOT_WAIT, &tm);
                if (!flushAll && mhr == DXGI_ERROR_WAS_STILL_DRAWING) {
                    // Some drivers refresh cached retirement state on the first nonblocking Map.
                    mhr = m_ctx->Map(zs.telStagingBuf, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &tm);
                }
                if (mhr == DXGI_ERROR_WAS_STILL_DRAWING) {
                    if (!flushAll && m_zcSlotCount > 1 && m_zcInFlight < m_zcSlotCount - 1) {
                        ReleaseSRWLockExclusive(&m_d11Lock);
                        break;
                    }
                    mhr = m_ctx->Map(zs.telStagingBuf, 0, D3D11_MAP_READ, 0u, &tm);
                }
                if (SUCCEEDED(mhr) && tm.pData) {
                    const uint32_t* lumaWords = static_cast<const uint32_t*>(tm.pData);
                    double sum = 0.0, sumSq = 0.0;
                    for (int k = 0; k < 64; ++k) {
                        uint8_t lv = static_cast<uint8_t>(std::min<uint32_t>(255u, lumaWords[k]));
                        zf.telemetry.sampleGrid[k] = lv;
                        sum   += lv;
                        sumSq += static_cast<double>(lv) * lv;
                    }
                    m_ctx->Unmap(zs.telStagingBuf, 0);
                    // CaptureManager advances the single motion baseline strictly after verdict commit and skip_initial_frames.
                    zf.telemetry.lumaMean      = sum / 64.0;
                    double var                 = std::max(0.0, (sumSq / 64.0) - zf.telemetry.lumaMean * zf.telemetry.lumaMean);
                    zf.telemetry.lumaStd       = std::sqrt(var);
                    zf.telemetry.motionMad     = 0.0;
                    zf.telemetry.isBlackFrame  = (zf.telemetry.lumaMean < 3.0 && zf.telemetry.lumaStd < 2.0);
                    zf.telemetry.isFrozenFrame = false;
                    zf.telemetry.valid         = true;
                    zf.telemetry.hasSampleGrid = true;
                } else if (mhr == DXGI_ERROR_DEVICE_REMOVED || mhr == DXGI_ERROR_DEVICE_RESET) {
                    m_deviceRemovedHr.store(mhr, std::memory_order_relaxed);
                }
            }

            zs.handedToEncoder = true;
            m_zcRead = (m_zcRead + 1) % m_zcSlotCount;
            ReleaseSRWLockExclusive(&m_d11Lock);

            if (zeroCopyCb) zeroCopyCb(zf);
            else DiscardZeroCopySlot(zf);
        }
    }

    // 2. Interleaved Staging Harvest <-> CPU Ring Drain Loop (`Correctness #1`: drains ANY queued staging frames even
    //    when CPU ring had < kStagingSlots free space, without ever blocking on our own `m_cpuSpaceEvt`!)
    while (true) {
        if (m_mtProtected) {
            AcquireSRWLockExclusive(&m_d11Lock);
            if (m_stQueued > 0) {
                HarvestStagingBatchLocked(flushAll, kCpuQueueSlots);
            }
            ReleaseSRWLockExclusive(&m_d11Lock);
        }

        uint32_t drainedThisPass = 0;
        while (true) {
            AcquireSRWLockExclusive(&m_cpuLock);
            if (m_cpuReady == 0) {
                ReleaseSRWLockExclusive(&m_cpuLock);
                break;
            }
            CpuFrameSlot& cs = m_cpuRing[m_cpuRead];
            if (!cs.ready) {
                ReleaseSRWLockExclusive(&m_cpuLock);
                break;
            }
            RuntimeGpuCapabilities caps = GetCapabilities();
            MappedReadbackFrame frame{};
            frame.data         = cs.bytes.data();
            frame.dataCapacity = cs.validBytes;
            frame.width        = cs.width;
            frame.height       = cs.height;
            frame.rowPitch     = cs.rowPitch;
            frame.format       = cs.format;
            frame.colorSpace   = cs.colorSpace;
            frame.frameIndex   = cs.frameIndex;
            frame.captureQpcUs        = cs.captureQpcUs;
            frame.vendorId     = caps.vendorId;
            frame.adapterLuid  = caps.adapterLuid;
            std::snprintf(frame.gpuName, sizeof(frame.gpuName), "%s", caps.adapterName.c_str());
            ReleaseSRWLockExclusive(&m_cpuLock);

            if (readbackCb) readbackCb(frame);

            AcquireSRWLockExclusive(&m_cpuLock);
            const uint32_t cpuCapNow = m_activeCpuSlots ? m_activeCpuSlots : kCpuQueueSlots;
            cs.ready  = false;
            m_cpuRead = (m_cpuRead + 1) % cpuCapNow;
            if (m_cpuReady > 0) --m_cpuReady;
            ReleaseSRWLockExclusive(&m_cpuLock);
            if (m_cpuSpaceEvt) SetEvent(m_cpuSpaceEvt);
            ++drainedThisPass;
        }

        if (!flushAll) break;

        AcquireSRWLockShared(&m_d11Lock);
        const uint32_t remStaging = m_stQueued;
        ReleaseSRWLockShared(&m_d11Lock);

        if (!remStaging) break;
        if (!drainedThisPass && (!m_mtProtected || GetTickCount64() >= deadline)) break;
        if (drainedThisPass) deadline = GetTickCount64() + 5000;
        else Sleep(1);
    }

    AcquireSRWLockShared(&m_d11Lock);
    bool clean = !m_harvestFailed;
    if (flushAll) {
        if (m_stQueued) clean = false;
        for (const auto& zs : m_zcSlots) if (zs.inFlight && !zs.handedToEncoder) clean = false;
    }
    ReleaseSRWLockShared(&m_d11Lock);
    return clean;
}

bool D3D11Backend::EncodeAndReleaseZeroCopySlot(const ZeroCopyReadyFrame& zf, int64_t mediaPtsUs, std::string& outErr) {
    AcquireSRWLockExclusive(&m_d11Lock);
    const uint64_t releaseFv = ++m_nextRelFv;
    ReleaseSRWLockExclusive(&m_d11Lock);

    bool acceptedByEncoder = false;
    bool ok = m_nvZeroCopy.EncodeVramSlot(
        zf.vramSlot, zf.gpuReadyFv, releaseFv, zf.frameIndex, mediaPtsUs, acceptedByEncoder, outErr);
    // CRITICAL (`Safety #4` + `P1 #2`): ONLY discard when NVENC did NOT accept the slot, and NEVER advance `m_zcRelFence`
    // out of order on the game context (which could jump past an earlier slot still held by NVENC)!
    if (!ok && !acceptedByEncoder) {
        AcquireSRWLockExclusive(&m_d11Lock);
        if (m_nextRelFv == releaseFv) --m_nextRelFv;
        ReleaseSRWLockExclusive(&m_d11Lock);
        DiscardZeroCopySlot(zf);
    }
    return ok;
}

void D3D11Backend::DiscardZeroCopySlot(const ZeroCopyReadyFrame& zf) {
    CompleteZeroCopySlot(zf.vramSlot, zf.sessionGen, 0, false);
}

void D3D11Backend::OnBeforeResizeBuffers() {
    AcquireSRWLockExclusive(&m_d11Lock);
    ++m_resizeDepth;
    ++m_resizeGen;
    if (m_sessionArmed && m_stQueued > 0 && m_ctx) {
        HarvestStagingBatchLocked(true, kCpuQueueSlots);
    }
    if (m_ctx) {
        m_ctx->Flush(); // Ensure all pending CopyResource/ResolveSubresource commands reading old backbuffers are flushed!
    }
    ReleaseSRWLockExclusive(&m_d11Lock);
}

void D3D11Backend::OnAfterResizeBuffers() {
    AcquireSRWLockExclusive(&m_d11Lock);
    if (m_resizeDepth > 0) --m_resizeDepth;
    ++m_resizeGen;
    ReleaseSRWLockExclusive(&m_d11Lock);
}

void D3D11Backend::ReleaseStagingResourcesLocked(bool releaseDevice) {
    for (uint32_t i = 0; i < kStagingSlots; ++i) {
        if (m_staging[i].tex) { m_staging[i].tex->Release(); m_staging[i].tex = nullptr; }
        m_staging[i].queued = false;
    }
    for (uint32_t i = 0; i < NvEncD3D12ZeroCopy::kMaxZeroCopySlots; ++i) {
        ZeroCopySlot11& zs = m_zcSlots[i];
        if (zs.srv) { zs.srv->Release(); zs.srv = nullptr; }
        if (zs.tex) {
            if (CheckFence11Done(m_device, m_zcRelFence, zs.releaseTargetFv, m_deviceRemovedHr) && !zs.quarantined) {
                zs.tex->Release();
            } else {
                m_quarantinedLeaks.push_back(zs.tex);
            }
            zs.tex = nullptr;
        }
        if (zs.telStagingBuf) { zs.telStagingBuf->Release(); zs.telStagingBuf = nullptr; }
        zs.inFlight = zs.handedToEncoder = zs.hasGpuTelemetry = false;
    }
    if (m_msaaResolveSrv)   { m_msaaResolveSrv->Release();   m_msaaResolveSrv   = nullptr; }
    if (m_msaaResolve)      { m_msaaResolve->Release();      m_msaaResolve      = nullptr; }
    if (m_srcSrvScratchSrv) { m_srcSrvScratchSrv->Release(); m_srcSrvScratchSrv = nullptr; }
    if (m_srcSrvScratch)    { m_srcSrvScratch->Release();    m_srcSrvScratch    = nullptr; }
    if (m_csUavOutView) { m_csUavOutView->Release(); m_csUavOutView = nullptr; }
    if (m_csUavOutTex)  { m_csUavOutTex->Release();  m_csUavOutTex  = nullptr; }
    m_stWrite = m_stRead = m_stQueued = 0;
    m_zcWrite = m_zcRead = m_zcInFlight = 0;

    AcquireSRWLockExclusive(&m_cpuLock);
    for (uint32_t i = 0; i < kCpuQueueSlots; ++i) {
        std::vector<uint8_t>().swap(m_cpuRing[i].bytes);
        m_cpuRing[i].validBytes = 0;
        m_cpuRing[i].ready      = false;
    }
    m_cpuWrite = m_cpuRead = m_cpuReady = 0;
    ReleaseSRWLockExclusive(&m_cpuLock);

    if (releaseDevice) {
        SetContextMultithreadProtectionLocked(false);
        if (m_telUav)     { m_telUav->Release();     m_telUav     = nullptr; }
        if (m_telUavBuf)  { m_telUavBuf->Release();  m_telUavBuf  = nullptr; }
        if (m_csConstBuf) { m_csConstBuf->Release(); m_csConstBuf = nullptr; }
        if (m_csTelemetry){ m_csTelemetry->Release();m_csTelemetry= nullptr; }
        if (m_csConvert)  { m_csConvert->Release();  m_csConvert  = nullptr; }
        m_csInitAttempted = false;

        if (m_zcRelFence) { m_zcRelFence->Release(); m_zcRelFence = nullptr; }
        if (m_zcInFence)  { m_zcInFence->Release();  m_zcInFence  = nullptr; }
        if (m_ctx4)       { m_ctx4->Release();       m_ctx4       = nullptr; }
        if (m_device5)    { m_device5->Release();    m_device5    = nullptr; }
        if (m_ctx)        { m_ctx->Release();        m_ctx        = nullptr; }
        if (m_device)     { m_device->Release();     m_device     = nullptr; }
    }
}

void D3D11Backend::Shutdown() {
    m_nvZeroCopy.Stop(3000);
    AcquireSRWLockExclusive(&m_d11Lock);
    m_sessionArmed = false;
    m_zeroCopyActive.store(false, std::memory_order_release);
    ReleaseStagingResourcesLocked(true);
    ReleaseSRWLockExclusive(&m_d11Lock);
}

std::string D3D11Backend::GetLastHarvestError() const {
    AcquireSRWLockShared(&m_d11Lock);
    std::string copy = m_lastHarvestError;
    ReleaseSRWLockShared(&m_d11Lock);
    return copy;
}

} // namespace uecap

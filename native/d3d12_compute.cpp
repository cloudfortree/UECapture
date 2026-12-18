#include "d3d12_compute.h"
#include "minhook_lite.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace uecap {

namespace {

// Build-time precompiled Shader Model 5.0 (`cs_5_0`) DXBC from `native/shaders/uecap_d3d12_cs.hlsl`.
#include "uecap_cs_convert.h"
#include "uecap_cs_convert_semi_planar.h"
#include "uecap_cs_telemetry64.h"

DXGI_FORMAT MakeSrvCompatibleFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:  return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:  return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return fmt;
    }
}

} // namespace

D3D12ComputePrepass::~D3D12ComputePrepass() {
    Shutdown();
}

void D3D12ComputePrepass::Swap(D3D12ComputePrepass& other) noexcept {
    using std::swap;
    swap(m_device, other.m_device);
    swap(m_rootSig, other.m_rootSig);
    swap(m_psoConvert, other.m_psoConvert);
    swap(m_psoSemiPlanar, other.m_psoSemiPlanar);
    swap(m_psoTelemetry, other.m_psoTelemetry);
    swap(m_srvUavHeap, other.m_srvUavHeap);
    swap(m_descStep, other.m_descStep);
    swap(m_telemetryUav, other.m_telemetryUav);
    swap(m_telemetryRb, other.m_telemetryRb);
    swap(m_descCache, other.m_descCache);
    swap(m_initDiag, other.m_initDiag);
}

bool D3D12ComputePrepass::Initialize(ID3D12Device* device, std::string& outErr) {
    Shutdown();
    if (!device) return false;

    HMODULE hD3d12 = hook::LoadSystem32Module(L"d3d12.dll");
    if (!hD3d12) {
        outErr = "d3d12.dll not available";
        m_initDiag = outErr;
        return false;
    }
    auto fnSerRoot = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
        GetProcAddress(hD3d12, "D3D12SerializeRootSignature"));
    if (!fnSerRoot) {
        outErr = "D3D12SerializeRootSignature missing";
        m_initDiag = outErr;
        return false;
    }

    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors     = 1;
    srvRange.BaseShaderRegister = 0;

    D3D12_DESCRIPTOR_RANGE uavRange{};
    uavRange.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors     = 1;
    uavRange.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = 8;
    params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges   = &srvRange;
    params[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges   = &uavRange;
    params[2].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 3;
    rsDesc.pParameters   = params;
    rsDesc.Flags         = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob* rsBlob  = nullptr;
    ID3DBlob* errBlob = nullptr;
    if (FAILED(fnSerRoot(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob))) {
        if (errBlob) { outErr.assign(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize()); errBlob->Release(); }
        m_initDiag = outErr;
        return false;
    }
    HRESULT hr = device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&m_rootSig));
    rsBlob->Release();
    if (FAILED(hr) || !m_rootSig) {
        outErr = "CreateRootSignature failed";
        m_initDiag = outErr;
        return false;
    }

    // Decoupled PSO creation (`C1`): instantiate each precompiled DXBC independently without `||` short-circuit!
    auto createCsPso = [&](const void* dxbc, size_t dxbcSize, ID3D12PipelineState** outPso, std::string& stageDiag) -> bool {
        if (!dxbc || dxbcSize == 0) {
            stageDiag = "missing precompiled DXBC";
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = m_rootSig;
        psoDesc.CS             = { dxbc, dxbcSize };
        HRESULT phr = device->CreateComputePipelineState(&psoDesc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(outPso));
        if (FAILED(phr) || !*outPso) {
            char buf[64]{};
            std::snprintf(buf, sizeof(buf), "CreateComputePipelineState failed (hr=0x%08lX)", static_cast<unsigned long>(phr));
            stageDiag = buf;
            return false;
        }
        stageDiag = "ok";
        return true;
    };

    std::string dConv, dSemi, dTel;
    bool okConv = createCsPso(g_uecap_cs_convert, sizeof(g_uecap_cs_convert), &m_psoConvert, dConv);
    bool okSemi = createCsPso(g_uecap_cs_convert_semi_planar, sizeof(g_uecap_cs_convert_semi_planar), &m_psoSemiPlanar, dSemi);
    bool okTel  = createCsPso(g_uecap_cs_telemetry64, sizeof(g_uecap_cs_telemetry64), &m_psoTelemetry, dTel);
    m_initDiag  = "CS_Convert=" + dConv + "; CS_SemiPlanar=" + dSemi + "; CS_Telemetry=" + dTel;

    if (!okConv && !okSemi && !okTel) {
        outErr = m_initDiag;
        Shutdown();
        return false;
    }

    // 96 descriptors: [0..31] image convert (16 slots), [32..63] semi-planar convert (16 slots), [64..95] telemetry (12 slots)
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = kTelemetrySlots * 4;
    hd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&m_srvUavHeap)))) {
        outErr = "CreateDescriptorHeap failed";
        m_initDiag += "; " + outErr;
        Shutdown();
        return false;
    }
    m_descStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (okTel) {
        D3D12_HEAP_PROPERTIES defHeap{};
        defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;

        D3D12_RESOURCE_DESC bDesc{};
        bDesc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
        bDesc.Width            = 256;
        bDesc.Height           = 1;
        bDesc.DepthOrArraySize = 1;
        bDesc.MipLevels        = 1;
        bDesc.SampleDesc.Count = 1;
        bDesc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        for (uint32_t i = 0; i < kTelemetrySlots; ++i) {
            D3D12_RESOURCE_DESC uavBufDesc = bDesc;
            uavBufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_telemetryUav[i]))) ||
                FAILED(device->CreateCommittedResource(&rbHeap,  D3D12_HEAP_FLAG_NONE, &bDesc,      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_telemetryRb[i]))))
            {
                if (m_psoTelemetry) { m_psoTelemetry->Release(); m_psoTelemetry = nullptr; }
                break;
            }
            // Pre-create constant per-slot telemetry output UAV descriptor once (`PERF-05`).
            const uint32_t uavIdx = i * 4 + 3;
            D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = m_srvUavHeap->GetCPUDescriptorHandleForHeapStart();
            D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
            uavDesc.Format              = DXGI_FORMAT_R32_TYPELESS;
            uavDesc.ViewDimension       = D3D12_UAV_DIMENSION_BUFFER;
            uavDesc.Buffer.FirstElement = 0;
            uavDesc.Buffer.NumElements  = 64;
            uavDesc.Buffer.Flags        = D3D12_BUFFER_UAV_FLAG_RAW;
            device->CreateUnorderedAccessView(
                m_telemetryUav[i], nullptr, &uavDesc,
                D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(uavIdx) * m_descStep });
            m_descCache[uavIdx] = CachedDescriptorEntry{ m_telemetryUav[i], DXGI_FORMAT_R32_TYPELESS, 64u, true, true };
        }
    }

    m_device = device;
    m_device->AddRef();
    return IsReady();
}

bool D3D12ComputePrepass::RecordImageConvert(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*            srcSrvTex,
    DXGI_FORMAT                srcFmt,
    simd::SourceColorKind      srcColorKind,
    bool                       outputHdr10Pq,
    uint32_t                   srcW,
    uint32_t                   srcH,
    ID3D12Resource*            dstUavTex,
    DXGI_FORMAT                dstUavFmt,
    uint32_t                   dstW,
    uint32_t                   dstH,
    float                      hdrPaperWhiteNits,
    uint32_t                   descriptorRingSlot)
{
    if (!HasConvertPso() || !cmdList || !srcSrvTex || !dstUavTex) return false;

    if (descriptorRingSlot >= kTelemetrySlots) return false;
    const uint32_t srvIdx = descriptorRingSlot * 4;
    const uint32_t uavIdx = srvIdx + 1;

    D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = m_srvUavHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();

    const DXGI_FORMAT srvFmt = MakeSrvCompatibleFormat(srcFmt);
    auto& srvEnt = m_descCache[srvIdx];
    if (!srvEnt.valid || srvEnt.isBuffer || srvEnt.resource != srcSrvTex || srvEnt.format != srvFmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format                  = srvFmt;
        srvDesc.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MipLevels     = 1;
        m_device->CreateShaderResourceView(srcSrvTex, &srvDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(srvIdx) * m_descStep });
        srvEnt = CachedDescriptorEntry{ srcSrvTex, srvFmt, 0u, false, true };
    }

    const DXGI_FORMAT uavFmt = MakeSrvCompatibleFormat(dstUavFmt);
    auto& uavEnt = m_descCache[uavIdx];
    if (!uavEnt.valid || uavEnt.isBuffer || uavEnt.resource != dstUavTex || uavEnt.format != uavFmt) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format        = uavFmt;
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        m_device->CreateUnorderedAccessView(dstUavTex, nullptr, &uavDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(uavIdx) * m_descStep });
        uavEnt = CachedDescriptorEntry{ dstUavTex, uavFmt, 0u, false, true };
    }

    const float whiteNits = (hdrPaperWhiteNits > 20.0f) ? hdrPaperWhiteNits : 200.0f;
    uint32_t whiteBits = 0;
    std::memcpy(&whiteBits, &whiteNits, 4);

    uint32_t modeFlags = outputHdr10Pq ? 4u : 0u;
    if (!outputHdr10Pq && dstW * 2 == (srcW & ~1u) && dstH * 2 == (srcH & ~1u)) modeFlags |= 1u;
    uint32_t rootConsts[8] = {
        srcW, srcH, dstW, dstH,
        static_cast<uint32_t>(srcColorKind),
        whiteBits, modeFlags, 0u
    };

    ID3D12DescriptorHeap* heaps[1] = { m_srvUavHeap };
    cmdList->SetDescriptorHeaps(1, heaps);
    cmdList->SetComputeRootSignature(m_rootSig);
    cmdList->SetPipelineState(m_psoConvert);
    cmdList->SetComputeRoot32BitConstants(0, 8, rootConsts, 0);
    cmdList->SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(srvIdx) * m_descStep });
    cmdList->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(uavIdx) * m_descStep });

    cmdList->Dispatch((dstW + 15) / 16, (dstH + 15) / 16, 1);
    return true;
}

bool D3D12ComputePrepass::RecordSemiPlanarConvert(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*            srcSrvTex,
    DXGI_FORMAT                srcFmt,
    simd::SourceColorKind      srcColorKind,
    bool                       outputHdr10Pq,
    uint32_t                   srcW,
    uint32_t                   srcH,
    ID3D12Resource*            dstUavBuffer,
    uint32_t                   dstW,
    uint32_t                   dstH,
    bool                       is10BitP010,
    float                      hdrPaperWhiteNits,
    uint32_t                   descriptorRingSlot)
{
    if (!HasSemiPlanarPso() || !cmdList || !srcSrvTex || !dstUavBuffer) return false;
    // NV12 writes 4-pixel DWORDs (requires dstW % 4 == 0, dstH % 2 == 0); P010 writes 2-pixel DWORDs (dstW % 2 == 0, dstH % 2 == 0)
    if ((dstH & 1u) != 0 || (is10BitP010 ? (dstW & 1u) : (dstW & 3u)) != 0) return false;

    if (descriptorRingSlot >= kTelemetrySlots) return false;
    const uint32_t srvIdx = descriptorRingSlot * 4;
    const uint32_t uavIdx = srvIdx + 1;

    D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = m_srvUavHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();

    const DXGI_FORMAT srvFmt = MakeSrvCompatibleFormat(srcFmt);
    auto& srvEnt = m_descCache[srvIdx];
    if (!srvEnt.valid || srvEnt.isBuffer || srvEnt.resource != srcSrvTex || srvEnt.format != srvFmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format                  = srvFmt;
        srvDesc.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MipLevels     = 1;
        m_device->CreateShaderResourceView(srcSrvTex, &srvDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(srvIdx) * m_descStep });
        srvEnt = CachedDescriptorEntry{ srcSrvTex, srvFmt, 0u, false, true };
    }

    const size_t totalBytes = is10BitP010
        ? (static_cast<size_t>(dstW) * dstH * 3)
        : ((static_cast<size_t>(dstW) * dstH * 3) / 2);
    const UINT numElems = static_cast<UINT>(totalBytes / 4);

    auto& uavEnt = m_descCache[uavIdx];
    if (!uavEnt.valid || !uavEnt.isBuffer || uavEnt.resource != dstUavBuffer || uavEnt.numElems != numElems) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format              = DXGI_FORMAT_R32_TYPELESS;
        uavDesc.ViewDimension       = D3D12_UAV_DIMENSION_BUFFER;
        uavDesc.Buffer.FirstElement = 0;
        uavDesc.Buffer.NumElements  = numElems;
        uavDesc.Buffer.Flags        = D3D12_BUFFER_UAV_FLAG_RAW;
        m_device->CreateUnorderedAccessView(dstUavBuffer, nullptr, &uavDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(uavIdx) * m_descStep });
        uavEnt = CachedDescriptorEntry{ dstUavBuffer, DXGI_FORMAT_R32_TYPELESS, numElems, true, true };
    }

    const float whiteNits = (hdrPaperWhiteNits > 20.0f) ? hdrPaperWhiteNits : 200.0f;
    uint32_t whiteBits = 0;
    std::memcpy(&whiteBits, &whiteNits, 4);

    uint32_t modeFlags = (is10BitP010 ? 2u : 0u) | ((is10BitP010 && outputHdr10Pq) ? 4u : 0u);
    if (!outputHdr10Pq && dstW * 2 == (srcW & ~1u) && dstH * 2 == (srcH & ~1u)) modeFlags |= 1u;
    uint32_t rootConsts[8] = {
        srcW, srcH, dstW, dstH,
        static_cast<uint32_t>(srcColorKind),
        whiteBits, modeFlags, 0u
    };

    ID3D12DescriptorHeap* heaps[1] = { m_srvUavHeap };
    cmdList->SetDescriptorHeaps(1, heaps);
    cmdList->SetComputeRootSignature(m_rootSig);
    cmdList->SetPipelineState(m_psoSemiPlanar);
    cmdList->SetComputeRoot32BitConstants(0, 8, rootConsts, 0);
    cmdList->SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(srvIdx) * m_descStep });
    cmdList->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(uavIdx) * m_descStep });

    const uint32_t unitsX = is10BitP010 ? ((dstW + 1) / 2) : ((dstW + 3) / 4);
    const uint32_t unitsY = (dstH + 1) / 2;
    cmdList->Dispatch((unitsX + 7) / 8, (unitsY + 7) / 8, 1);
    return true;
}

bool D3D12ComputePrepass::RecordTelemetrySample64(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*            srcSrvTex,
    DXGI_FORMAT                srcFmt,
    simd::SourceColorKind      srcColorKind,
    uint32_t                   srcW,
    uint32_t                   srcH,
    float                      hdrPaperWhiteNits,
    uint32_t                   telemetrySlot)
{
    if (!HasTelemetryPso() || !cmdList || !srcSrvTex) return false;

    if (telemetrySlot >= kTelemetrySlots) return false;
    const uint32_t tSlot = telemetrySlot;
    if (!m_telemetryUav[tSlot] || !m_telemetryRb[tSlot]) return false;

    const uint32_t srvIdx = tSlot * 4 + 2;
    const uint32_t uavIdx = srvIdx + 1;

    D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = m_srvUavHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();

    const DXGI_FORMAT srvFmt = MakeSrvCompatibleFormat(srcFmt);
    auto& srvEnt = m_descCache[srvIdx];
    if (!srvEnt.valid || srvEnt.isBuffer || srvEnt.resource != srcSrvTex || srvEnt.format != srvFmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format                  = srvFmt;
        srvDesc.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MipLevels     = 1;
        m_device->CreateShaderResourceView(srcSrvTex, &srvDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(srvIdx) * m_descStep });
        srvEnt = CachedDescriptorEntry{ srcSrvTex, srvFmt, 0u, false, true };
    }

    auto& uavEnt = m_descCache[uavIdx];
    if (!uavEnt.valid || !uavEnt.isBuffer || uavEnt.resource != m_telemetryUav[tSlot] || uavEnt.numElems != 64u) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format              = DXGI_FORMAT_R32_TYPELESS;
        uavDesc.ViewDimension       = D3D12_UAV_DIMENSION_BUFFER;
        uavDesc.Buffer.FirstElement = 0;
        uavDesc.Buffer.NumElements  = 64;
        uavDesc.Buffer.Flags        = D3D12_BUFFER_UAV_FLAG_RAW;
        m_device->CreateUnorderedAccessView(m_telemetryUav[tSlot], nullptr, &uavDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(uavIdx) * m_descStep });
        uavEnt = CachedDescriptorEntry{ m_telemetryUav[tSlot], DXGI_FORMAT_R32_TYPELESS, 64u, true, true };
    }

    D3D12_RESOURCE_BARRIER bToUav{};
    bToUav.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bToUav.Transition.pResource   = m_telemetryUav[tSlot];
    bToUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bToUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    bToUav.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    cmdList->ResourceBarrier(1, &bToUav);

    const float whiteNits = (hdrPaperWhiteNits > 20.0f) ? hdrPaperWhiteNits : 200.0f;
    uint32_t whiteBits = 0;
    std::memcpy(&whiteBits, &whiteNits, 4);
    uint32_t rootConsts[8] = {
        srcW, srcH, 8u, 8u,
        static_cast<uint32_t>(srcColorKind),
        whiteBits, 0u, 0u
    };

    ID3D12DescriptorHeap* heaps[1] = { m_srvUavHeap };
    cmdList->SetDescriptorHeaps(1, heaps);
    cmdList->SetComputeRootSignature(m_rootSig);
    cmdList->SetPipelineState(m_psoTelemetry);
    cmdList->SetComputeRoot32BitConstants(0, 8, rootConsts, 0);
    cmdList->SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(srvIdx) * m_descStep });
    cmdList->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(uavIdx) * m_descStep });

    cmdList->Dispatch(1, 1, 1);

    D3D12_RESOURCE_BARRIER bToCopy = bToUav;
    bToCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bToCopy.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cmdList->ResourceBarrier(1, &bToCopy);

    cmdList->CopyBufferRegion(m_telemetryRb[tSlot], 0, m_telemetryUav[tSlot], 0, 256);

    D3D12_RESOURCE_BARRIER bToCommon = bToUav;
    bToCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    bToCommon.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
    cmdList->ResourceBarrier(1, &bToCommon);
    return true;
}

bool D3D12ComputePrepass::ReadTelemetrySlot(
    uint32_t              telemetrySlot,
    uint8_t               prevGrid[64],
    bool                  hasPrev,
    simd::FrameTelemetry& outTel)
{
    if (!HasTelemetryPso()) return false;
    if (telemetrySlot >= kTelemetrySlots) return false;
    const uint32_t tSlot = telemetrySlot;
    if (!m_telemetryRb[tSlot]) return false;

    D3D12_RANGE rd{ 0, 256 };
    void* ptr = nullptr;
    if (FAILED(m_telemetryRb[tSlot]->Map(0, &rd, &ptr)) || !ptr) return false;

    const uint32_t* vals = static_cast<const uint32_t*>(ptr);
    double sum = 0.0, sumSq = 0.0, diffSum = 0.0;
    const bool usePrev = (prevGrid != nullptr && hasPrev);
    for (int i = 0; i < 64; ++i) {
        uint8_t v = static_cast<uint8_t>(std::min<uint32_t>(vals[i], 255u));
        outTel.sampleGrid[i] = v;
        sum   += v;
        sumSq += static_cast<double>(v) * v;
        if (usePrev) diffSum += std::abs(static_cast<int>(v) - static_cast<int>(prevGrid[i]));
        if (prevGrid) prevGrid[i] = v;
    }
    D3D12_RANGE wr{ 0, 0 };
    m_telemetryRb[tSlot]->Unmap(0, &wr);

    const double mean = sum / 64.0;
    const double var  = std::max(0.0, (sumSq / 64.0) - (mean * mean));
    outTel.lumaMean      = mean;
    outTel.lumaStd       = std::sqrt(var);
    outTel.motionMad     = usePrev ? (diffSum / 64.0) : 0.0;
    outTel.isBlackFrame  = (mean < 3.0 && outTel.lumaStd < 2.0);
    outTel.isFrozenFrame = usePrev && (outTel.motionMad < 0.15);
    outTel.valid         = true;
    outTel.hasSampleGrid = true;
    return true;
}

void D3D12ComputePrepass::Quarantine(std::vector<IUnknown*>& objects) {
    auto detach = [&](auto*& obj) {
        if (obj) { objects.push_back(obj); obj = nullptr; }
    };
    for (auto*& tex : m_telemetryUav) detach(tex);
    for (auto*& tex : m_telemetryRb) detach(tex);
    detach(m_srvUavHeap);
    detach(m_psoConvert);
    detach(m_psoSemiPlanar);
    detach(m_psoTelemetry);
    detach(m_rootSig);
    detach(m_device);
    for (uint32_t i = 0; i < kTelemetrySlots * 4; ++i) {
        m_descCache[i] = CachedDescriptorEntry{};
    }
}

void D3D12ComputePrepass::InvalidateDescriptorCache() {
    for (uint32_t i = 0; i < kTelemetrySlots * 4; ++i) {
        // Keep constant per-slot telemetry output UAVs (index `s * 4 + 3`) intact while device is alive;
        // Shutdown() clears the entire array explicitly.
        if ((i & 3u) == 3u && m_telemetryUav[i / 4u] != nullptr) {
            continue;
        }
        m_descCache[i] = CachedDescriptorEntry{};
    }
}

void D3D12ComputePrepass::Shutdown() {
    for (uint32_t i = 0; i < kTelemetrySlots * 4; ++i) {
        m_descCache[i] = CachedDescriptorEntry{};
    }
    for (uint32_t i = 0; i < kTelemetrySlots; ++i) {
        if (m_telemetryUav[i]) { m_telemetryUav[i]->Release(); m_telemetryUav[i] = nullptr; }
        if (m_telemetryRb[i])  { m_telemetryRb[i]->Release();  m_telemetryRb[i]  = nullptr; }
    }
    if (m_srvUavHeap)     { m_srvUavHeap->Release();     m_srvUavHeap     = nullptr; }
    if (m_psoTelemetry)   { m_psoTelemetry->Release();   m_psoTelemetry   = nullptr; }
    if (m_psoSemiPlanar)  { m_psoSemiPlanar->Release();  m_psoSemiPlanar  = nullptr; }
    if (m_psoConvert)     { m_psoConvert->Release();     m_psoConvert     = nullptr; }
    if (m_rootSig)        { m_rootSig->Release();        m_rootSig        = nullptr; }
    if (m_device)         { m_device->Release();         m_device         = nullptr; }
}

} // namespace uecap

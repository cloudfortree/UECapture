#pragma once

#include "simd_pack.h"
#include <d3d12.h>
#include <dxgiformat.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace uecap {

// Runs 100% inside GPU VRAM / L2 Cache (< 0.06 ms at 4K), strictly HLSL Shader Model 5.0 (`cs_5_0`, zero 64-bit ints!):
//  1) `CS_Convert` (decoupled PSO): converts `R16G16B16A16_FLOAT` (scRGB HDR) or `R10G10B10A2` (HDR10 ST.2084 PQ BT.2020)
//     or odd/resized dimensions into mandatory-UAV `R8G8B8A8_UNORM` or 10-bit `R10G10B10A2_UNORM` in linear light!
//  2) `CS_ConvertSemiPlanar` (decoupled PSO): converts & downscales directly into packed `NV12` (12 bpp) or `P010LE` (24 bpp)
//     `RWByteAddressBuffer` BEFORE PCIe readback on AMD / Intel / non-Zero-Copy GPUs (cuts PCIe & pipe load by 2.67x - 21x!).
//  3) `CS_Telemetry64` (decoupled PSO): 4-tap block-averaged 8x8 luma grid into 256-byte readback slots.
class D3D12ComputePrepass {
public:
    static constexpr uint32_t kTelemetrySlots = 12;

    D3D12ComputePrepass() = default;
    ~D3D12ComputePrepass();
    D3D12ComputePrepass(const D3D12ComputePrepass&) = delete;
    D3D12ComputePrepass& operator=(const D3D12ComputePrepass&) = delete;
    void Swap(D3D12ComputePrepass& other) noexcept;

    bool Initialize(ID3D12Device* device, std::string& outErr);
    void Shutdown();
    void Quarantine(std::vector<IUnknown*>& objects);

    bool HasConvertPso() const { return m_psoConvert != nullptr && m_srvUavHeap != nullptr; }
    bool HasSemiPlanarPso() const { return m_psoSemiPlanar != nullptr && m_srvUavHeap != nullptr; }
    bool HasTelemetryPso() const { return m_psoTelemetry != nullptr && m_srvUavHeap != nullptr; }
    bool IsReady() const { return HasConvertPso() || HasTelemetryPso(); }
    const std::string& GetInitDiag() const { return m_initDiag; }

    // Record GPU image conversion/resample from `srcSrvTex` (in NON_PIXEL_SHADER_RESOURCE)
    // into `dstUavTex` (in UNORDERED_ACCESS; `uavFmt` must support typed UAV store e.g. R8G8B8A8_UNORM or R10G10B10A2_UNORM).
    bool RecordImageConvert(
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
        uint32_t                   descriptorRingSlot);

    // Record GPU RGB/HDR -> NV12 (8-bit) or P010LE (10-bit SDR or HDR10 BT.2020 PQ) conversion into `dstUavBuffer` (`RWByteAddressBuffer`).
    bool RecordSemiPlanarConvert(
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
        uint32_t                   descriptorRingSlot);

    // Record 4-tap block-averaged 8x8 GPU Luma Grid sampling from `srcSrvTex` into 256-byte readback slot `telemetrySlot`.
    bool RecordTelemetrySample64(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource*            srcSrvTex,
        DXGI_FORMAT                srcFmt,
        simd::SourceColorKind      srcColorKind,
        uint32_t                   srcW,
        uint32_t                   srcH,
        float                      hdrPaperWhiteNits,
        uint32_t                   telemetrySlot);

    // CPU reads 64 uint32 luma samples ONLY after caller verified fence completion for `telemetrySlot`.
    bool ReadTelemetrySlot(
        uint32_t              telemetrySlot,
        uint8_t               prevGrid[64],
        bool                  hasPrev,
        simd::FrameTelemetry& outTel);

    // Invalidate cached SRV/UAV descriptor entries whenever plugin-owned resources are recreated or retired (`PERF-05`).
    void InvalidateDescriptorCache();

private:
    struct CachedDescriptorEntry {
        ID3D12Resource* resource = nullptr;
        DXGI_FORMAT     format   = DXGI_FORMAT_UNKNOWN;
        UINT            numElems = 0;
        bool            isBuffer = false;
        bool            valid    = false;
    };

    ID3D12Device*              m_device         = nullptr;
    ID3D12RootSignature*       m_rootSig        = nullptr;
    ID3D12PipelineState*       m_psoConvert     = nullptr;
    ID3D12PipelineState*       m_psoSemiPlanar  = nullptr;
    ID3D12PipelineState*       m_psoTelemetry   = nullptr;
    ID3D12DescriptorHeap*      m_srvUavHeap     = nullptr;
    UINT                       m_descStep       = 0;
    ID3D12Resource*            m_telemetryUav[kTelemetrySlots]{};
    ID3D12Resource*            m_telemetryRb[kTelemetrySlots]{};
    CachedDescriptorEntry      m_descCache[kTelemetrySlots * 4]{};
    std::string                m_initDiag;
};

} // namespace uecap

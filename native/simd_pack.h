#pragma once

#include <windows.h>
#include <dxgicommon.h>
#include <dxgiformat.h>
#include <stdint.h>
#include <stddef.h>

namespace uecap::simd {

enum class OutputPixFmt {
    BGR0,      // 32-bit B8G8R8X8 (8-bit universal SDR)
    RGB0,      // 32-bit R8G8B8X8 (8-bit universal SDR)
    X2BGR10LE, // 32-bit R10G10B10A2 little-endian (native 10-bit HEVC/AV1 zero-banding)
    NV12,      // 12-bpp 8-bit 4:2:0 semi-planar (compact BT.709 studio-range YUV)
    P010LE,    // 24-bpp 10-bit 4:2:0 semi-planar (compact BT.709 SDR or BT.2020 PQ HDR10 YUV)
};

enum class SourceColorKind : uint32_t {
    SdrSrgb        = 0, // Standard SDR sRGB / BT.709 gamma
    HdrScRgbLinear = 1, // R16G16B16A16_FLOAT linear scRGB (1.0 == 80 nits, BT.709 primaries, extended range)
    Hdr10PqBt2020  = 2, // R10G10B10A2_UNORM with DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 (ST.2084 PQ, BT.2020)
};

// Unified Color Negotiation Result (`Correctness #3`) shared by D3D12, D3D11, GPU shaders, CPU packer, NVENC & FFmpeg!
struct ColorPipelinePlan {
    SourceColorKind sourceKind        = SourceColorKind::SdrSrgb;
    bool            outputHdr10Pq     = false; // True ONLY when source is HDR10 PQ AND preserveHdr10Pq && allow10Bit
    bool            output10Bit       = false; // True for 10-bit SDR or 10-bit HDR10 PQ
    DXGI_COLOR_SPACE_TYPE outputYuvSpace = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    bool            needsHdrTonemap   = false; // True when scRGB or HDR10->SDR conversion is required
};

struct FrameTelemetry {
    double  lumaMean       = 0.0; // [0..255] perceptual BT.709 luma
    double  lumaStd        = 0.0; // [0..128]
    double  motionMad      = 0.0; // Mean abs diff vs previous sampled grid [0..255]
    bool    isBlackFrame   = false;
    bool    isFrozenFrame  = false;
    bool    valid          = false;
    uint8_t sampleGrid[64]{};
    bool    hasSampleGrid  = false;
};

// Runtime CPU ISA check (CPUID + OSXSAVE + XGETBV YMM state validation).
bool CpuSupportsAvx2F16cFma();

const char*       PixFmtToFfmpegName(OutputPixFmt fmt);
size_t            CalcOutputFrameBytes(OutputPixFmt fmt, uint32_t evenWidth, uint32_t evenHeight);
uint32_t          BytesPerPixel(DXGI_FORMAT srcFmt);
bool              IsSupportedBackBufferFormat(DXGI_FORMAT srcFmt);
SourceColorKind   ClassifySourceColor(DXGI_FORMAT srcFmt, DXGI_COLOR_SPACE_TYPE colorSpace);
ColorPipelinePlan NegotiateColorPlan(
    DXGI_FORMAT           srcFmt,
    DXGI_COLOR_SPACE_TYPE srcColorSpace,
    bool                  allow10BitOutput,
    bool                  preserveHdr10Pq);

// Choose optimal output pixel format for the given DXGI backbuffer format, color space & codec family.
OutputPixFmt ChooseOutputPixFmt(
    DXGI_FORMAT           srcFmt,
    DXGI_COLOR_SPACE_TYPE srcColorSpace,
    bool                  allow10BitOutput,
    bool                  preserveHdr10Pq = false);

// Non-temporal burst copy (`VMOVNTDQA` when AVX2+OSXSAVE enabled, SSE2 fallback otherwise) for USWC staging textures.
void StreamCopyRowsUSWC(
    uint8_t*       dstTight,
    uint32_t       dstRowBytes,
    const uint8_t* srcMapped,
    uint32_t       srcRowPitch,
    uint32_t       rows);

// Accurate scalar sRGB OETF & PQ EOTF/OETF exposed for unit parity with GPU compute shader & AVX2 self-test.
float LinearToSrgbExact(float x);
float PqSt2084ToLinearNits(float pq);
float LinearNitsToPqSt2084(float nits);
bool  VerifyAvx2SrgbMonotonicAndAccurate(float& outMaxAbsErr, float& outMinStep);

// Bounds-checked pack / tonemap / color-convert / linear-light resample into `dstBuf` (`dstCapacityBytes`).
// Supports ANY source format (`BGRA8`, `RGBA8`, `R10G10B10A2`, `FP16`, `NV12`, `P010`) into ANY locked `OutputPixFmt`
// (`BGR0`, `RGB0`, `X2BGR10LE`, `NV12`, `P010LE`), including mid-session resolution or format transitions (`Safety #1`)!
// Returns total packed bytes written, or `0` if bounds/arguments are invalid.
size_t PackAndAnalyzeFrame(
    const uint8_t*        srcPtr,
    size_t                srcByteCapacity,
    uint32_t              srcWidth,
    uint32_t              srcHeight,
    uint32_t              srcRowPitch,
    DXGI_FORMAT           srcFormat,
    DXGI_COLOR_SPACE_TYPE srcColorSpace,
    const ColorPipelinePlan& targetPlan,
    OutputPixFmt          dstFormat,
    uint32_t              targetWidth,       // Must be even; if 0, uses (srcWidth & ~1u)
    uint32_t              targetHeight,      // Must be even; if 0, uses (srcHeight & ~1u)
    float                 hdrPaperWhiteNits, // Default 200.0f (80 nits = 1.0 in scRGB)
    uint8_t*              dstBuf,
    size_t                dstCapacityBytes,
    uint8_t               prevSampleGrid[64],
    bool                  hasPrevSample,
    FrameTelemetry&       outTelemetry);

namespace detail_avx2 {
void StreamCopyRowsUSWC_Avx2(
    uint8_t*       dstTight,
    uint32_t       dstRowBytes,
    const uint8_t* srcMapped,
    uint32_t       srcRowPitch,
    uint32_t       rows);

float EvalLinearToSrgbScalarViaAvx2(float x);

bool ConvertRowFast_Avx2(
    const uint8_t*  srcRow,
    uint32_t        width,
    DXGI_FORMAT     srcFmt,
    SourceColorKind colorKind,
    bool            preserveHdr10Pq,
    OutputPixFmt    dstFmt,
    float           exposureScale,
    uint8_t*        dstRow);
} // namespace detail_avx2

} // namespace uecap::simd

namespace uecap {

// Canonical FPS -> reduced integer rational p/q (shared across Tick, deterministic audio, NVENC/IVF & FFmpeg).
inline void NormalizeFpsToRational(double fps, uint32_t& outNum, uint32_t& outDen) noexcept {
    if (!(fps > 0.0)) {
        outNum = 60u;
        outDen = 1u;
        return;
    }
    struct KnownRate { double approx; uint32_t num; uint32_t den; };
    static constexpr KnownRate kKnown[] = {
        { 23.976023976, 24000u, 1001u },
        { 29.970029970, 30000u, 1001u },
        { 47.952047952, 48000u, 1001u },
        { 59.940059940, 60000u, 1001u },
        { 119.88011988, 120000u, 1001u },
    };
    for (const auto& kr : kKnown) {
        const double diff = (fps >= kr.approx) ? (fps - kr.approx) : (kr.approx - fps);
        if (diff < 0.002) {
            outNum = kr.num;
            outDen = kr.den;
            return;
        }
    }
    const double roundedInt = static_cast<double>(static_cast<uint64_t>(fps + 0.5));
    const double intDiff = (fps >= roundedInt) ? (fps - roundedInt) : (roundedInt - fps);
    if (intDiff < 1e-4 && roundedInt >= 1.0 && roundedInt <= 1000.0) {
        outNum = static_cast<uint32_t>(roundedInt);
        outDen = 1u;
        return;
    }
    const double scaled = fps * 1000.0 + 0.5;
    uint32_t n = (scaled >= 1.0 && scaled <= 4000000000.0) ? static_cast<uint32_t>(scaled) : 60000u;
    uint32_t d = 1000u;
    uint32_t a = n, b = d;
    while (b != 0u) {
        const uint32_t t = a % b;
        a = b;
        b = t;
    }
    const uint32_t g = (a > 0u) ? a : 1u;
    outNum = n / g;
    outDen = d / g;
}

// Single source color space precedence: explicit override > explicit SetColorSpace1 > engine HDR CVar > swapchain default.
inline DXGI_COLOR_SPACE_TYPE ResolveEffectiveSourceColorSpace(
    DXGI_COLOR_SPACE_TYPE overrideCs,
    DXGI_COLOR_SPACE_TYPE engineCs,
    DXGI_COLOR_SPACE_TYPE swapchainCs,
    bool                  swapchainCsExplicit) noexcept
{
    const auto kUnset = static_cast<DXGI_COLOR_SPACE_TYPE>(-1);
    if (overrideCs != kUnset) return overrideCs;
    if (swapchainCsExplicit) return swapchainCs;
    if (engineCs != kUnset) return engineCs;
    return swapchainCs;
}

// Canonical supported channel counts for deterministic explicit_mix (0 = auto default 2ch; others match FallbackChannelMaskForCount).
inline bool IsSupportedExplicitMixChannels(uint16_t ch) noexcept {
    return ch == 0u || ch == 1u || ch == 2u || ch == 4u || ch == 6u || ch == 8u;
}

} // namespace uecap

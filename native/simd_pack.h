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

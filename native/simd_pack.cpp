#include "simd_pack.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <vector>
#include <emmintrin.h>
#include <intrin.h>

namespace uecap::simd {

bool CpuSupportsAvx2F16cFma() {
    static const bool supported = [] {

        int regs[4]{};
        __cpuid(regs, 0);
        if (regs[0] < 7) {
            return false;
        }

        __cpuid(regs, 1);
        const bool hasOsxsave = (regs[2] & (1 << 27)) != 0;
        const bool hasAvx     = (regs[2] & (1 << 28)) != 0;
        const bool hasFma     = (regs[2] & (1 << 12)) != 0;
        const bool hasF16c    = (regs[2] & (1 << 29)) != 0;
        if (!hasOsxsave || !hasAvx || !hasFma || !hasF16c) {
            return false;
        }

        unsigned __int64 xcr0 = _xgetbv(0);
        if ((xcr0 & 0x6ULL) != 0x6ULL) {
            return false;
        }

        int regs7[4]{};
        __cpuidex(regs7, 7, 0);
        const bool hasAvx2 = (regs7[1] & (1 << 5)) != 0;
        return hasAvx2;
    }();
    return supported;
}

const char* PixFmtToFfmpegName(OutputPixFmt fmt) {
    switch (fmt) {
        case OutputPixFmt::BGR0:      return "bgr0";
        case OutputPixFmt::RGB0:      return "rgb0";
        case OutputPixFmt::X2BGR10LE: return "x2bgr10le";
        case OutputPixFmt::NV12:      return "nv12";
        case OutputPixFmt::P010LE:    return "p010le";
    }
    return "bgr0";
}

size_t CalcOutputFrameBytes(OutputPixFmt fmt, uint32_t evenW, uint32_t evenH) {
    const size_t w = static_cast<size_t>(evenW & ~1u);
    const size_t h = static_cast<size_t>(evenH & ~1u);
    if (w == 0 || h == 0 || w > 16384 || h > 16384) return 0;
    const size_t px = w * h;
    switch (fmt) {
        case OutputPixFmt::NV12:   return (px * 3) / 2;
        case OutputPixFmt::P010LE: return px * 3;
        default:                   return px * 4;
    }
}

uint32_t BytesPerPixel(DXGI_FORMAT srcFmt) {
    switch (srcFmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return 4;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return 8;
        default:
            return 0;
    }
}

bool IsSupportedBackBufferFormat(DXGI_FORMAT srcFmt) {
    return BytesPerPixel(srcFmt) != 0;
}

SourceColorKind ClassifySourceColor(DXGI_FORMAT srcFmt, DXGI_COLOR_SPACE_TYPE colorSpace) {
    if (srcFmt == DXGI_FORMAT_R16G16B16A16_FLOAT || srcFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
        return SourceColorKind::HdrScRgbLinear;
    }
    if ((srcFmt == DXGI_FORMAT_R10G10B10A2_UNORM ||
         srcFmt == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
         srcFmt == DXGI_FORMAT_P010) &&
        (colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
         colorSpace == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020 ||
         colorSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020 ||
         colorSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020))
    {
        return SourceColorKind::Hdr10PqBt2020;
    }
    return SourceColorKind::SdrSrgb;
}

ColorPipelinePlan NegotiateColorPlan(
    DXGI_FORMAT           srcFmt,
    DXGI_COLOR_SPACE_TYPE srcColorSpace,
    bool                  allow10BitOutput,
    bool                  preserveHdr10Pq)
{
    ColorPipelinePlan plan{};
    plan.sourceKind = ClassifySourceColor(srcFmt, srcColorSpace);
    const bool srcIs10Or16 = (srcFmt == DXGI_FORMAT_R10G10B10A2_UNORM ||
                              srcFmt == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
                              srcFmt == DXGI_FORMAT_P010 ||
                              srcFmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                              srcFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS);

    if (plan.sourceKind == SourceColorKind::Hdr10PqBt2020) {
        if (allow10BitOutput && preserveHdr10Pq) {
            plan.outputHdr10Pq   = true;
            plan.output10Bit     = true;
            plan.needsHdrTonemap = false;
        } else {
            plan.outputHdr10Pq   = false;
            plan.output10Bit     = allow10BitOutput;
            plan.needsHdrTonemap = true;
        }
    } else if (plan.sourceKind == SourceColorKind::HdrScRgbLinear) {
        plan.outputHdr10Pq   = false;
        plan.output10Bit     = allow10BitOutput;
        plan.needsHdrTonemap = true;
    } else {
        plan.outputHdr10Pq   = false;
        plan.output10Bit     = allow10BitOutput && srcIs10Or16;
        plan.needsHdrTonemap = false;
    }
    plan.outputYuvSpace = plan.outputHdr10Pq ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020 :
                                              DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    return plan;
}

OutputPixFmt ChooseOutputPixFmt(
    DXGI_FORMAT           srcFmt,
    DXGI_COLOR_SPACE_TYPE srcColorSpace,
    bool                  allow10BitOutput,
    bool                  preserveHdr10Pq)
{
    // Default D3D11/CPU staging output uses NV12 (8-bit) or P010LE (10-bit) so EVERY hardware/software encoder
    // (`hevc_nvenc`, `hevc_amf`, `hevc_qsv`, `mf`, `libx264`) receives exact BT.709 / BT.2020 YUV without `bt470bg` CSC drift!
    const ColorPipelinePlan plan = NegotiateColorPlan(srcFmt, srcColorSpace, allow10BitOutput, preserveHdr10Pq);
    return plan.output10Bit ? OutputPixFmt::P010LE : OutputPixFmt::NV12;
}

float LinearToSrgbExact(float x) {
    if (!(x > 0.0f)) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    if (x <= 0.0031308f) return x * 12.92f;
    return std::min(1.0f, 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f);
}

static float LinearToBt709(float linear) {
    const float x = std::clamp(linear, 0.0f, 1.0f);
    return x < 0.018f ? 4.5f * x : 1.099f * std::pow(x, 0.45f) - 0.099f;
}

static float Bt709ToLinear(float signal) {
    return signal < 0.081f ? signal / 4.5f : std::pow((signal + 0.099f) / 1.099f, 1.0f / 0.45f);
}

float PqSt2084ToLinearNits(float pq) {
    pq = std::clamp(pq, 0.0f, 1.0f);
    constexpr float m1 = 0.1593017578125f;
    constexpr float m2 = 78.84375f;
    constexpr float c1 = 0.8359375f;
    constexpr float c2 = 18.8515625f;
    constexpr float c3 = 18.6875f;
    float p   = std::pow(pq, 1.0f / m2);
    float num = std::max(0.0f, p - c1);
    float den = std::max(1e-6f, c2 - c3 * p);
    return 10000.0f * std::pow(num / den, 1.0f / m1);
}

float LinearNitsToPqSt2084(float nits) {
    float L = std::clamp(nits / 10000.0f, 0.0f, 1.0f);
    constexpr float m1 = 0.1593017578125f;
    constexpr float m2 = 78.84375f;
    constexpr float c1 = 0.8359375f;
    constexpr float c2 = 18.8515625f;
    constexpr float c3 = 18.6875f;
    float lm = std::pow(L, m1);
    return std::clamp(std::pow((c1 + c2 * lm) / (1.0f + c3 * lm), m2), 0.0f, 1.0f);
}

bool VerifyAvx2SrgbMonotonicAndAccurate(float& outMaxAbsErr, float& outMinStep) {
    outMaxAbsErr = 0.0f;
    outMinStep   = 0.0f;
    if (!CpuSupportsAvx2F16cFma()) return true;

    constexpr int kSteps = 100000;
    float prev = detail_avx2::EvalLinearToSrgbScalarViaAvx2(0.0f);
    for (int i = 0; i <= kSteps; ++i) {
        float x   = static_cast<float>(i) / static_cast<float>(kSteps);
        float got = detail_avx2::EvalLinearToSrgbScalarViaAvx2(x);
        float ref = LinearToSrgbExact(x);
        float err = std::fabs(got - ref);
        if (err > outMaxAbsErr) outMaxAbsErr = err;
        if (i > 0) {
            float step = got - prev;
            if (step < outMinStep) outMinStep = step;
        }
        prev = got;
    }
    return (outMaxAbsErr < 5e-5f) && (outMinStep >= -1e-7f);
}

void StreamCopyRowsUSWC(
    uint8_t*       dstTight,
    uint32_t       dstRowBytes,
    const uint8_t* srcMapped,
    uint32_t       srcRowPitch,
    uint32_t       rows)
{
    if (CpuSupportsAvx2F16cFma()) {
        detail_avx2::StreamCopyRowsUSWC_Avx2(dstTight, dstRowBytes, srcMapped, srcRowPitch, rows);
        return;
    }

    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t* s = srcMapped + static_cast<size_t>(y) * srcRowPitch;
        uint8_t*       d = dstTight  + static_cast<size_t>(y) * dstRowBytes;
        size_t i = 0;
        for (; i + 64 <= dstRowBytes; i += 64) {
            __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + i + 0));
            __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + i + 16));
            __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + i + 32));
            __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + i + 48));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d + i + 0),  v0);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d + i + 16), v1);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d + i + 32), v2);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d + i + 48), v3);
        }
        if (i < dstRowBytes) {
            std::memcpy(d + i, s + i, dstRowBytes - i);
        }
    }
    _mm_sfence();
}

namespace {

inline float HalfToFloatSoft(uint16_t h) {
    uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t exp  = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 1;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x03FFu;
            bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(float));
    return out;
}

inline float SrgbToLinearFast(float s) {
    s = std::clamp(s, 0.0f, 1.0f);
    return (s <= 0.04045f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
}

inline float AcesTonemapLinear(float x) {
    x = std::max(0.0f, x);
    float num = x * (2.51f * x + 0.03f);
    float den = x * (2.43f * x + 0.59f) + 0.14f;
    return std::clamp(num / den, 0.0f, 1.0f);
}

// Decodes one pixel into target normalized [0..1] color space:
//   - If `outputHdr10Pq == true`: returns BT.2020 ST.2084 PQ [0..1]
//   - Otherwise: returns BT.709 IEC 61966-2-1 sRGB [0..1]
inline void DecodePixelToTargetTransfer(
    const uint8_t*  pxPtr,
    DXGI_FORMAT     srcFmt,
    SourceColorKind colorKind,
    bool            outputHdr10Pq,
    float           exposureScale,
    float           paperWhiteNits,
    float&          outR,
    float&          outG,
    float&          outB)
{
    switch (srcFmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            outB = pxPtr[0] * (1.0f / 255.0f);
            outG = pxPtr[1] * (1.0f / 255.0f);
            outR = pxPtr[2] * (1.0f / 255.0f);
            break;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            outR = pxPtr[0] * (1.0f / 255.0f);
            outG = pxPtr[1] * (1.0f / 255.0f);
            outB = pxPtr[2] * (1.0f / 255.0f);
            break;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: {
            uint32_t v = 0;
            std::memcpy(&v, pxPtr, 4);
            float r = (v & 0x3FFu) * (1.0f / 1023.0f);
            float g = ((v >> 10) & 0x3FFu) * (1.0f / 1023.0f);
            float b = ((v >> 20) & 0x3FFu) * (1.0f / 1023.0f);
            if (colorKind == SourceColorKind::Hdr10PqBt2020) {
                if (outputHdr10Pq) {
                    outR = r; outG = g; outB = b;
                    return;
                }
                float rn = PqSt2084ToLinearNits(r) / std::max(20.0f, paperWhiteNits);
                float gn = PqSt2084ToLinearNits(g) / std::max(20.0f, paperWhiteNits);
                float bn = PqSt2084ToLinearNits(b) / std::max(20.0f, paperWhiteNits);
                float r709 = std::max(0.0f,  1.660491f * rn - 0.587641f * gn - 0.072850f * bn);
                float g709 = std::max(0.0f, -0.124550f * rn + 1.132900f * gn - 0.008349f * bn);
                float b709 = std::max(0.0f, -0.018151f * rn - 0.100579f * gn + 1.118730f * bn);
                outR = LinearToBt709(AcesTonemapLinear(r709));
                outG = LinearToBt709(AcesTonemapLinear(g709));
                outB = LinearToBt709(AcesTonemapLinear(b709));
                return;
            }
            outR = r; outG = g; outB = b;
            break;
        }
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: {
            uint16_t h[4]{};
            std::memcpy(h, pxPtr, 8);
            if (outputHdr10Pq) {
                const float r = HalfToFloatSoft(h[0]) * 80.f, g = HalfToFloatSoft(h[1]) * 80.f, b = HalfToFloatSoft(h[2]) * 80.f;
                outR = LinearNitsToPqSt2084(.627404f*r + .329283f*g + .043313f*b);
                outG = LinearNitsToPqSt2084(.069097f*r + .919540f*g + .011362f*b);
                outB = LinearNitsToPqSt2084(.016391f*r + .088013f*g + .895595f*b);
                return;
            }
            float r = HalfToFloatSoft(h[0]) * exposureScale;
            float g = HalfToFloatSoft(h[1]) * exposureScale;
            float b = HalfToFloatSoft(h[2]) * exposureScale;
            outR = LinearToBt709(AcesTonemapLinear(r));
            outG = LinearToBt709(AcesTonemapLinear(g));
            outB = LinearToBt709(AcesTonemapLinear(b));
            break;
        }
        default:
            outR = outG = outB = 0.0f;
            return;
    }

    if (outputHdr10Pq && colorKind != SourceColorKind::Hdr10PqBt2020) {
        // If session locked HDR10 PQ and source temporarily switched to SDR/scRGB, map BT.709 linear -> BT.2020 PQ!
        float rl = SrgbToLinearFast(outR) * std::max(20.0f, paperWhiteNits);
        float gl = SrgbToLinearFast(outG) * std::max(20.0f, paperWhiteNits);
        float bl = SrgbToLinearFast(outB) * std::max(20.0f, paperWhiteNits);
        float r2020 = std::max(0.0f, 0.627404f * rl + 0.329283f * gl + 0.043313f * bl);
        float g2020 = std::max(0.0f, 0.069097f * rl + 0.919540f * gl + 0.011362f * bl);
        float b2020 = std::max(0.0f, 0.016391f * rl + 0.088013f * gl + 0.895595f * bl);
        outR = LinearNitsToPqSt2084(r2020);
        outG = LinearNitsToPqSt2084(g2020);
        outB = LinearNitsToPqSt2084(b2020);
    }
}

// Linear-light bilinear sampler over any RGB/HDR source (`Correctness #3`)
inline void SampleBilinearTargetTransfer(
    const uint8_t*  srcPtr,
    uint32_t        srcW,
    uint32_t        srcH,
    uint32_t        srcRowPitch,
    uint32_t        srcBpp,
    DXGI_FORMAT     srcFmt,
    SourceColorKind colorKind,
    bool            outputHdr10Pq,
    float           exposureScale,
    float           paperWhiteNits,
    float           uNorm,
    float           vNorm,
    float&          outR,
    float&          outG,
    float&          outB)
{
    float fx = std::clamp(uNorm * static_cast<float>(srcW) - 0.5f, 0.0f, static_cast<float>(srcW - 1));
    float fy = std::clamp(vNorm * static_cast<float>(srcH) - 0.5f, 0.0f, static_cast<float>(srcH - 1));
    uint32_t x0 = static_cast<uint32_t>(fx);
    uint32_t y0 = static_cast<uint32_t>(fy);
    uint32_t x1 = std::min(x0 + 1u, srcW - 1u);
    uint32_t y1 = std::min(y0 + 1u, srcH - 1u);
    float wx = fx - static_cast<float>(x0);
    float wy = fy - static_cast<float>(y0);

    float c[4][3]{};
    const uint8_t* p00 = srcPtr + static_cast<size_t>(y0) * srcRowPitch + static_cast<size_t>(x0) * srcBpp;
    const uint8_t* p10 = srcPtr + static_cast<size_t>(y0) * srcRowPitch + static_cast<size_t>(x1) * srcBpp;
    const uint8_t* p01 = srcPtr + static_cast<size_t>(y1) * srcRowPitch + static_cast<size_t>(x0) * srcBpp;
    const uint8_t* p11 = srcPtr + static_cast<size_t>(y1) * srcRowPitch + static_cast<size_t>(x1) * srcBpp;
    DecodePixelToTargetTransfer(p00, srcFmt, colorKind, outputHdr10Pq, exposureScale, paperWhiteNits, c[0][0], c[0][1], c[0][2]);
    DecodePixelToTargetTransfer(p10, srcFmt, colorKind, outputHdr10Pq, exposureScale, paperWhiteNits, c[1][0], c[1][1], c[1][2]);
    DecodePixelToTargetTransfer(p01, srcFmt, colorKind, outputHdr10Pq, exposureScale, paperWhiteNits, c[2][0], c[2][1], c[2][2]);
    DecodePixelToTargetTransfer(p11, srcFmt, colorKind, outputHdr10Pq, exposureScale, paperWhiteNits, c[3][0], c[3][1], c[3][2]);

    const float w00 = (1.0f - wx) * (1.0f - wy);
    const float w10 = wx * (1.0f - wy);
    const float w01 = (1.0f - wx) * wy;
    const float w11 = wx * wy;

    if (outputHdr10Pq) {
        // Interpolate HDR10 in linear nits then re-encode PQ
        auto interpPq = [&](int ch) {
            float l = w00 * PqSt2084ToLinearNits(c[0][ch]) + w10 * PqSt2084ToLinearNits(c[1][ch]) +
                      w01 * PqSt2084ToLinearNits(c[2][ch]) + w11 * PqSt2084ToLinearNits(c[3][ch]);
            return LinearNitsToPqSt2084(l);
        };
        outR = interpPq(0); outG = interpPq(1); outB = interpPq(2);
    } else {
        // Interpolate SDR in linear light then re-encode exact sRGB
        const auto decode = colorKind == SourceColorKind::SdrSrgb ? SrgbToLinearFast : Bt709ToLinear;
        auto interpSrgb = [&](int ch) {
            float l = w00 * decode(c[0][ch]) + w10 * decode(c[1][ch]) +
                      w01 * decode(c[2][ch]) + w11 * decode(c[3][ch]);
            return colorKind == SourceColorKind::SdrSrgb ? LinearToSrgbExact(l) : LinearToBt709(l);
        };
        outR = interpSrgb(0); outG = interpSrgb(1); outB = interpSrgb(2);
    }
}

inline uint32_t PackNormalizedRgb32(float r, float g, float b, OutputPixFmt dstFmt) {
    r = std::clamp(r, 0.0f, 1.0f);
    g = std::clamp(g, 0.0f, 1.0f);
    b = std::clamp(b, 0.0f, 1.0f);
    if (dstFmt == OutputPixFmt::BGR0) {
        uint32_t ri = static_cast<uint32_t>(r * 255.0f + 0.5f);
        uint32_t gi = static_cast<uint32_t>(g * 255.0f + 0.5f);
        uint32_t bi = static_cast<uint32_t>(b * 255.0f + 0.5f);
        return bi | (gi << 8) | (ri << 16) | 0xFF000000u;
    }
    if (dstFmt == OutputPixFmt::RGB0) {
        uint32_t ri = static_cast<uint32_t>(r * 255.0f + 0.5f);
        uint32_t gi = static_cast<uint32_t>(g * 255.0f + 0.5f);
        uint32_t bi = static_cast<uint32_t>(b * 255.0f + 0.5f);
        return ri | (gi << 8) | (bi << 16) | 0xFF000000u;
    }
    uint32_t r10 = static_cast<uint32_t>(r * 1023.0f + 0.5f) & 0x3FFu;
    uint32_t g10 = static_cast<uint32_t>(g * 1023.0f + 0.5f) & 0x3FFu;
    uint32_t b10 = static_cast<uint32_t>(b * 1023.0f + 0.5f) & 0x3FFu;
    return r10 | (g10 << 10) | (b10 << 20) | 0xC0000000u;
}

inline void ConvertRgb01ToStudioYuv(float r, float g, float b, bool bt2020Matrix, float& outY, float& outU, float& outV) {
    float yNorm = bt2020Matrix
        ? (0.2627f * r + 0.6780f * g + 0.0593f * b)
        : (0.2126f * r + 0.7152f * g + 0.0722f * b);
    float cbNorm = bt2020Matrix
        ? ((b - yNorm) / 1.8814f)
        : (-0.114572f * r - 0.385428f * g + 0.500000f * b);
    float crNorm = bt2020Matrix
        ? ((r - yNorm) / 1.4746f)
        : ( 0.500000f * r - 0.454153f * g - 0.045847f * b);
    outY = std::clamp(yNorm, 0.0f, 1.0f);
    outU = std::clamp(cbNorm + 0.5f, 0.0f, 1.0f);
    outV = std::clamp(crNorm + 0.5f, 0.0f, 1.0f);
}

void AnalyzeSemiPlanarTelemetry(
    const uint8_t*  dstBuf,
    uint32_t        outW,
    uint32_t        outH,
    bool            is10Bit,
    bool            isHdr10Pq,
    float           paperWhiteNits,
    uint8_t         prevSampleGrid[64],
    bool            hasPrevSample,
    FrameTelemetry& outTelemetry)
{
    double sum = 0.0, sumSq = 0.0, diffSum = 0.0;
    for (int gy = 0; gy < 8; ++gy) {
        uint32_t y0  = (static_cast<uint32_t>(gy) * outH) / 8u;
        uint32_t y1  = (static_cast<uint32_t>(gy + 1) * outH) / 8u;
        uint32_t pyA = std::min(outH - 1, y0 + (y1 - y0) / 4u);
        uint32_t pyB = std::min(outH - 1, y0 + ((y1 - y0) * 3u) / 4u);
        for (int gx = 0; gx < 8; ++gx) {
            uint32_t x0  = (static_cast<uint32_t>(gx) * outW) / 8u;
            uint32_t x1  = (static_cast<uint32_t>(gx + 1) * outW) / 8u;
            uint32_t pxA = std::min(outW - 1, x0 + (x1 - x0) / 4u);
            uint32_t pxB = std::min(outW - 1, x0 + ((x1 - x0) * 3u) / 4u);
            auto sampleY = [&](uint32_t px, uint32_t py) -> uint32_t {
                if (!is10Bit) {
                    uint8_t yv = dstBuf[static_cast<size_t>(py) * outW + px];
                    int full = ((static_cast<int>(yv) - 16) * 255) / 219;
                    return static_cast<uint32_t>(std::clamp(full, 0, 255));
                }
                const uint16_t* y16 = reinterpret_cast<const uint16_t*>(dstBuf);
                uint32_t v10 = y16[static_cast<size_t>(py) * outW + px] >> 6;
                float norm = std::clamp((static_cast<float>(v10) - 64.0f) / 876.0f, 0.0f, 1.0f);
                if (isHdr10Pq) {
                    // Convert PQ luma to perceptual SDR-equivalent luma for consistent motion/black thresholds!
                    float nits = PqSt2084ToLinearNits(norm) / std::max(20.0f, paperWhiteNits);
                    norm = LinearToSrgbExact(AcesTonemapLinear(nits));
                }
                return static_cast<uint32_t>(std::clamp(static_cast<int>(norm * 255.0f + 0.5f), 0, 255));
            };
            uint8_t luma = static_cast<uint8_t>((sampleY(pxA, pyA) + sampleY(pxB, pyA) + sampleY(pxA, pyB) + sampleY(pxB, pyB) + 2u) >> 2);
            int idx = gy * 8 + gx;
            sum += luma;
            sumSq += static_cast<double>(luma) * luma;
            if (hasPrevSample) diffSum += std::abs(static_cast<int>(luma) - static_cast<int>(prevSampleGrid[idx]));
            prevSampleGrid[idx] = luma;
        }
    }
    const double mean = sum / 64.0;
    const double var  = std::max(0.0, (sumSq / 64.0) - (mean * mean));
    outTelemetry.lumaMean      = mean;
    outTelemetry.lumaStd       = std::sqrt(var);
    outTelemetry.motionMad     = hasPrevSample ? (diffSum / 64.0) : 0.0;
    outTelemetry.isBlackFrame  = (mean < 3.0 && outTelemetry.lumaStd < 2.0);
    outTelemetry.isFrozenFrame = hasPrevSample && (outTelemetry.motionMad < 0.15);
    outTelemetry.valid         = true;
}

void ConvertRowToRgb32(
    const uint8_t*  srcRow,
    uint32_t        width,
    DXGI_FORMAT     srcFmt,
    SourceColorKind colorKind,
    bool            outputHdr10Pq,
    OutputPixFmt    dstFmt,
    float           exposureScale,
    float           paperWhiteNits,
    uint8_t*        dstRow)
{
    const bool srcIsBgra8 = (srcFmt == DXGI_FORMAT_B8G8R8A8_UNORM ||
                             srcFmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                             srcFmt == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                             srcFmt == DXGI_FORMAT_B8G8R8X8_UNORM ||
                             srcFmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB);
    const bool srcIsRgba8 = (srcFmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
                             srcFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                             srcFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS);
    const bool srcIsR10   = (srcFmt == DXGI_FORMAT_R10G10B10A2_UNORM ||
                             srcFmt == DXGI_FORMAT_R10G10B10A2_TYPELESS);

    if (!outputHdr10Pq &&
        ((srcIsBgra8 && dstFmt == OutputPixFmt::BGR0) ||
         (srcIsRgba8 && dstFmt == OutputPixFmt::RGB0) ||
         (srcIsR10   && dstFmt == OutputPixFmt::X2BGR10LE && colorKind == SourceColorKind::SdrSrgb)))
    {
        std::memcpy(dstRow, srcRow, static_cast<size_t>(width) * 4);
        return;
    }
    if (outputHdr10Pq && srcIsR10 && dstFmt == OutputPixFmt::X2BGR10LE && colorKind == SourceColorKind::Hdr10PqBt2020) {
        std::memcpy(dstRow, srcRow, static_cast<size_t>(width) * 4);
        return;
    }

    if (!outputHdr10Pq && colorKind == SourceColorKind::SdrSrgb && CpuSupportsAvx2F16cFma()) {
        if (detail_avx2::ConvertRowFast_Avx2(srcRow, width, srcFmt, colorKind, outputHdr10Pq, dstFmt, exposureScale, dstRow)) {
            return;
        }
    }

    const uint32_t bpp = BytesPerPixel(srcFmt);
    uint32_t* dp32 = reinterpret_cast<uint32_t*>(dstRow);
    for (uint32_t x = 0; x < width; ++x) {
        float r = 0.0f, g = 0.0f, b = 0.0f;
        DecodePixelToTargetTransfer(srcRow + static_cast<size_t>(x) * bpp, srcFmt, colorKind, outputHdr10Pq, exposureScale, paperWhiteNits, r, g, b);
        dp32[x] = PackNormalizedRgb32(r, g, b, dstFmt);
    }
}

inline uint8_t ExtractLuma8(uint32_t packedPx, OutputPixFmt fmt, bool isHdr10Pq, float paperWhiteNits) {
    float r = 0.0f, g = 0.0f, b = 0.0f;
    if (fmt == OutputPixFmt::BGR0) {
        b = (packedPx & 0xFFu) * (1.0f / 255.0f);
        g = ((packedPx >> 8) & 0xFFu) * (1.0f / 255.0f);
        r = ((packedPx >> 16) & 0xFFu) * (1.0f / 255.0f);
    } else if (fmt == OutputPixFmt::RGB0) {
        r = (packedPx & 0xFFu) * (1.0f / 255.0f);
        g = ((packedPx >> 8) & 0xFFu) * (1.0f / 255.0f);
        b = ((packedPx >> 16) & 0xFFu) * (1.0f / 255.0f);
    } else {
        r = (packedPx & 0x3FFu) * (1.0f / 1023.0f);
        g = ((packedPx >> 10) & 0x3FFu) * (1.0f / 1023.0f);
        b = ((packedPx >> 20) & 0x3FFu) * (1.0f / 1023.0f);
        if (isHdr10Pq) {
            float rn = PqSt2084ToLinearNits(r) / std::max(20.0f, paperWhiteNits);
            float gn = PqSt2084ToLinearNits(g) / std::max(20.0f, paperWhiteNits);
            float bn = PqSt2084ToLinearNits(b) / std::max(20.0f, paperWhiteNits);
            float yn = std::max(0.0f, 0.2627f * rn + 0.6780f * gn + 0.0593f * bn);
            return static_cast<uint8_t>(std::clamp(static_cast<int>(LinearToSrgbExact(AcesTonemapLinear(yn)) * 255.0f + 0.5f), 0, 255));
        }
    }
    return static_cast<uint8_t>(std::clamp(static_cast<int>((0.2126f * r + 0.7152f * g + 0.0722f * b) * 255.0f + 0.5f), 0, 255));
}

} // namespace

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
    uint32_t              targetWidth,
    uint32_t              targetHeight,
    float                 hdrPaperWhiteNits,
    uint8_t*              dstBuf,
    size_t                dstCapacityBytes,
    uint8_t               prevSampleGrid[64],
    bool                  hasPrevSample,
    FrameTelemetry&       outTelemetry)
{
    outTelemetry = FrameTelemetry{};
    const uint32_t evenSrcW = srcWidth & ~1u;
    const uint32_t evenSrcH = srcHeight & ~1u;
    const uint32_t outW     = (targetWidth  > 0) ? (targetWidth  & ~1u) : evenSrcW;
    const uint32_t outH     = (targetHeight > 0) ? (targetHeight & ~1u) : evenSrcH;
    if (!srcPtr || !dstBuf || outW < 2 || outH < 2 || evenSrcW < 2 || evenSrcH < 2) return 0;

    // HARD DESTINATION BOUNDS CHECK (`Safety #1` — zero out-of-bounds write possible under ANY format/resize combination!)
    const size_t reqDstBytes = CalcOutputFrameBytes(dstFormat, outW, outH);
    if (reqDstBytes == 0 || dstCapacityBytes < reqDstBytes) {
        return 0;
    }

    const float whiteNits     = (hdrPaperWhiteNits > 20.0f) ? hdrPaperWhiteNits : 200.0f;
    const float exposureScale = 80.0f / whiteNits;
    ColorPipelinePlan plan = targetPlan;
    plan.sourceKind = ClassifySourceColor(srcFormat, srcColorSpace);

    // =========================================================================
    // CASE 1: Source is GPU-preconverted Semi-Planar (`DXGI_FORMAT_NV12` / `DXGI_FORMAT_P010`)
    // =========================================================================
    if (srcFormat == DXGI_FORMAT_NV12 || srcFormat == DXGI_FORMAT_P010) {
        const bool srcIs10 = (srcFormat == DXGI_FORMAT_P010);
        const size_t reqSrcBytes = CalcOutputFrameBytes(srcIs10 ? OutputPixFmt::P010LE : OutputPixFmt::NV12, evenSrcW, evenSrcH);
        if (reqSrcBytes == 0 || (srcByteCapacity > 0 && srcByteCapacity < reqSrcBytes)) {
            return 0;
        }

        // Reconstruct nonlinear source RGB before the gamut and transfer conversion.
        const bool srcPq = plan.sourceKind == SourceColorKind::Hdr10PqBt2020;
        if (srcPq != plan.outputHdr10Pq || (dstFormat != OutputPixFmt::NV12 && dstFormat != OutputPixFmt::P010LE)) {
            const size_t pixels = size_t(evenSrcW) * evenSrcH;
            const auto* words = reinterpret_cast<const uint16_t*>(srcPtr);
            auto code = [&](size_t i) -> float { return srcIs10 ? float(words[i] >> 6) * 0.25f : float(srcPtr[i]); };
            std::vector<uint32_t> rgb;
            try {
                rgb.resize(pixels);
            } catch (const std::bad_alloc&) {
                return 0;
            }
            for (uint32_t y = 0; y < evenSrcH; ++y) {
                for (uint32_t x = 0; x < evenSrcW; ++x) {
                    const size_t i = size_t(y) * evenSrcW + x;
                    const size_t uv = pixels + size_t(y / 2) * evenSrcW + (x & ~1u);
                    const float luma = (code(i) - 16.f) / 219.f;
                    const float cb = (code(uv) - 128.f) / 224.f;
                    const float cr = (code(uv + 1) - 128.f) / 224.f;
                    const float kr = srcPq ? .2627f : .2126f, kb = srcPq ? .0593f : .0722f;
                    const float r = luma + 2.f * (1.f - kr) * cr;
                    const float b = luma + 2.f * (1.f - kb) * cb;
                    const float g = (luma - kr * r - kb * b) / (1.f - kr - kb);
                    rgb[i] = PackNormalizedRgb32(r, g, b, OutputPixFmt::X2BGR10LE);
                }
            }
            return PackAndAnalyzeFrame(reinterpret_cast<const uint8_t*>(rgb.data()), pixels * 4,
                evenSrcW, evenSrcH, evenSrcW * 4, DXGI_FORMAT_R10G10B10A2_UNORM,
                srcPq ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
                targetPlan, dstFormat, outW, outH, whiteNits, dstBuf, dstCapacityBytes,
                prevSampleGrid, hasPrevSample, outTelemetry);
        }

        // Exact layout & dimension match -> bounds-checked memcpy
        if (((!srcIs10 && dstFormat == OutputPixFmt::NV12) || (srcIs10 && dstFormat == OutputPixFmt::P010LE)) &&
            evenSrcW == outW && evenSrcH == outH)
        {
            std::memcpy(dstBuf, srcPtr, reqDstBytes);
            AnalyzeSemiPlanarTelemetry(dstBuf, outW, outH, srcIs10, plan.outputHdr10Pq, whiteNits, prevSampleGrid, hasPrevSample, outTelemetry);
            return reqDstBytes;
        }

        // Resample / bit-depth adapt semi-planar source into `dstFormat` (`NV12` or `P010LE`) if dimensions changed!
        if (dstFormat == OutputPixFmt::NV12 || dstFormat == OutputPixFmt::P010LE) {
            const bool out10 = (dstFormat == OutputPixFmt::P010LE);
            // Use ITU-R BT.709/BT.2020 bit-depth scaling (10-bit = 8-bit * 4) so limited-range
            // endpoints map cleanly (64<->16, 512<->128, 940<->235, 960<->240).
            auto readSrcY = [&](uint32_t x, uint32_t y) -> float {
                if (!srcIs10) return static_cast<float>(srcPtr[static_cast<size_t>(y) * evenSrcW + x]);
                const uint16_t* p16 = reinterpret_cast<const uint16_t*>(srcPtr);
                return static_cast<float>(p16[static_cast<size_t>(y) * evenSrcW + x] >> 6) * 0.25f;
            };
            auto readSrcUV = [&](uint32_t cx, uint32_t cy, float& u, float& v) {
                const uint32_t uvW = evenSrcW / 2u;
                if (!srcIs10) {
                    const uint8_t* uvBase = srcPtr + static_cast<size_t>(evenSrcW) * evenSrcH;
                    size_t idx = (static_cast<size_t>(cy) * uvW + cx) * 2u;
                    u = static_cast<float>(uvBase[idx + 0]);
                    v = static_cast<float>(uvBase[idx + 1]);
                } else {
                    const uint16_t* uvBase = reinterpret_cast<const uint16_t*>(srcPtr) + static_cast<size_t>(evenSrcW) * evenSrcH;
                    size_t idx = (static_cast<size_t>(cy) * uvW + cx) * 2u;
                    u = static_cast<float>(uvBase[idx + 0] >> 6) * 0.25f;
                    v = static_cast<float>(uvBase[idx + 1] >> 6) * 0.25f;
                }
            };

            for (uint32_t dy = 0; dy < outH; ++dy) {
                float fy = std::clamp(((dy + 0.5f) / outH) * evenSrcH - 0.5f, 0.0f, static_cast<float>(evenSrcH - 1));
                uint32_t y0 = static_cast<uint32_t>(fy), y1 = std::min(y0 + 1u, evenSrcH - 1u);
                float wy = fy - y0;
                for (uint32_t dx = 0; dx < outW; ++dx) {
                    float fx = std::clamp(((dx + 0.5f) / outW) * evenSrcW - 0.5f, 0.0f, static_cast<float>(evenSrcW - 1));
                    uint32_t x0 = static_cast<uint32_t>(fx), x1 = std::min(x0 + 1u, evenSrcW - 1u);
                    float wx = fx - x0;
                    float yv = (1 - wx) * (1 - wy) * readSrcY(x0, y0) + wx * (1 - wy) * readSrcY(x1, y0) +
                               (1 - wx) * wy       * readSrcY(x0, y1) + wx * wy       * readSrcY(x1, y1);
                    if (!out10) {
                        dstBuf[static_cast<size_t>(dy) * outW + dx] = static_cast<uint8_t>(std::clamp(yv + 0.5f, 0.0f, 255.0f));
                    } else {
                        reinterpret_cast<uint16_t*>(dstBuf)[static_cast<size_t>(dy) * outW + dx] =
                            static_cast<uint16_t>(static_cast<uint32_t>(std::clamp(yv * 4.0f + 0.5f, 0.0f, 1023.0f)) << 6);
                    }
                }
            }
            const uint32_t outUvW = outW / 2u, outUvH = outH / 2u;
            const uint32_t srcUvW = evenSrcW / 2u, srcUvH = evenSrcH / 2u;
            for (uint32_t cy = 0; cy < outUvH; ++cy) {
                uint32_t sy = std::min(srcUvH - 1u, (cy * srcUvH) / outUvH);
                for (uint32_t cx = 0; cx < outUvW; ++cx) {
                    uint32_t sx = std::min(srcUvW - 1u, (cx * srcUvW) / outUvW);
                    float u = 128.0f, v = 128.0f;
                    readSrcUV(sx, sy, u, v);
                    if (!out10) {
                        uint8_t* uvDst = dstBuf + static_cast<size_t>(outW) * outH + (static_cast<size_t>(cy) * outUvW + cx) * 2u;
                        uvDst[0] = static_cast<uint8_t>(std::clamp(u + 0.5f, 0.0f, 255.0f));
                        uvDst[1] = static_cast<uint8_t>(std::clamp(v + 0.5f, 0.0f, 255.0f));
                    } else {
                        uint16_t* uvDst = reinterpret_cast<uint16_t*>(dstBuf) + static_cast<size_t>(outW) * outH + (static_cast<size_t>(cy) * outUvW + cx) * 2u;
                        uvDst[0] = static_cast<uint16_t>(static_cast<uint32_t>(std::clamp(u * 4.0f + 0.5f, 0.0f, 1023.0f)) << 6);
                        uvDst[1] = static_cast<uint16_t>(static_cast<uint32_t>(std::clamp(v * 4.0f + 0.5f, 0.0f, 1023.0f)) << 6);
                    }
                }
            }
            AnalyzeSemiPlanarTelemetry(dstBuf, outW, outH, out10, plan.outputHdr10Pq, whiteNits, prevSampleGrid, hasPrevSample, outTelemetry);
            return reqDstBytes;
        }
        return 0;
    }

    // Validate RGB/FP16 source pitch & capacity (`Safety #1`)
    const uint32_t srcBpp = BytesPerPixel(srcFormat);
    if (srcBpp == 0 || srcRowPitch < evenSrcW * srcBpp) return 0;
    const size_t minSrcBytes = static_cast<size_t>(evenSrcH - 1u) * srcRowPitch + static_cast<size_t>(evenSrcW) * srcBpp;
    if (srcByteCapacity > 0 && srcByteCapacity < minSrcBytes) return 0;

    // =========================================================================
    // CASE 2: RGB / HDR Source -> Semi-Planar `NV12` / `P010LE` Output (`Safety #1` + `Correctness #3`)
    // =========================================================================
    if (dstFormat == OutputPixFmt::NV12 || dstFormat == OutputPixFmt::P010LE) {
        const bool out10    = (dstFormat == OutputPixFmt::P010LE);
        const bool sameSize = (evenSrcW == outW && evenSrcH == outH);
        const uint32_t uvW  = outW / 2u;
        const uint32_t uvH  = outH / 2u;

        // Fast exact-dimension SDR BGRA8 -> NV12 path (used by D3D11 Staging!)
        const bool fastBgraSdrNv12 = !out10 && sameSize && !plan.outputHdr10Pq &&
            (srcFormat == DXGI_FORMAT_B8G8R8A8_UNORM || srcFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
             srcFormat == DXGI_FORMAT_B8G8R8A8_TYPELESS || srcFormat == DXGI_FORMAT_B8G8R8X8_UNORM);

        uint8_t*  yPlane8   = dstBuf;
        uint8_t*  uvPlane8  = dstBuf + static_cast<size_t>(outW) * outH;
        uint16_t* yPlane16  = reinterpret_cast<uint16_t*>(dstBuf);
        uint16_t* uvPlane16 = reinterpret_cast<uint16_t*>(dstBuf) + static_cast<size_t>(outW) * outH;

        if (fastBgraSdrNv12) {
            // Exact ITU-R BT.709 studio-range fixed-point coefficients:
            //   Y  = (( 47*R + 157*G + 16*B + 128) >> 8) + 16
            //   Cb = ((-26*R -  86*G + 112*B + 128) >> 8) + 128
            //   Cr = ((112*R - 102*G -  10*B + 128) >> 8) + 128
            for (uint32_t cy = 0; cy < uvH; ++cy) {
                const uint8_t* s0 = srcPtr + static_cast<size_t>(cy * 2u + 0u) * srcRowPitch;
                const uint8_t* s1 = srcPtr + static_cast<size_t>(cy * 2u + 1u) * srcRowPitch;
                uint8_t* yDst0    = yPlane8 + static_cast<size_t>(cy * 2u + 0u) * outW;
                uint8_t* yDst1    = yPlane8 + static_cast<size_t>(cy * 2u + 1u) * outW;
                uint8_t* uvDst    = uvPlane8 + static_cast<size_t>(cy) * outW;
                for (uint32_t cx = 0; cx < uvW; ++cx) {
                    const uint32_t x0 = cx * 2u;
                    int b00 = s0[x0 * 4 + 0], g00 = s0[x0 * 4 + 1], r00 = s0[x0 * 4 + 2];
                    int b10 = s0[x0 * 4 + 4], g10 = s0[x0 * 4 + 5], r10 = s0[x0 * 4 + 6];
                    int b01 = s1[x0 * 4 + 0], g01 = s1[x0 * 4 + 1], r01 = s1[x0 * 4 + 2];
                    int b11 = s1[x0 * 4 + 4], g11 = s1[x0 * 4 + 5], r11 = s1[x0 * 4 + 6];

                    yDst0[x0 + 0] = static_cast<uint8_t>(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16);
                    yDst0[x0 + 1] = static_cast<uint8_t>(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16);
                    yDst1[x0 + 0] = static_cast<uint8_t>(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16);
                    yDst1[x0 + 1] = static_cast<uint8_t>(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16);

                    int rAvg = (r00 + r10 + r01 + r11 + 2) >> 2;
                    int gAvg = (g00 + g10 + g01 + g11 + 2) >> 2;
                    int bAvg = (b00 + b10 + b01 + b11 + 2) >> 2;
                    uvDst[x0 + 0] = static_cast<uint8_t>(std::clamp(((-26 * rAvg - 86 * gAvg + 112 * bAvg + 128) >> 8) + 128, 16, 240));
                    uvDst[x0 + 1] = static_cast<uint8_t>(std::clamp(((112 * rAvg - 102 * gAvg - 10 * bAvg + 128) >> 8) + 128, 16, 240));
                }
            }
        } else {
            for (uint32_t cy = 0; cy < uvH; ++cy) {
                for (uint32_t cx = 0; cx < uvW; ++cx) {
                    float uSum = 0.0f, vSum = 0.0f;
                    for (uint32_t oy = 0; oy < 2u; ++oy) {
                        uint32_t dy = cy * 2u + oy;
                        for (uint32_t ox = 0; ox < 2u; ++ox) {
                            uint32_t dx = cx * 2u + ox;
                            float r = 0.0f, g = 0.0f, b = 0.0f;
                            if (sameSize) {
                                DecodePixelToTargetTransfer(
                                    srcPtr + static_cast<size_t>(dy) * srcRowPitch + static_cast<size_t>(dx) * srcBpp,
                                    srcFormat, plan.sourceKind, plan.outputHdr10Pq, exposureScale, whiteNits, r, g, b);
                            } else {
                                SampleBilinearTargetTransfer(
                                    srcPtr, evenSrcW, evenSrcH, srcRowPitch, srcBpp, srcFormat, plan.sourceKind, plan.outputHdr10Pq,
                                    exposureScale, whiteNits, (dx + 0.5f) / outW, (dy + 0.5f) / outH, r, g, b);
                            }
                            float yn = 0.0f, un = 0.5f, vn = 0.5f;
                            ConvertRgb01ToStudioYuv(r, g, b, plan.outputHdr10Pq, yn, un, vn);
                            uSum += un;
                            vSum += vn;
                            if (!out10) {
                                uint32_t y8 = static_cast<uint32_t>(std::clamp(16.0f + yn * 219.0f + 0.5f, 16.0f, 235.0f));
                                yPlane8[static_cast<size_t>(dy) * outW + dx] = static_cast<uint8_t>(y8);
                            } else {
                                uint32_t y10 = static_cast<uint32_t>(std::clamp(64.0f + yn * 876.0f + 0.5f, 64.0f, 940.0f));
                                yPlane16[static_cast<size_t>(dy) * outW + dx] = static_cast<uint16_t>(y10 << 6);
                            }
                        }
                    }
                    float uAvg = 0.25f * uSum;
                    float vAvg = 0.25f * vSum;
                    if (!out10) {
                        size_t uvIdx = (static_cast<size_t>(cy) * uvW + cx) * 2u;
                        uvPlane8[uvIdx + 0] = static_cast<uint8_t>(std::clamp(16.0f + uAvg * 224.0f + 0.5f, 16.0f, 240.0f));
                        uvPlane8[uvIdx + 1] = static_cast<uint8_t>(std::clamp(16.0f + vAvg * 224.0f + 0.5f, 16.0f, 240.0f));
                    } else {
                        size_t uvIdx = (static_cast<size_t>(cy) * uvW + cx) * 2u;
                        uint32_t u10 = static_cast<uint32_t>(std::clamp(64.0f + uAvg * 896.0f + 0.5f, 64.0f, 960.0f));
                        uint32_t v10 = static_cast<uint32_t>(std::clamp(64.0f + vAvg * 896.0f + 0.5f, 64.0f, 960.0f));
                        uvPlane16[uvIdx + 0] = static_cast<uint16_t>(u10 << 6);
                        uvPlane16[uvIdx + 1] = static_cast<uint16_t>(v10 << 6);
                    }
                }
            }
        }

        AnalyzeSemiPlanarTelemetry(dstBuf, outW, outH, out10, plan.outputHdr10Pq, whiteNits, prevSampleGrid, hasPrevSample, outTelemetry);
        return reqDstBytes;
    }

    // =========================================================================
    // CASE 3: RGB / HDR Source -> Packed 32-bit RGB (`BGR0`, `RGB0`, `X2BGR10LE`)
    // =========================================================================
    if (outW == evenSrcW && outH == evenSrcH) {
        for (uint32_t y = 0; y < outH; ++y) {
            ConvertRowToRgb32(
                srcPtr + static_cast<size_t>(y) * srcRowPitch,
                outW,
                srcFormat,
                plan.sourceKind,
                plan.outputHdr10Pq,
                dstFormat,
                exposureScale,
                whiteNits,
                dstBuf + static_cast<size_t>(y) * outW * 4);
        }
    } else {
        // Linear-light bilinear/box resampler across ALL aspect ratios (`Correctness #3` — replaces nearest-neighbor!)
        const bool isExact2x = (outW * 2u == evenSrcW && outH * 2u == evenSrcH);
        for (uint32_t dy = 0; dy < outH; ++dy) {
            uint32_t* d32 = reinterpret_cast<uint32_t*>(dstBuf + static_cast<size_t>(dy) * outW * 4);
            for (uint32_t dx = 0; dx < outW; ++dx) {
                float r = 0.0f, g = 0.0f, b = 0.0f;
                if (isExact2x) {
                    SampleBilinearTargetTransfer(
                        srcPtr, evenSrcW, evenSrcH, srcRowPitch, srcBpp, srcFormat, plan.sourceKind, plan.outputHdr10Pq,
                        exposureScale, whiteNits, (dx + 0.5f) / outW, (dy + 0.5f) / outH, r, g, b);
                } else {
                    SampleBilinearTargetTransfer(
                        srcPtr, evenSrcW, evenSrcH, srcRowPitch, srcBpp, srcFormat, plan.sourceKind, plan.outputHdr10Pq,
                        exposureScale, whiteNits, (dx + 0.5f) / outW, (dy + 0.5f) / outH, r, g, b);
                }
                d32[dx] = PackNormalizedRgb32(r, g, b, dstFormat);
            }
        }
    }

    // 4-tap perceptual telemetry on packed RGB
    const uint32_t* out32 = reinterpret_cast<const uint32_t*>(dstBuf);
    double sum = 0.0, sumSq = 0.0, diffSum = 0.0;
    for (int gy = 0; gy < 8; ++gy) {
        uint32_t y0  = (static_cast<uint32_t>(gy) * outH) / 8u;
        uint32_t y1  = (static_cast<uint32_t>(gy + 1) * outH) / 8u;
        uint32_t pyA = std::min(outH - 1, y0 + (y1 - y0) / 4u);
        uint32_t pyB = std::min(outH - 1, y0 + ((y1 - y0) * 3u) / 4u);
        for (int gx = 0; gx < 8; ++gx) {
            uint32_t x0  = (static_cast<uint32_t>(gx) * outW) / 8u;
            uint32_t x1  = (static_cast<uint32_t>(gx + 1) * outW) / 8u;
            uint32_t pxA = std::min(outW - 1, x0 + (x1 - x0) / 4u);
            uint32_t pxB = std::min(outW - 1, x0 + ((x1 - x0) * 3u) / 4u);
            uint32_t acc =
                ExtractLuma8(out32[static_cast<size_t>(pyA) * outW + pxA], dstFormat, plan.outputHdr10Pq, whiteNits) +
                ExtractLuma8(out32[static_cast<size_t>(pyA) * outW + pxB], dstFormat, plan.outputHdr10Pq, whiteNits) +
                ExtractLuma8(out32[static_cast<size_t>(pyB) * outW + pxA], dstFormat, plan.outputHdr10Pq, whiteNits) +
                ExtractLuma8(out32[static_cast<size_t>(pyB) * outW + pxB], dstFormat, plan.outputHdr10Pq, whiteNits);
            uint8_t luma = static_cast<uint8_t>((acc + 2u) >> 2);
            int idx = gy * 8 + gx;
            sum += luma;
            sumSq += static_cast<double>(luma) * luma;
            if (hasPrevSample) diffSum += std::abs(static_cast<int>(luma) - static_cast<int>(prevSampleGrid[idx]));
            prevSampleGrid[idx] = luma;
        }
    }
    const double mean = sum / 64.0;
    const double var  = std::max(0.0, (sumSq / 64.0) - (mean * mean));
    outTelemetry.lumaMean      = mean;
    outTelemetry.lumaStd       = std::sqrt(var);
    outTelemetry.motionMad     = hasPrevSample ? (diffSum / 64.0) : 0.0;
    outTelemetry.isBlackFrame  = (mean < 3.0 && outTelemetry.lumaStd < 2.0);
    outTelemetry.isFrozenFrame = hasPrevSample && (outTelemetry.motionMad < 0.15);
    outTelemetry.valid         = true;
    return reqDstBytes;
}

} // namespace uecap::simd

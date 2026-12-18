#include "deterministic_audio.h"
#include "simd_pack.h"
#include "early_observer.h"
#include "minhook_lite.h"
#include "qpc_clock.h"

#include <audiopolicy.h>
#include <intrin.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <numeric>
#include <sstream>

namespace uecap {

namespace {

inline uint64_t NowQpcUs() { return QpcMicroseconds(); }

constexpr double kPi = 3.14159265358979323846;

constexpr GUID kIidIAudioRenderClientLocal = {
    0xF294ACFCu, 0x3146u, 0x4483u, { 0xA7u, 0xBFu, 0xADu, 0xDCu, 0xA7u, 0xC2u, 0x60u, 0xE2u }
};

constexpr GUID kIidIAudioClockLocal = {
    0xCD63314Fu, 0x3FBAu, 0x4A1Bu, { 0x81u, 0x2Cu, 0xEFu, 0x96u, 0x35u, 0x87u, 0x28u, 0xE7u }
};

constexpr GUID kClsidMMDeviceEnumeratorLocal = {
    0xBCDE0395u, 0xE52Fu, 0x467Cu, { 0x8Eu, 0x3Du, 0xC4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2Eu }
};

constexpr GUID kIidIMMDeviceEnumeratorLocal = {
    0xA95664D2u, 0x9614u, 0x4F35u, { 0xA7u, 0x46u, 0xDEu, 0x8Du, 0xB6u, 0x36u, 0x17u, 0xE6u }
};

constexpr GUID kIidIAudioSessionManager2Local = {
    0x77AA99A0u, 0x1BD6u, 0x484Fu, { 0x8Bu, 0xC7u, 0x2Cu, 0x65u, 0x4Cu, 0x9Au, 0x9Bu, 0x6Fu }
};

constexpr GUID kIidIAudioSessionControl2Local = {
    0xBFB7FF88u, 0x7239u, 0x4FC9u, { 0x8Fu, 0xA2u, 0x07u, 0xC9u, 0x50u, 0xBEu, 0x9Cu, 0x6Du }
};

constexpr GUID kIidISimpleAudioVolumeLocal = {
    0x87CE5498u, 0x68D6u, 0x44E5u, { 0x92u, 0x15u, 0x6Du, 0xA4u, 0x7Eu, 0xF8u, 0x83u, 0xD8u }
};

thread_local uint32_t tl_inAudioProviderCallbackDepth = 0;

struct ScopedProviderCallbackTls {
    ScopedProviderCallbackTls() { ++tl_inAudioProviderCallbackDepth; }
    ~ScopedProviderCallbackTls() {
        if (tl_inAudioProviderCallbackDepth > 0) --tl_inAudioProviderCallbackDepth;
    }
};

uint64_t ComputeScaledClockDelta(uint64_t frames, uint64_t freq, uint32_t sampleRate) {
    if (frames == 0 || freq == 0 || sampleRate == 0) return 0;
    uint64_t hi = 0;
    const uint64_t lo = _umul128(frames, freq, &hi);
    if (hi >= sampleRate) return UINT64_MAX;
    uint64_t rem = 0;
    return _udiv128(hi, lo, static_cast<uint64_t>(sampleRate), &rem);
}

uint32_t FallbackChannelMaskForCount(uint16_t ch) {
    switch (ch) {
        case 1: return 0x00000004u; // FC
        case 2: return 0x00000003u; // FL | FR
        case 4: return 0x00000033u; // Quad (FL FR BL BR)
        case 6: return 0x0000003Fu; // 5.1 (FL FR FC LFE BL BR)
        case 8: return 0x0000063Fu; // 7.1 (5.1 + SL SR)
        default: return 0u;
    }
}

std::wstring BuildStreamingTrackTempPath(const std::wstring& baseMasterWav, uint64_t sid, uint64_t streamId, uint32_t segIdx) {
    std::wstring stem = baseMasterWav;
    const size_t dot = stem.find_last_of(L'.');
    const size_t slash = stem.find_last_of(L"\\/");
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
        stem = stem.substr(0, dot);
    }
    return stem + L".stream_s" + std::to_wstring(sid) + L"_id" + std::to_wstring(streamId) +
           L"_g" + std::to_wstring(segIdx) + L".tmp.wav";
}

inline bool LocalGuidEq(REFIID a, REFIID b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

std::string EscapeJsonAudio(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string WStrToUtf8Audio(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

uint32_t MaxTierFromString(const std::string& s) {
    if (s == "tier1") return 1u;
    if (s == "tier3") return 3u;
    return 2u;
}

std::wstring BuildTrackPath(const std::wstring& baseMasterWav, size_t trackIdx, uint32_t /*segIdx*/, size_t totalTracks) {
    if (totalTracks == 1) {
        return baseMasterWav;
    }
    std::wstring stem = baseMasterWav;
    const size_t dot = stem.find_last_of(L'.');
    const size_t slash = stem.find_last_of(L"\\/");
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
        stem = stem.substr(0, dot);
    }
    return stem + L".track" + std::to_wstring(trackIdx) + L".wav";
}

// Convert arbitrary uncompressed PCM frame buffer into interleaved float32 samples (`[frame * ch + c]`).
void DecodePcmToFloat32(const uint8_t* src, uint32_t frames, const AudioPcmFormat& fmt, std::vector<float>& outFloat) {
    const size_t total = static_cast<size_t>(frames) * static_cast<size_t>(fmt.channels);
    outFloat.resize(total);
    if (!src || total == 0) {
        std::fill(outFloat.begin(), outFloat.end(), 0.0f);
        return;
    }

    if (fmt.isFloat && fmt.bitsPerSample == 32u) {
        std::memcpy(outFloat.data(), src, total * sizeof(float));
    } else if (fmt.isFloat && fmt.bitsPerSample == 64u) {
        const auto* p = reinterpret_cast<const double*>(src);
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            outFloat[i] = static_cast<float>(p[i]);
        }
    } else if (!fmt.isFloat && fmt.bitsPerSample == 16u) {
        const auto* p = reinterpret_cast<const int16_t*>(src);
        constexpr float kScale = 1.0f / 32768.0f;
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            outFloat[i] = static_cast<float>(p[i]) * kScale;
        }
    } else if (!fmt.isFloat && fmt.bitsPerSample == 24u) {
        constexpr float kScale = 1.0f / 8388608.0f;
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            const size_t off = i * 3u;
            int32_t v = static_cast<int32_t>(src[off]) |
                        (static_cast<int32_t>(src[off + 1]) << 8) |
                        (static_cast<int32_t>(src[off + 2]) << 16);
            if (v & 0x00800000) v |= static_cast<int32_t>(0xFF000000u);
            outFloat[i] = static_cast<float>(v) * kScale;
        }
    } else if (!fmt.isFloat && fmt.bitsPerSample == 32u) {
        const auto* p = reinterpret_cast<const int32_t*>(src);
        constexpr float kScale = 1.0f / 2147483648.0f;
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            outFloat[i] = static_cast<float>(p[i]) * kScale;
        }
    } else {
        std::fill(outFloat.begin(), outFloat.end(), 0.0f);
    }
}

// ITU-R BS.775 / speaker-bit-aware channel fold-down respecting WAVEFORMATEXTENSIBLE dwChannelMask.
void FoldChannelsFloat(
    const float* inBuf, uint32_t frames, uint16_t inCh, uint32_t inMask,
    std::vector<float>& outBuf, uint16_t outCh)
{
    outBuf.assign(static_cast<size_t>(frames) * outCh, 0.0f);
    if (frames == 0 || inCh == 0 || outCh == 0) return;

    const uint32_t effInMask  = inMask ? inMask : FallbackChannelMaskForCount(inCh);
    const uint32_t effOutMask = FallbackChannelMaskForCount(outCh);
    if (inCh == outCh && (effInMask == effOutMask || effOutMask == 0 || effInMask == 0)) {
        std::memcpy(outBuf.data(), inBuf, static_cast<size_t>(frames) * outCh * sizeof(float));
        return;
    }

    constexpr float kInvSqrt2 = 0.70710678f;
    constexpr float kLfeGain  = 0.5f;

    // Extract ordered speaker bit for each input channel slot (0 if bitmask has fewer bits than channels)
    uint32_t inBits[16]{};
    {
        uint32_t m = effInMask;
        uint16_t idx = 0;
        for (uint32_t bit = 1u; bit != 0u && idx < inCh && idx < 16u; bit <<= 1) {
            if ((m & bit) != 0u) {
                inBits[idx++] = bit;
            }
        }
    }

    // Build speaker-aware matrix [inCh x outCh]
    float gainL[16]{};
    float gainR[16]{};
    int   directSlot[16]{};
    for (uint16_t c = 0; c < 16u; ++c) directSlot[c] = -1;

    uint32_t outBits[16]{};
    {
        uint32_t m = effOutMask;
        uint16_t idx = 0;
        for (uint32_t bit = 1u; bit != 0u && idx < outCh && idx < 16u; bit <<= 1) {
            if ((m & bit) != 0u) outBits[idx++] = bit;
        }
    }

    for (uint16_t c = 0; c < inCh && c < 16u; ++c) {
        const uint32_t b = inBits[c];
        if (outCh == 2) {
            if (b != 0u) {
                switch (b) {
                    case 0x0001u: gainL[c] = 1.0f;      gainR[c] = 0.0f;      break; // FL
                    case 0x0002u: gainL[c] = 0.0f;      gainR[c] = 1.0f;      break; // FR
                    case 0x0004u: gainL[c] = kInvSqrt2; gainR[c] = kInvSqrt2; break; // FC
                    case 0x0008u: gainL[c] = kLfeGain;  gainR[c] = kLfeGain;  break; // LFE
                    case 0x0010u: gainL[c] = kInvSqrt2; gainR[c] = 0.0f;      break; // BL
                    case 0x0020u: gainL[c] = 0.0f;      gainR[c] = kInvSqrt2; break; // BR
                    case 0x0040u: gainL[c] = 0.85f;     gainR[c] = 0.15f;     break; // FLC
                    case 0x0080u: gainL[c] = 0.15f;     gainR[c] = 0.85f;     break; // FRC
                    case 0x0100u: gainL[c] = 0.5f;      gainR[c] = 0.5f;      break; // BC
                    case 0x0200u: gainL[c] = kInvSqrt2; gainR[c] = 0.0f;      break; // SL
                    case 0x0400u: gainL[c] = 0.0f;      gainR[c] = kInvSqrt2; break; // SR
                    default:      gainL[c] = 0.5f;      gainR[c] = 0.5f;      break;
                }
            } else {
                // Unknown mask fallback by slot index
                if (inCh == 1) { gainL[c] = 1.0f; gainR[c] = 1.0f; }
                else if (c == 0) { gainL[c] = 1.0f; }
                else if (c == 1) { gainR[c] = 1.0f; }
                else if (c == 2) { gainL[c] = kInvSqrt2; gainR[c] = kInvSqrt2; }
                else if (c == 3) { gainL[c] = kLfeGain; gainR[c] = kLfeGain; }
                else if ((c & 1u) == 0u) { gainL[c] = kInvSqrt2; }
                else { gainR[c] = kInvSqrt2; }
            }
        } else if (outCh > 2) {
            if (b != 0u && effOutMask != 0u) {
                for (uint16_t oc = 0; oc < outCh && oc < 16u; ++oc) {
                    if (outBits[oc] == b) {
                        directSlot[c] = static_cast<int>(oc);
                        break;
                    }
                }
                if (directSlot[c] < 0) {
                    // Fold unmapped speaker bit into FL/FR (slots 0/1)
                    if (b == 0x0010u || b == 0x0200u) { gainL[c] = kInvSqrt2; }
                    else if (b == 0x0020u || b == 0x0400u) { gainR[c] = kInvSqrt2; }
                    else { gainL[c] = 0.5f; gainR[c] = 0.5f; }
                }
            } else if (c < outCh) {
                directSlot[c] = static_cast<int>(c);
            }
        }
    }

#pragma loop(no_vector)
    for (uint32_t f = 0; f < frames; ++f) {
        const float* s = inBuf + static_cast<size_t>(f) * inCh;
        float* d = outBuf.data() + static_cast<size_t>(f) * outCh;
        if (outCh == 1) {
            float acc = 0.0f;
#pragma loop(no_vector)
            for (uint16_t c = 0; c < inCh; ++c) acc += s[c];
            d[0] = acc / static_cast<float>(inCh);
        } else if (outCh == 2) {
            float fl = 0.0f;
            float fr = 0.0f;
#pragma loop(no_vector)
            for (uint16_t c = 0; c < inCh && c < 16u; ++c) {
                fl += s[c] * gainL[c];
                fr += s[c] * gainR[c];
            }
            d[0] = fl;
            d[1] = fr;
        } else {
#pragma loop(no_vector)
            for (uint16_t c = 0; c < inCh && c < 16u; ++c) {
                if (directSlot[c] >= 0) {
                    d[directSlot[c]] += s[c];
                } else {
                    d[0] += s[c] * gainL[c];
                    d[1] += s[c] * gainR[c];
                }
            }
        }
    }
}

// Chunked anti-aliased Blackman-Harris windowed-sinc polyphase FIR resampler (accumulates into `mixAccumDst`).
// Zero VEX/EVEX; supports arbitrary 64-bit stream positions with seamless cross-chunk FIR neighborhoods.
void ResampleAntiAliasedFirWindowAccum(
    const float* inWindowInterleaved,
    uint64_t     inWindowStartFrame,
    uint32_t     inWindowFrames,
    uint64_t     totalTrackInFrames,
    uint32_t     inRate,
    uint16_t     channels,
    uint32_t     outRate,
    uint64_t     localOutStart,
    uint32_t     localOutCount,
    float*       mixAccumDst)
{
    if (!inWindowInterleaved || !mixAccumDst || inWindowFrames == 0 || localOutCount == 0 ||
        channels == 0 || inRate == 0 || outRate == 0)
    {
        return;
    }
    if (inRate == outRate) {
#pragma loop(no_vector)
        for (uint32_t j = 0; j < localOutCount; ++j) {
            const uint64_t srcIdx = localOutStart + j;
            if (srcIdx < inWindowStartFrame || srcIdx >= inWindowStartFrame + inWindowFrames || srcIdx >= totalTrackInFrames) {
                continue;
            }
            const float* s = inWindowInterleaved + static_cast<size_t>(srcIdx - inWindowStartFrame) * channels;
            float* dst = mixAccumDst + static_cast<size_t>(j) * channels;
#pragma loop(no_vector)
            for (uint16_t c = 0; c < channels; ++c) {
                dst[c] += s[c];
            }
        }
        return;
    }

    const double ratio  = static_cast<double>(inRate) / static_cast<double>(outRate);
    const double cutoff = (outRate < inRate)
        ? (0.45 * static_cast<double>(outRate) / static_cast<double>(inRate))
        : 0.45;
    const int halfTaps  = (outRate < inRate)
        ? std::clamp(static_cast<int>(std::ceil(16.0 * ratio)), 16, 64)
        : 16;
    const double gainScale = 2.0 * cutoff;
    const int64_t winBegin = static_cast<int64_t>(inWindowStartFrame);
    const int64_t winEnd   = static_cast<int64_t>(inWindowStartFrame + inWindowFrames);
    const int64_t trkEnd   = static_cast<int64_t>(totalTrackInFrames);

#pragma loop(no_vector)
    for (uint32_t j = 0; j < localOutCount; ++j) {
        const double srcCenter = static_cast<double>(localOutStart + j) * ratio;
        const int64_t centerIdx = static_cast<int64_t>(std::floor(srcCenter));
        double normWeight = 0.0;

        float acc[16]{};
        const int64_t kStart = centerIdx - halfTaps;
        const int64_t kEnd   = centerIdx + halfTaps;

#pragma loop(no_vector)
        for (int64_t k = kStart; k <= kEnd; ++k) {
            const double x = srcCenter - static_cast<double>(k);
            const double u = (x / static_cast<double>(halfTaps)) * 0.5 + 0.5;
            if (u < 0.0 || u > 1.0) continue;
            const double w = 0.35875
                           - 0.48829 * std::cos(2.0 * kPi * u)
                           + 0.14128 * std::cos(4.0 * kPi * u)
                           - 0.01168 * std::cos(6.0 * kPi * u);
            const double arg = 2.0 * kPi * cutoff * x;
            const double sinc = (std::fabs(arg) < 1e-12) ? 1.0 : (std::sin(arg) / arg);
            const double h = w * sinc * gainScale;
            normWeight += h;

            if (k >= winBegin && k < winEnd && k < trkEnd) {
                const float* s = inWindowInterleaved + static_cast<size_t>(k - winBegin) * channels;
                const float hf = static_cast<float>(h);
#pragma loop(no_vector)
                for (uint16_t c = 0; c < channels; ++c) {
                    acc[c] += s[c] * hf;
                }
            }
        }

        const float invNorm = (std::fabs(normWeight) > 1e-9) ? static_cast<float>(1.0 / normWeight) : 1.0f;
        float* dst = mixAccumDst + static_cast<size_t>(j) * channels;
#pragma loop(no_vector)
        for (uint16_t c = 0; c < channels; ++c) {
            dst[c] += acc[c] * invNorm;
        }
    }
}

uint64_t MakeExpectedStepBindToken(uint64_t sessionId, uint64_t stepOrdinal) {
    return (((sessionId << 32) ^ (stepOrdinal + 1ull)) * 0x9E3779B97F4A7C15ull) | 1ull;
}

bool CheckBufferNonZero(const uint8_t* bytes, uint32_t frames, const AudioPcmFormat& fmt) {
    if (!bytes || frames == 0) return false;
    const size_t totalBytes = static_cast<size_t>(frames) * fmt.blockAlign;
    if (fmt.isFloat && fmt.bitsPerSample == 32u) {
        const auto* f = reinterpret_cast<const float*>(bytes);
        const size_t n = totalBytes / sizeof(float);
#pragma loop(no_vector)
        for (size_t i = 0; i < n; ++i) {
            if (f[i] != 0.0f) return true;
        }
        return false;
    }
    if (fmt.isFloat && fmt.bitsPerSample == 64u) {
        const auto* d = reinterpret_cast<const double*>(bytes);
        const size_t n = totalBytes / sizeof(double);
#pragma loop(no_vector)
        for (size_t i = 0; i < n; ++i) {
            if (d[i] != 0.0) return true;
        }
        return false;
    }
#pragma loop(no_vector)
    for (size_t i = 0; i < totalBytes; ++i) {
        if (bytes[i] != 0) return true;
    }
    return false;
}

} // namespace

uint64_t ComputeRationalSampleTarget(uint64_t stepK, uint32_t sampleRate, uint32_t fpsNum, uint32_t fpsDen) {
    if (stepK == 0 || sampleRate == 0 || fpsNum == 0 || fpsDen == 0) return 0;
    // Compute floor((2 * stepK * sampleRate * fpsDen + fpsNum) / (2 * fpsNum)) in exact 128-bit arithmetic.
    const uint64_t rq = static_cast<uint64_t>(sampleRate) * static_cast<uint64_t>(fpsDen);
    uint64_t hi = 0;
    uint64_t lo = _umul128(stepK, rq, &hi);
    // Multiply (hi:lo) by 2
    hi = (hi << 1) | (lo >> 63);
    lo <<= 1;
    // Add fpsNum
    const uint64_t prevLo = lo;
    lo += fpsNum;
    if (lo < prevLo) ++hi;
    const uint64_t denom = static_cast<uint64_t>(fpsNum) * 2ull;
    if (hi >= denom) {
        return UINT64_MAX;
    }
    uint64_t rem = 0;
    return _udiv128(hi, lo, denom, &rem);
}

void FpsDoubleToRational(double fps, uint32_t& outNum, uint32_t& outDen) {
    NormalizeFpsToRational(fps, outNum, outDen);
}

struct TrackedRenderStream {
    uint64_t           streamId               = 0;
    uint32_t           formatGeneration       = 1;
    IAudioClient*      client                 = nullptr;
    IAudioRenderClient* renderClient          = nullptr;
    IAudioClock*       audioClock             = nullptr;
    AUDCLNT_SHAREMODE  shareMode              = AUDCLNT_SHAREMODE_SHARED;
    DWORD              streamFlags            = 0;
    bool               isSharedLowLatency     = false;
    bool               formatSupported        = false;
    bool               virtualizable          = false;
    std::string        rejectReason;
    AudioPcmFormat     format{};
    std::atomic<uint32_t> hwBufferFrames{ 960 };
    uint32_t           periodFrames           = 480;
    std::atomic<uint32_t> virtualBufferFrames{ 960 };
    std::atomic<bool>  started{ false };
    std::atomic<bool>  alive{ true };

    // Virtual propulsion state
    std::atomic<bool>     virtualizedActive{ false };
    std::atomic<bool>     suppressSpeakersActive{ false };
    std::atomic<uint64_t> activeSessionId{ 0 };
    std::atomic<uint64_t> sessionBaseRenderedFrames{ 0 };
    std::atomic<uint64_t> grantedVirtualFrames{ 0 };
    std::atomic<uint64_t> virtualRenderedFrames{ 0 };
    std::atomic<uint64_t> upstreamPackets{ 0 };
    std::atomic<uint64_t> upstreamNonZeroFrames{ 0 };
    std::atomic<uint64_t> speakerSuppressedFrames{ 0 };

    // In-flight GetBuffer / ReleaseBuffer pairing
    std::mutex           ioMu;
    std::condition_variable progressCv;
    std::vector<uint8_t> virtualStagingBuf;
    BYTE*                inFlightHwPtr        = nullptr;
    uint32_t             inFlightFrames       = 0;
    bool                 inFlightIsVirtual    = false;
    bool                 inFlightIsTransitionAbsorb = false;
    uint64_t             inFlightSessionId    = 0;
    std::atomic<bool>    inFlightVirtualAtomic{ false };
    std::atomic<bool>    inFlightHwAtomic{ false };
    std::atomic<bool>    lastPaddingWasVirtual{ false };
    std::atomic<bool>    allowInitialTransitionAbsorb{ false };

    // Hardware keepalive, live monitor ring (--no-suppress-speakers), & event relay (`hwShadowEvt -> dupAppEvt`)
    std::mutex           hwFeedMu;
    HANDLE               dupAppEvt            = nullptr;
    HANDLE               hwShadowEvt          = nullptr;
    PTP_WAIT             tpWait               = nullptr;
    std::atomic<bool>    relayStopping{ false };
    std::atomic<bool>    hasEventRelay{ false };
    DeterministicAudioManager::PFN_AC_GetCurrentPadding origGetPadding   = nullptr;
    DeterministicAudioManager::PFN_RC_GetBuffer         origGetBuffer    = nullptr;
    DeterministicAudioManager::PFN_RC_ReleaseBuffer     origReleaseBuffer= nullptr;
    std::vector<uint8_t> hwMonitorRing;
    size_t               hwRingCapFrames      = 0;
    size_t               hwRingHeadFrame      = 0;
    size_t               hwRingCountFrames    = 0;

    // Monotonic IAudioClock re-anchoring across live <-> virtual transitions
    std::mutex           clockMu;
    DeterministicAudioManager::PFN_Clk_GetPosition origGetClockPos       = nullptr;
    uint64_t             hwClockFreq          = 0;
    uint64_t             lastReturnedPos      = 0;
    uint64_t             virtualClockBasePos  = 0;
    bool                 virtualClockBaseLatched = false;
    bool                 hasReanchor          = false;
    uint64_t             reanchorVirtualPos   = 0;
    uint64_t             reanchorHwBasePos    = 0;
    bool                 needReanchorHwSample = false;

    ~TrackedRenderStream() {
        CleanupEventRelay();
    }

    void CleanupEventRelay() {
        relayStopping.store(true, std::memory_order_release);
        PTP_WAIT w = nullptr;
        {
            std::lock_guard lock(hwFeedMu);
            w = tpWait;
            tpWait = nullptr;
        }
        if (w) {
            SetThreadpoolWait(w, nullptr, nullptr);
            WaitForThreadpoolWaitCallbacks(w, TRUE);
            CloseThreadpoolWait(w);
        }
        std::lock_guard lock(hwFeedMu);
        hasEventRelay.store(false, std::memory_order_release);
        if (dupAppEvt) {
            CloseHandle(dupAppEvt);
            dupAppEvt = nullptr;
        }
        if (hwShadowEvt) {
            CloseHandle(hwShadowEvt);
            hwShadowEvt = nullptr;
        }
    }
};

struct DeterministicAudioManager::ProviderEntry {
    uint64_t                        providerId   = 0;
    std::string                     name;
    uint32_t                        capFlags     = 0;
    int32_t                         priority     = 0;
    void*                           userCtx      = nullptr;
    HMODULE                         pinnedModule = nullptr;
    uecap_audio_provider_callbacks_t cb{};
    std::atomic<bool>               unregistered{ false };
    std::atomic<bool>               quarantined{ false };
    std::atomic<uint32_t>           activeCallbacks{ 0 };
    std::mutex                      cbMu;
    std::condition_variable         cbCv;

    bool TryEnterCallback() {
        std::lock_guard lock(cbMu);
        if (unregistered.load(std::memory_order_acquire) || quarantined.load(std::memory_order_acquire)) {
            return false;
        }
        activeCallbacks.fetch_add(1, std::memory_order_acq_rel);
        return true;
    }

    void LeaveCallback() {
        if (activeCallbacks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard lock(cbMu);
            cbCv.notify_all();
        }
    }
};

struct DeterministicAudioManager::ActiveSessionTrack {
    struct PreRollChunk {
        std::vector<uint8_t> data;
        uint32_t             frames        = 0;
        bool                 isSilent      = false;
        uint64_t             qpcUs         = 0;
        bool                 discontinuity = false;
        uint64_t             stepIndex     = UINT64_MAX;
    };

    uint64_t                             streamId            = 0;
    uint64_t                             providerStreamHandle= 0;
    uint32_t                             formatGeneration    = 1;
    uint32_t                             segmentIndex        = 0;
    std::string                          role                = "master";
    bool                                 isUpstreamBus       = false;
    bool                                 formatProven        = true;
    AudioPcmFormat                       format{};
    std::shared_ptr<TrackedRenderStream> wasapiStream;
    uint64_t                             startStep           = 0;
    uint64_t                             endStep             = 0;
    std::atomic<bool>                    closedMidSession{ false };
    bool                                 retiredCleanlyAtHandshake = false;

    // Streaming disk output + bounded pre-roll & bounded Provider step-reorder window (O(1) steady-state memory!)
    std::mutex                           pcmMu;
    std::wstring                         streamingWavPath;
    WavMasterWriter                      writer;
    bool                                 writerOpened          = false;
    bool                                 writerFailed          = false;
    std::string                          writerErr;
    std::deque<PreRollChunk>             preRollQueue;
    uint64_t                             discardedPreRollFrames= 0;
    uint64_t                             queuedPreRollFrames   = 0;
    uint64_t                             minOpenStep           = 0;
    std::map<uint64_t, std::vector<PreRollChunk>> stepReorderMap;
    bool                                 stepOrderError        = false;

    // Per-track Provider Tier-1 proof state (guarded exclusively by ActiveSessionState::stepMu!)
    struct StepSubmissionAccum {
        bool     hasToken = false;
        uint64_t token    = 0;
        uint64_t frames   = 0;
    };
    bool                                              sawTaggedPacket           = false;
    bool                                              sawUntaggedPacket         = false;
    bool                                              stepProofMismatch         = false;
    bool                                              stepSampleBudgetMismatch  = false;
    uint64_t                                          contiguousSubmittedCursor = 0;
    uint64_t                                          verifiedStepCursor        = 0;
    std::unordered_map<uint64_t, StepSubmissionAccum> submittedSteps;

    uint64_t             totalFramesReceived   = 0;
    uint64_t             firstPacketQpcUs      = 0;
    uint64_t             upstreamPackets       = 0;
    uint64_t             upstreamNonZeroFrames = 0;
    uint64_t             speakerSuppressed     = 0;
    bool                 discontinuityFlagged     = false;
    bool                 firstDiscontinuityOrderedRecorded = false;
    uint64_t             discontinuityCount       = 0;
    uint64_t             firstDiscontinuityStep   = UINT64_MAX;
    uint64_t             firstDiscontinuitySample = 0;
    bool                 upstreamMutedFlagged     = false;

    // Pre-roll trim: how many initial sample frames correspond to discarded pre-roll steps before delivered frame 0
    uint64_t             trimHeadFrames        = 0;
    bool                 headTrimLocked        = false;

    // Virtual WASAPI adaptive async-pipeline detection (guarded by wasapiStream->ioMu!)
    uint32_t             consecutiveWaitTimeouts = 0;
    uint64_t             lastWaitTimeoutRendered = 0;
    bool                 asyncPipelineLagDetected= false;
    uint64_t             asyncLagSlackFrames     = 0;
};

struct DeterministicAudioManager::ActiveSessionState {
    struct BoundStepProof {
        uint64_t token     = 0;
        uint64_t sourceSeq = 0;
    };

    DetAudioSessionConfig              cfg{};
    uint32_t                           fpsNum                     = 60;
    uint32_t                           fpsDen                     = 1;
    uint64_t                           startQpcUs                 = 0;
    std::string                        backend                    = "virtual_wasapi";
    std::shared_ptr<ProviderEntry>     provider;
    bool                               providerFormatProven       = false;
    bool                               providerSpeakerSuppressed  = false;
    uint32_t                           effectiveLookahead         = 4;

    std::mutex                         tracksMu;
    std::vector<std::shared_ptr<ActiveSessionTrack>> tracks;
    std::unordered_map<uint64_t, std::shared_ptr<ActiveSessionTrack>> wasapiStreamIdToTrack;
    std::unordered_map<uint64_t, std::shared_ptr<ActiveSessionTrack>> providerHandleToTrack;
    uint64_t                           nextProviderStreamHandle   = 1;

    // Step ledger & explicit frame-binding proofs
    std::mutex                         virtualizeMu;
    std::atomic<bool>                  awaitingRecordingStart{ false };
    std::atomic<bool>                  oneFrameThreadLagZeroVerified{ false };
    std::atomic<bool>                  pacingDegraded{ false };
    std::atomic<bool>                  deviceSwitchDetected{ false };
    std::atomic<bool>                  virtualWasapiAsyncLagDetected{ false };
    std::atomic<bool>                  virtualWasapiAsyncLagSawProgress{ false };
    std::atomic<bool>                  cancelRequested{ false };
    std::atomic<bool>                  stopping{ false };
    std::atomic<uint64_t>              totalCandidateSteps{ 0 };
    std::atomic<uint64_t>              preRollStepsCount{ 0 };
    std::atomic<uint64_t>              tickDeltaMismatches{ 0 };

    std::mutex                         stepMu;
    std::condition_variable            stepCv;
    DetAudioTickMismatchInfo           firstTickMismatch{};
    bool                               firstCommittedSet          = false;
    uint64_t                           firstCommittedCandidateIdx = 0;
    uint64_t                           firstCommittedStepOrdinal  = 0;
    // Maps candidateFrameIdx -> 0-based candidate step ordinal (populated ONLY while !firstCommittedSet, cleared on commit!)
    std::unordered_map<uint64_t, uint64_t> candidateIdxToStepOrd;
    // Bounded O(1) sliding Provider explicit binding proofs (erased as verifiedStepCursor advances!)
    std::vector<std::shared_ptr<ActiveSessionTrack>> providerTracksForStepMu;
    std::unordered_map<uint64_t, uint64_t> stepToBindToken;
    std::unordered_map<uint64_t, uint64_t> stepToExpectedSourceSeq;
    std::unordered_map<uint64_t, BoundStepProof> providerBoundSteps; // stepIndex -> bound proof via uecap_audio_bind_step_frame
    uint64_t                           retiredStepFloor           = 0;
    bool                               stepProofOverflow          = false;
    uint64_t                           contiguousProviderStep     = 0;
    uint64_t                           dispatchedProviderSteps    = 0;
    uint32_t                           activeStepDrives           = 0;
    bool                               providerStepTimeoutHit     = false;
    bool                               providerStepReadinessFailed= false;
    bool                               hasNonVirtualizableStream  = false;
    std::string                        nonVirtualizableReason;
    std::string                        providerRejectReason;
};

DeterministicAudioManager& DeterministicAudioManager::Instance() {
    static DeterministicAudioManager s_inst;
    return s_inst;
}

DeterministicAudioManager::~DeterministicAudioManager() {
    ShutdownAll(500);
    std::vector<std::shared_ptr<TrackedRenderStream>> retired;
    AcquireSRWLockExclusive(&m_ledgerLock);
    for (auto& kv : m_retiredLiveRelays) {
        if (kv.second) retired.push_back(kv.second);
    }
    m_retiredLiveRelays.clear();
    m_retiredRelayCount.store(0, std::memory_order_release);
    ReleaseSRWLockExclusive(&m_ledgerLock);
    for (auto& st : retired) {
        st->CleanupEventRelay();
    }
}

bool DeterministicAudioManager::IsInProviderCallback() const {
    return tl_inAudioProviderCallbackDepth > 0;
}

bool DeterministicAudioManager::HasInFlightStepWait(uint64_t sessionId) const {
    if (sessionId == 0 || !m_sessionActive.load(std::memory_order_acquire)) {
        return false;
    }
    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        sess = m_activeSession;
    }
    if (!sess || sess->cfg.sessionId != sessionId) {
        return false;
    }
    std::lock_guard stl(sess->stepMu);
    return sess->activeStepDrives > 0 &&
           !sess->stopping.load(std::memory_order_acquire) &&
           !sess->cancelRequested.load(std::memory_order_acquire);
}

void DeterministicAudioManager::PumpHardwareMonitorLocked(TrackedRenderStream& ws) {
    if (!ws.virtualizedActive.load(std::memory_order_seq_cst) ||
        ws.inFlightHwAtomic.load(std::memory_order_seq_cst) ||
        ws.relayStopping.load(std::memory_order_acquire) ||
        !ws.started.load(std::memory_order_acquire) ||
        !ws.client || !ws.renderClient ||
        !ws.origGetPadding || !ws.origGetBuffer || !ws.origReleaseBuffer)
    {
        return;
    }
    UINT32 pad = 0;
    const uint32_t hwBuf = ws.hwBufferFrames.load(std::memory_order_acquire);
    if (FAILED(ws.origGetPadding(ws.client, &pad)) || hwBuf <= pad) {
        return;
    }
    const UINT32 avail = hwBuf - pad;
    const bool eventDriven = ws.hasEventRelay.load(std::memory_order_acquire);
    if (eventDriven && ws.periodFrames > 0 && avail < ws.periodFrames) {
        // Event-driven shared WASAPI endpoints expect full hardware-period quanta aligned to event callbacks.
        return;
    }
    const UINT32 feed = (avail >= ws.periodFrames && ws.periodFrames > 0)
        ? ws.periodFrames
        : avail;
    if (feed == 0) return;

    BYTE* hwPtr = nullptr;
    if (FAILED(ws.origGetBuffer(ws.renderClient, feed, &hwPtr))) {
        return;
    }

    if (ws.suppressSpeakersActive.load(std::memory_order_acquire) || ws.hwRingCountFrames == 0 || ws.hwRingCapFrames == 0 || !hwPtr) {
        (void)ws.origReleaseBuffer(ws.renderClient, feed, AUDCLNT_BUFFERFLAGS_SILENT);
        return;
    }

    const uint32_t take = static_cast<uint32_t>(std::min<size_t>(feed, ws.hwRingCountFrames));
    const size_t ba = ws.format.blockAlign;
    const size_t firstFrames = std::min<size_t>(take, ws.hwRingCapFrames - ws.hwRingHeadFrame);
    if (firstFrames > 0) {
        std::memcpy(hwPtr, ws.hwMonitorRing.data() + ws.hwRingHeadFrame * ba, firstFrames * ba);
    }
    const size_t remFrames = take - firstFrames;
    if (remFrames > 0) {
        std::memcpy(hwPtr + firstFrames * ba, ws.hwMonitorRing.data(), remFrames * ba);
    }
    ws.hwRingHeadFrame = (ws.hwRingHeadFrame + take) % ws.hwRingCapFrames;
    ws.hwRingCountFrames -= take;

    if (take < feed) {
        std::memset(hwPtr + static_cast<size_t>(take) * ba, 0, static_cast<size_t>(feed - take) * ba);
    }
    (void)ws.origReleaseBuffer(ws.renderClient, feed, 0u);
}

bool DeterministicAudioManager::QueryCurrentProcessWasapiSessionMuted() {
    HMODULE hCom = GetModuleHandleW(L"ole32.dll");
    if (!hCom) hCom = GetModuleHandleW(L"combase.dll");
    if (!hCom) return false;

    using PFN_CoInitializeEx = HRESULT(STDAPICALLTYPE*)(LPVOID, DWORD);
    using PFN_CoUninitialize = void(STDAPICALLTYPE*)(void);
    using PFN_CoCreateInst   = HRESULT(STDAPICALLTYPE*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);

    auto fnCoInit   = reinterpret_cast<PFN_CoInitializeEx>(GetProcAddress(hCom, "CoInitializeEx"));
    auto fnCoUninit = reinterpret_cast<PFN_CoUninitialize>(GetProcAddress(hCom, "CoUninitialize"));
    auto fnCoCreate = reinterpret_cast<PFN_CoCreateInst>(GetProcAddress(hCom, "CoCreateInstance"));
    if (!fnCoCreate) return false;

    bool needUninit = false;
    if (fnCoInit) {
        const HRESULT hrInit = fnCoInit(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hrInit)) {
            needUninit = true;
        } else if (hrInit != RPC_E_CHANGED_MODE) {
            return false;
        }
    }

    bool anyMuted = false;
    IMMDeviceEnumerator* enumerator = nullptr;
    if (SUCCEEDED(fnCoCreate(kClsidMMDeviceEnumeratorLocal, nullptr, CLSCTX_ALL, kIidIMMDeviceEnumeratorLocal,
                             reinterpret_cast<void**>(&enumerator))) && enumerator)
    {
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) && dev) {
            IAudioSessionManager2* mgr = nullptr;
            if (SUCCEEDED(dev->Activate(kIidIAudioSessionManager2Local, CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(&mgr))) && mgr)
            {
                IAudioSessionEnumerator* sessEnum = nullptr;
                if (SUCCEEDED(mgr->GetSessionEnumerator(&sessEnum)) && sessEnum) {
                    int count = 0;
                    if (SUCCEEDED(sessEnum->GetCount(&count)) && count > 0) {
                        const DWORD selfPid = GetCurrentProcessId();
                        for (int i = 0; i < count; ++i) {
                            IAudioSessionControl* ctrl = nullptr;
                            if (FAILED(sessEnum->GetSession(i, &ctrl)) || !ctrl) continue;
                            IAudioSessionControl2* ctrl2 = nullptr;
                            if (SUCCEEDED(ctrl->QueryInterface(kIidIAudioSessionControl2Local,
                                                               reinterpret_cast<void**>(&ctrl2))) && ctrl2)
                            {
                                DWORD spid = 0;
                                if (SUCCEEDED(ctrl2->GetProcessId(&spid)) && spid == selfPid) {
                                    ISimpleAudioVolume* vol = nullptr;
                                    if (SUCCEEDED(ctrl->QueryInterface(kIidISimpleAudioVolumeLocal,
                                                                       reinterpret_cast<void**>(&vol))) && vol)
                                    {
                                        BOOL isMuted = FALSE;
                                        if (SUCCEEDED(vol->GetMute(&isMuted)) && isMuted != FALSE) {
                                            anyMuted = true;
                                        }
                                        vol->Release();
                                    }
                                }
                                ctrl2->Release();
                            }
                            ctrl->Release();
                            if (anyMuted) break;
                        }
                    }
                    sessEnum->Release();
                }
                mgr->Release();
            }
            dev->Release();
        }
        enumerator->Release();
    }

    if (needUninit && fnCoUninit) {
        fnCoUninit();
    }
    return anyMuted;
}

void DeterministicAudioManager::ActivateStreamVirtualization(TrackedRenderStream& ws, uint64_t sessionId, bool suppressSpeakers) {
    UINT64 hwPos = 0;
    bool gotHwPos = false;
    PFN_Clk_GetPosition clockFn = nullptr;
    IAudioClock* clkPtr = ws.audioClock;
    {
        std::lock_guard clkLock(ws.clockMu);
        clockFn = ws.origGetClockPos;
    }
    if (clkPtr && clockFn) {
        if (SUCCEEDED(clockFn(clkPtr, &hwPos, nullptr))) {
            gotHwPos = true;
        }
    }
    {
        std::lock_guard clkLock(ws.clockMu);
        uint64_t mappedPos = ws.lastReturnedPos;
        if (gotHwPos) {
            uint64_t cur = hwPos;
            if (ws.hasReanchor) {
                const uint64_t delta = (hwPos >= ws.reanchorHwBasePos) ? (hwPos - ws.reanchorHwBasePos) : 0ull;
                cur = ws.reanchorVirtualPos + delta;
            }
            mappedPos = std::max(mappedPos, cur);
        }
        ws.virtualClockBasePos     = mappedPos;
        ws.lastReturnedPos         = mappedPos;
        ws.virtualClockBaseLatched = (mappedPos > 0 || gotHwPos);
    }
    {
        // Serialize session generation & in-flight packet absorption against GetBuffer/ReleaseBuffer so
        // no lingering in-flight virtual buffer from a prior session can leak into Frame 0 of `sessionId`!
        std::lock_guard ioLock(ws.ioMu);
        ws.activeSessionId.store(sessionId, std::memory_order_release);
        if (ws.inFlightIsVirtual && ws.inFlightSessionId != sessionId) {
            ws.inFlightIsTransitionAbsorb = true;
        }
        const uint64_t baseRendered = ws.virtualRenderedFrames.load(std::memory_order_acquire);
        ws.sessionBaseRenderedFrames.store(baseRendered, std::memory_order_release);
        ws.grantedVirtualFrames.store(baseRendered, std::memory_order_release);
        ws.allowInitialTransitionAbsorb.store(true, std::memory_order_release);
    }
    {
        std::lock_guard hl(ws.hwFeedMu);
        if (!suppressSpeakers && ws.format.blockAlign > 0) {
            const size_t capFrames = std::max<size_t>(ws.format.sampleRate, 48000u);
            if (ws.hwRingCapFrames != capFrames) {
                ws.hwMonitorRing.assign(capFrames * ws.format.blockAlign, 0u);
                ws.hwRingCapFrames = capFrames;
            }
        }
        ws.hwRingHeadFrame   = 0;
        ws.hwRingCountFrames = 0;
        ws.suppressSpeakersActive.store(suppressSpeakers, std::memory_order_release);
        ws.virtualizedActive.store(true, std::memory_order_seq_cst);
    }
}

void CALLBACK DeterministicAudioManager::HwEventRelayCallback(
    PTP_CALLBACK_INSTANCE /*inst*/, PVOID ctx, PTP_WAIT wait, TP_WAIT_RESULT res)
{
    if (res != WAIT_OBJECT_0 || !ctx) return;
    auto* stream = static_cast<TrackedRenderStream*>(ctx);
    if (stream->relayStopping.load(std::memory_order_acquire) || !stream->alive.load(std::memory_order_acquire)) {
        return;
    }

    HANDLE targetEvt = nullptr;
    {
        // Serialize virtualizedActive inspection against ActivateStreamVirtualization & FinalizeSession
        // so PumpHardwareMonitorLocked can never race with pass-through XAudio2/Wwise GetBuffer!
        std::lock_guard lock(stream->hwFeedMu);
        if (stream->relayStopping.load(std::memory_order_acquire) || !stream->alive.load(std::memory_order_acquire)) {
            return;
        }
        if (stream->virtualizedActive.load(std::memory_order_seq_cst)) {
            // Keep physical WASAPI render endpoint alive with either 100% silence (default) or live monitor PCM (--no-suppress-speakers)!
            PumpHardwareMonitorLocked(*stream);
        } else {
            // Pass-through mode: forward wake immediately with zero stolen notifications!
            targetEvt = stream->dupAppEvt;
        }
    }
    if (targetEvt) {
        SetEvent(targetEvt);
    }

    if (!stream->relayStopping.load(std::memory_order_acquire) && stream->alive.load(std::memory_order_acquire)) {
        HANDLE shEvt = nullptr;
        {
            std::lock_guard lock(stream->hwFeedMu);
            shEvt = stream->hwShadowEvt;
        }
        if (shEvt && wait) {
            SetThreadpoolWait(wait, shEvt, nullptr);
        }
    }
}

std::shared_ptr<TrackedRenderStream> DeterministicAudioManager::FindStreamByClient(const void* client) const {
    if (!client || m_trackedCount.load(std::memory_order_acquire) == 0) return nullptr;
    AcquireSRWLockShared(&m_ledgerLock);
    auto it = m_clientMap.find(client);
    auto res = (it != m_clientMap.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&m_ledgerLock);
    return res;
}

std::shared_ptr<TrackedRenderStream> DeterministicAudioManager::FindStreamByRenderClient(const void* rc) const {
    if (!rc || m_trackedCount.load(std::memory_order_acquire) == 0) return nullptr;
    AcquireSRWLockShared(&m_ledgerLock);
    auto it = m_renderClientMap.find(rc);
    auto res = (it != m_renderClientMap.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&m_ledgerLock);
    return res;
}

std::shared_ptr<TrackedRenderStream> DeterministicAudioManager::FindStreamByClock(const void* clk) const {
    if (!clk || m_trackedCount.load(std::memory_order_acquire) == 0) return nullptr;
    AcquireSRWLockShared(&m_ledgerLock);
    auto it = m_clockMap.find(clk);
    auto res = (it != m_clockMap.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&m_ledgerLock);
    return res;
}

bool DeterministicAudioManager::IsTrackedRenderClientFast(const void* client) const {
    if (!client) return false;
    if (FindStreamByClient(client) != nullptr) return true;
    if (m_retiredRelayCount.load(std::memory_order_acquire) == 0) return false;
    AcquireSRWLockShared(&m_ledgerLock);
    const bool foundRetired = (m_retiredLiveRelays.find(client) != m_retiredLiveRelays.end());
    ReleaseSRWLockShared(&m_ledgerLock);
    return foundRetired;
}

bool DeterministicAudioManager::IsTrackedRenderSurfaceFast(const void* rc) const {
    return FindStreamByRenderClient(rc) != nullptr;
}

bool DeterministicAudioManager::IsTrackedAudioClockFast(const void* clk) const {
    return FindStreamByClock(clk) != nullptr;
}

uint32_t DeterministicAudioManager::GetTrackedActiveRenderStreamCount() const {
    return m_trackedCount.load(std::memory_order_acquire);
}

bool DeterministicAudioManager::HasLiveEventRelays() const {
    AcquireSRWLockShared(&m_ledgerLock);
    bool any = false;
    for (const auto& kv : m_clientMap) {
        if (kv.second && kv.second->alive.load(std::memory_order_acquire) &&
            kv.second->hasEventRelay.load(std::memory_order_acquire))
        {
            any = true;
            break;
        }
    }
    if (!any) {
        for (const auto& kv : m_retiredLiveRelays) {
            if (kv.second && kv.second->alive.load(std::memory_order_acquire) &&
                kv.second->hasEventRelay.load(std::memory_order_acquire))
            {
                any = true;
                break;
            }
        }
    }
    ReleaseSRWLockShared(&m_ledgerLock);
    return any;
}

void DeterministicAudioManager::RetireStreamLocked(const std::shared_ptr<TrackedRenderStream>& st) {
    if (!st) return;
    st->alive.store(false, std::memory_order_release);
    st->virtualizedActive.store(false, std::memory_order_release);
    st->suppressSpeakersActive.store(false, std::memory_order_release);
    st->activeSessionId.store(0, std::memory_order_release);
    if (st->client) m_clientMap.erase(st->client);
    if (st->renderClient) m_renderClientMap.erase(st->renderClient);
    if (st->audioClock) m_clockMap.erase(st->audioClock);
    m_trackedCount.store(static_cast<uint32_t>(m_clientMap.size()), std::memory_order_release);
}

void DeterministicAudioManager::OnRenderStreamInitialized(
    IAudioClient*        client,
    AUDCLNT_SHAREMODE    shareMode,
    DWORD                streamFlags,
    REFERENCE_TIME       bufDur100ns,
    REFERENCE_TIME       periodicity100ns,
    UINT32               periodFramesHint,
    const WAVEFORMATEX*  fmt,
    bool                 isSharedLowLatency,
    PFN_AC_GetBufferSize origGetBufSize)
{
    if (!client || (streamFlags & AUDCLNT_STREAMFLAGS_LOOPBACK) != 0) return;

    auto st = std::make_shared<TrackedRenderStream>();
    st->streamId           = m_nextStreamId.fetch_add(1, std::memory_order_acq_rel);
    st->formatGeneration   = 1;
    st->client             = client;
    st->shareMode          = shareMode;
    st->streamFlags        = streamFlags;
    st->isSharedLowLatency = isSharedLowLatency;

    std::string fmtErr;
    st->formatSupported = AudioPcmFormat::FromWaveFormatEx(fmt, st->format, fmtErr);
    if (!st->formatSupported) {
        st->rejectReason = fmtErr;
    }

    UINT32 queriedBuf = 0;
    uint32_t hwBuf = 960u;
    if (origGetBufSize && SUCCEEDED(origGetBufSize(client, &queriedBuf)) && queriedBuf > 0) {
        hwBuf = queriedBuf;
    } else if (st->format.sampleRate > 0 && bufDur100ns > 0) {
        hwBuf = std::max<uint32_t>(
            64u, static_cast<uint32_t>((static_cast<uint64_t>(bufDur100ns) * st->format.sampleRate) / 10000000ull));
    }
    st->hwBufferFrames.store(hwBuf, std::memory_order_release);

    if (periodFramesHint > 0) {
        st->periodFrames = periodFramesHint;
    } else if (st->format.sampleRate > 0 && periodicity100ns > 0) {
        st->periodFrames = std::max<uint32_t>(
            32u, static_cast<uint32_t>((static_cast<uint64_t>(periodicity100ns) * st->format.sampleRate) / 10000000ull));
    } else if (st->format.sampleRate > 0) {
        st->periodFrames = std::max<uint32_t>(64u, st->format.sampleRate / 100u); // 10ms standard WASAPI shared quantum
    } else {
        st->periodFrames = 480u;
    }
    // Preserve exact GetBufferSize() capacity cached by WASAPI clients (e.g. XAudio2_9/Wwise) at init time!
    st->virtualBufferFrames.store(std::max<uint32_t>(hwBuf, 1u), std::memory_order_release);

    constexpr DWORD kAudclntStreamFlagsOffload = 0x00000000u; // Checked via shareMode/properties
    (void)kAudclntStreamFlagsOffload;
    if (!st->formatSupported) {
        st->virtualizable = false;
    } else if (shareMode != AUDCLNT_SHAREMODE_SHARED) {
        st->virtualizable = false;
        st->rejectReason  = "exclusive_mode_stream_not_virtualizable";
    } else {
        st->virtualizable = true;
        const uint32_t stagingFrames = std::max<uint32_t>(hwBuf, st->periodFrames * 4u);
        st->virtualStagingBuf.assign(static_cast<size_t>(stagingFrames) * st->format.blockAlign, 0u);
    }

    std::shared_ptr<TrackedRenderStream> oldStream;
    std::shared_ptr<TrackedRenderStream> oldRetired;
    AcquireSRWLockExclusive(&m_ledgerLock);
    auto itOld = m_clientMap.find(client);
    if (itOld != m_clientMap.end()) {
        oldStream = itOld->second;
        RetireStreamLocked(oldStream);
        st->formatGeneration = oldStream->formatGeneration + 1u;
    }
    auto itRet = m_retiredLiveRelays.find(client);
    if (itRet != m_retiredLiveRelays.end()) {
        oldRetired = itRet->second;
        m_retiredLiveRelays.erase(itRet);
        m_retiredRelayCount.store(static_cast<uint32_t>(m_retiredLiveRelays.size()), std::memory_order_release);
    }
    m_clientMap[client] = st;
    m_trackedCount.store(static_cast<uint32_t>(m_clientMap.size()), std::memory_order_release);
    ReleaseSRWLockExclusive(&m_ledgerLock);

    if (oldStream) {
        oldStream->CleanupEventRelay();
    }
    if (oldRetired && oldRetired != oldStream) {
        oldRetired->alive.store(false, std::memory_order_release);
        oldRetired->CleanupEventRelay();
    }
}

void DeterministicAudioManager::OnRenderStreamGetService(IAudioClient* client, REFIID riid, void* servicePtr) {
    if (!client || !servicePtr) return;
    auto st = FindStreamByClient(client);
    if (!st) return;

    if (LocalGuidEq(riid, kIidIAudioRenderClientLocal)) {
        auto* rc = static_cast<IAudioRenderClient*>(servicePtr);
        AcquireSRWLockExclusive(&m_ledgerLock);
        if (st->renderClient && st->renderClient != rc) {
            m_renderClientMap.erase(st->renderClient);
        }
        st->renderClient = rc;
        m_renderClientMap[rc] = st;
        ReleaseSRWLockExclusive(&m_ledgerLock);
        EarlyObserver::Instance().BindAudioRenderClientVtable(rc);
    } else if (LocalGuidEq(riid, kIidIAudioClockLocal)) {
        auto* clk = static_cast<IAudioClock*>(servicePtr);
        AcquireSRWLockExclusive(&m_ledgerLock);
        if (st->audioClock && st->audioClock != clk) {
            m_clockMap.erase(st->audioClock);
        }
        st->audioClock = clk;
        m_clockMap[clk] = st;
        ReleaseSRWLockExclusive(&m_ledgerLock);
        EarlyObserver::Instance().BindAudioClockVtable(clk);
    }
}

void DeterministicAudioManager::RegisterStreamOrigRenderFns(
    IAudioRenderClient* rc, PFN_RC_GetBuffer origGet, PFN_RC_ReleaseBuffer origRel)
{
    auto st = FindStreamByRenderClient(rc);
    if (!st) return;
    std::lock_guard lock(st->hwFeedMu);
    if (origGet) st->origGetBuffer = origGet;
    if (origRel) st->origReleaseBuffer = origRel;
}

void DeterministicAudioManager::RegisterStreamOrigPaddingFn(IAudioClient* client, PFN_AC_GetCurrentPadding origPad) {
    auto st = FindStreamByClient(client);
    if (!st) return;
    std::lock_guard lock(st->hwFeedMu);
    if (origPad) st->origGetPadding = origPad;
}

bool DeterministicAudioManager::OnRenderStreamGetBufferSize(
    IAudioClient* client, UINT32* pNumBufferFrames, PFN_AC_GetBufferSize origFn, HRESULT& outHr)
{
    auto st = FindStreamByClient(client);
    if (!st) return false;
    if (!pNumBufferFrames) {
        outHr = E_POINTER;
        return true;
    }
    if (st->virtualizedActive.load(std::memory_order_acquire)) {
        *pNumBufferFrames = st->hwBufferFrames.load(std::memory_order_acquire);
        outHr = S_OK;
        return true;
    }
    outHr = origFn ? origFn(client, pNumBufferFrames) : E_FAIL;
    if (SUCCEEDED(outHr) && *pNumBufferFrames > 0) {
        st->hwBufferFrames.store(*pNumBufferFrames, std::memory_order_release);
        st->virtualBufferFrames.store(*pNumBufferFrames, std::memory_order_release);
    }
    return true;
}

bool DeterministicAudioManager::OnRenderStreamGetCurrentPadding(
    IAudioClient* client, UINT32* pPadding, PFN_AC_GetCurrentPadding origFn, HRESULT& outHr)
{
    auto st = FindStreamByClient(client);
    if (!st) return false;
    if (!pPadding) {
        outHr = E_POINTER;
        return true;
    }
    if (origFn && !st->origGetPadding) {
        std::lock_guard lock(st->hwFeedMu);
        st->origGetPadding = origFn;
    }
    if (!st->virtualizedActive.load(std::memory_order_acquire)) {
        outHr = origFn ? origFn(client, pPadding) : E_FAIL;
        if (SUCCEEDED(outHr)) {
            st->lastPaddingWasVirtual.store(false, std::memory_order_release);
        }
        return true;
    }

    const uint64_t budget   = st->grantedVirtualFrames.load(std::memory_order_acquire);
    const uint64_t rendered = st->virtualRenderedFrames.load(std::memory_order_acquire);
    // Compute padding strictly against hwBufferFrames (matching client's cached GetBufferSize() value)!
    const uint32_t cap      = std::max<uint32_t>(st->hwBufferFrames.load(std::memory_order_acquire), 1u);
    if (budget <= rendered) {
        *pPadding = cap; // Full: cleanly throttle polling & event mixers until next simulation step!
        st->allowInitialTransitionAbsorb.store(false, std::memory_order_release);
    } else {
        // Expose 0 padding whenever behind budget so double-buffered event mixers (such as XAudio2_9 holding
        // `cap = 2 * periodFrames` and holding off when `cap - padding < 2 * quantum` or `padding > 0`)
        // drain all remaining quanta instead of stopping `-480` frames (1 quantum) short at session end.
        *pPadding = 0;
    }
    st->lastPaddingWasVirtual.store(true, std::memory_order_release);
    outHr = S_OK;
    return true;
}

bool DeterministicAudioManager::OnRenderStreamStart(IAudioClient* client, PFN_AC_Start origFn, HRESULT& outHr) {
    auto st = FindStreamByClient(client);
    if (!st) return false;
    outHr = origFn ? origFn(client) : E_FAIL;
    if (SUCCEEDED(outHr)) {
        const bool wasStarted = st->started.exchange(true, std::memory_order_acq_rel);
        if (!wasStarted && m_sessionActive.load(std::memory_order_acquire)) {
            std::shared_ptr<ActiveSessionState> sess;
            {
                std::lock_guard sl(m_sessionMu);
                sess = m_activeSession;
            }
            if (sess && sess->backend == "virtual_wasapi" &&
                !sess->stopping.load(std::memory_order_acquire) &&
                !sess->cancelRequested.load(std::memory_order_acquire))
            {
                std::lock_guard vl(sess->virtualizeMu);
                if (sess->stopping.load(std::memory_order_acquire) ||
                    sess->cancelRequested.load(std::memory_order_acquire))
                {
                    return true;
                }
                const bool deferUntilRecording = sess->awaitingRecordingStart.load(std::memory_order_acquire);
                std::shared_ptr<ActiveSessionTrack> existingTr;
                std::vector<std::shared_ptr<ActiveSessionTrack>> tracksSnap;
                {
                    std::lock_guard tl(sess->tracksMu);
                    auto it = sess->wasapiStreamIdToTrack.find(st->streamId);
                    if (it != sess->wasapiStreamIdToTrack.end()) {
                        existingTr = it->second;
                    }
                    tracksSnap = sess->tracks;
                }
                bool firstCommitted = false;
                {
                    std::lock_guard stl(sess->stepMu);
                    firstCommitted = sess->firstCommittedSet;
                }
                bool anyTrackHadPcm = false;
                bool hasOpenExistingTrack = false;
                for (const auto& t : tracksSnap) {
                    if (!t) continue;
                    if (!t->closedMidSession.load(std::memory_order_acquire)) {
                        hasOpenExistingTrack = true;
                    }
                    std::lock_guard pl(t->pcmMu);
                    if (t->totalFramesReceived > 0) {
                        anyTrackHadPcm = true;
                    }
                }
                const uint64_t curStep = sess->totalCandidateSteps.load(std::memory_order_acquire);
                const bool isMidSessionSwitch = (curStep > 0) || firstCommitted || anyTrackHadPcm;

                if (existingTr) {
                    if (existingTr->closedMidSession.load(std::memory_order_acquire)) {
                        if (isMidSessionSwitch) {
                            sess->deviceSwitchDetected.store(true, std::memory_order_release);
                        }
                        {
                            std::lock_guard pl(existingTr->pcmMu);
                            existingTr->retiredCleanlyAtHandshake = false;
                            existingTr->closedMidSession.store(false, std::memory_order_release);
                        }
                        if (st->virtualizable) {
                            if (deferUntilRecording) {
                                st->suppressSpeakersActive.store(sess->cfg.suppressSpeakers, std::memory_order_release);
                            } else {
                                ActivateStreamVirtualization(*st, sess->cfg.sessionId, sess->cfg.suppressSpeakers);
                            }
                        }
                    }
                } else {
                    if (isMidSessionSwitch) {
                        sess->deviceSwitchDetected.store(true, std::memory_order_release);
                    }
                    if (st->virtualizable) {
                        auto tr = std::make_shared<ActiveSessionTrack>();
                        tr->streamId         = st->streamId;
                        tr->formatGeneration = st->formatGeneration;
                        tr->role             = isMidSessionSwitch
                            ? "render_mid_session"
                            : (hasOpenExistingTrack ? ("render_" + std::to_string(tracksSnap.size())) : "master");
                        tr->formatProven     = (EarlyObserver::Instance().GetAudioObserverMode() == AudioObserverMode::EarlyWasapiObserved);
                        tr->format           = st->format;
                        tr->wasapiStream     = st;
                        tr->startStep        = curStep;
                        tr->minOpenStep      = curStep;
                        {
                            std::lock_guard stl(sess->stepMu);
                            if (sess->firstCommittedSet && tr->startStep >= sess->firstCommittedStepOrdinal) {
                                tr->trimHeadFrames = 0;
                                tr->headTrimLocked = true;
                            }
                        }
                        bool inserted = false;
                        {
                            std::lock_guard tl(sess->tracksMu);
                            if (sess->wasapiStreamIdToTrack.find(st->streamId) == sess->wasapiStreamIdToTrack.end()) {
                                tr->segmentIndex     = static_cast<uint32_t>(sess->tracks.size());
                                tr->streamingWavPath = BuildStreamingTrackTempPath(
                                    sess->cfg.audioWavPath, sess->cfg.sessionId, tr->streamId, tr->segmentIndex);
                                sess->tracks.push_back(tr);
                                sess->wasapiStreamIdToTrack[st->streamId] = tr;
                                inserted = true;
                            }
                        }
                        if (inserted) {
                            if (deferUntilRecording) {
                                st->suppressSpeakersActive.store(sess->cfg.suppressSpeakers, std::memory_order_release);
                            } else {
                                ActivateStreamVirtualization(*st, sess->cfg.sessionId, sess->cfg.suppressSpeakers);
                            }
                        }
                    } else {
                        sess->hasNonVirtualizableStream = true;
                        sess->nonVirtualizableReason    = st->rejectReason.empty() ? "stream_not_virtualizable" : st->rejectReason;
                    }
                }
            }
        }
    }
    return true;
}

bool DeterministicAudioManager::OnRenderStreamStop(IAudioClient* client, PFN_AC_Stop origFn, HRESULT& outHr) {
    auto st = FindStreamByClient(client);
    if (!st) return false;
    outHr = origFn ? origFn(client) : E_FAIL;
    if (SUCCEEDED(outHr)) {
        st->started.store(false, std::memory_order_release);
        if (st->virtualizedActive.load(std::memory_order_acquire) || m_sessionActive.load(std::memory_order_acquire)) {
            std::shared_ptr<ActiveSessionState> sess;
            {
                std::lock_guard sl(m_sessionMu);
                sess = m_activeSession;
            }
            if (sess && sess->backend == "virtual_wasapi" && !sess->stopping.load(std::memory_order_acquire)) {
                std::shared_ptr<ActiveSessionTrack> tr;
                {
                    std::lock_guard tl(sess->tracksMu);
                    auto trIt = sess->wasapiStreamIdToTrack.find(st->streamId);
                    if (trIt != sess->wasapiStreamIdToTrack.end()) tr = trIt->second;
                }
                if (!tr) {
                    return true;
                }
                if (!st->virtualizedActive.load(std::memory_order_acquire)) {
                    st->suppressSpeakersActive.store(false, std::memory_order_release);
                    st->activeSessionId.store(0, std::memory_order_release);
                }
                bool firstCommitted = false;
                {
                    std::lock_guard stl(sess->stepMu);
                    firstCommitted = sess->firstCommittedSet;
                }
                const uint64_t curStep = sess->totalCandidateSteps.load(std::memory_order_acquire);
                bool hadPcm = false;
                bool alreadyClosed = false;
                if (tr) {
                    std::lock_guard pl(tr->pcmMu);
                    hadPcm = (tr->totalFramesReceived > 0);
                    alreadyClosed = tr->closedMidSession.load(std::memory_order_acquire);
                    if (!alreadyClosed) {
                        tr->endStep = curStep;
                        tr->retiredCleanlyAtHandshake = (curStep == 0) && !firstCommitted && !hadPcm;
                        tr->closedMidSession.store(true, std::memory_order_release);
                    }
                }
                if (!alreadyClosed && ((curStep > 0) || firstCommitted || hadPcm)) {
                    sess->deviceSwitchDetected.store(true, std::memory_order_release);
                }
            }
        }
    }
    return true;
}

bool DeterministicAudioManager::OnRenderStreamReset(IAudioClient* client, PFN_AC_Reset origFn, HRESULT& outHr) {
    auto st = FindStreamByClient(client);
    if (!st) return false;
    outHr = origFn ? origFn(client) : E_FAIL;
    if (SUCCEEDED(outHr)) {
        st->inFlightHwAtomic.store(false, std::memory_order_release);
        std::lock_guard clkLock(st->clockMu);
        st->hasReanchor = false;
        st->needReanchorHwSample = false;
    }
    return true;
}

bool DeterministicAudioManager::OnRenderStreamSetEventHandle(
    IAudioClient* client, HANDLE hAppEvt, PFN_AC_SetEventHandle origFn, HRESULT& outHr)
{
    auto st = FindStreamByClient(client);
    if (!st) return false;
    if (!origFn) {
        outHr = E_FAIL;
        return true;
    }
    if (!st->virtualizable || !hAppEvt || hAppEvt == INVALID_HANDLE_VALUE) {
        outHr = origFn(client, hAppEvt);
        return true;
    }

    HANDLE dupApp = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), hAppEvt, GetCurrentProcess(), &dupApp, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        outHr = origFn(client, hAppEvt);
        return true;
    }
    HANDLE hwShadow = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!hwShadow) {
        CloseHandle(dupApp);
        outHr = origFn(client, hAppEvt);
        return true;
    }

    outHr = origFn(client, hwShadow);
    if (FAILED(outHr)) {
        CloseHandle(hwShadow);
        CloseHandle(dupApp);
        return true;
    }

    PTP_WAIT tpWait = CreateThreadpoolWait(&DeterministicAudioManager::HwEventRelayCallback, st.get(), nullptr);
    if (!tpWait) {
        // Fallback: keep shadow event alive isn't useful without wait; close cleanly (rare OOM)
        CloseHandle(hwShadow);
        CloseHandle(dupApp);
        outHr = E_OUTOFMEMORY;
        return true;
    }

    {
        std::lock_guard lock(st->hwFeedMu);
        st->dupAppEvt   = dupApp;
        st->hwShadowEvt = hwShadow;
        st->tpWait      = tpWait;
        st->relayStopping.store(false, std::memory_order_release);
        st->hasEventRelay.store(true, std::memory_order_release);
    }
    SetThreadpoolWait(tpWait, hwShadow, nullptr);
    return true;
}

void DeterministicAudioManager::OnRenderStreamReleasedToZero(IAudioClient* client) {
    if (!client) return;
    std::shared_ptr<TrackedRenderStream> removed;
    std::shared_ptr<TrackedRenderStream> removedRetired;
    AcquireSRWLockExclusive(&m_ledgerLock);
    auto it = m_clientMap.find(client);
    if (it != m_clientMap.end()) {
        removed = it->second;
        RetireStreamLocked(removed);
    }
    auto itRet = m_retiredLiveRelays.find(client);
    if (itRet != m_retiredLiveRelays.end()) {
        removedRetired = itRet->second;
        m_retiredLiveRelays.erase(itRet);
        m_retiredRelayCount.store(static_cast<uint32_t>(m_retiredLiveRelays.size()), std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&m_ledgerLock);

    if (removedRetired) {
        removedRetired->alive.store(false, std::memory_order_release);
        removedRetired->CleanupEventRelay();
    }

    if (removed) {
        removed->CleanupEventRelay();
        std::shared_ptr<ActiveSessionState> sess;
        {
            std::lock_guard sl(m_sessionMu);
            sess = m_activeSession;
        }
        if (sess && sess->backend == "virtual_wasapi" && !sess->stopping.load(std::memory_order_acquire)) {
            std::shared_ptr<ActiveSessionTrack> tr;
            {
                std::lock_guard tl(sess->tracksMu);
                auto trIt = sess->wasapiStreamIdToTrack.find(removed->streamId);
                if (trIt != sess->wasapiStreamIdToTrack.end()) tr = trIt->second;
            }
            if (tr) {
                bool firstCommitted = false;
                {
                    std::lock_guard stl(sess->stepMu);
                    firstCommitted = sess->firstCommittedSet;
                }
                const uint64_t curStep = sess->totalCandidateSteps.load(std::memory_order_acquire);
                bool hadPcm = false;
                bool retiredCleanlyAtHandshake = false;
                {
                    std::lock_guard pl(tr->pcmMu);
                    hadPcm = (tr->totalFramesReceived > 0);
                    const bool alreadyClosed = tr->closedMidSession.load(std::memory_order_acquire);
                    retiredCleanlyAtHandshake = alreadyClosed && !hadPcm && tr->retiredCleanlyAtHandshake;
                    if (!alreadyClosed) {
                        tr->endStep = curStep;
                        tr->retiredCleanlyAtHandshake = (curStep == 0) && !firstCommitted && !hadPcm;
                        tr->closedMidSession.store(true, std::memory_order_release);
                    }
                }
                if (!retiredCleanlyAtHandshake && ((curStep > 0) || firstCommitted || hadPcm)) {
                    sess->deviceSwitchDetected.store(true, std::memory_order_release);
                }
            }
        }
    }
}

bool DeterministicAudioManager::OnRenderClientGetBuffer(
    IAudioRenderClient* rc, UINT32 numFramesReq, BYTE** ppData, PFN_RC_GetBuffer origFn, HRESULT& outHr)
{
    auto st = FindStreamByRenderClient(rc);
    if (!st) return false;
    if (!ppData) {
        outHr = E_POINTER;
        return true;
    }
    if (origFn && !st->origGetBuffer) {
        std::lock_guard lock(st->hwFeedMu);
        st->origGetBuffer = origFn;
    }

    // Zero-allocation, lock-free fast path during idle gameplay and video-only capture!
    // Uses seq_cst Dekker ordering against ActivateStreamVirtualization + PumpHardwareMonitorLocked
    // so an in-flight pass-through hardware GetBuffer..ReleaseBuffer never collides with virtualized keepalive.
    if (!st->virtualizedActive.load(std::memory_order_acquire) &&
        !st->suppressSpeakersActive.load(std::memory_order_acquire) &&
        !m_activeSessionSuppressSpeakers.load(std::memory_order_acquire) &&
        !m_sessionActive.load(std::memory_order_acquire) &&
        !st->lastPaddingWasVirtual.load(std::memory_order_acquire))
    {
        st->inFlightHwAtomic.store(true, std::memory_order_seq_cst);
        if (!st->virtualizedActive.load(std::memory_order_seq_cst) &&
            !st->suppressSpeakersActive.load(std::memory_order_acquire) &&
            !m_activeSessionSuppressSpeakers.load(std::memory_order_acquire) &&
            !m_sessionActive.load(std::memory_order_acquire))
        {
            st->inFlightVirtualAtomic.store(false, std::memory_order_release);
            outHr = origFn ? origFn(rc, numFramesReq, ppData) : E_FAIL;
            if (FAILED(outHr) || numFramesReq == 0) {
                st->inFlightHwAtomic.store(false, std::memory_order_release);
            }
            return true;
        }
        st->inFlightHwAtomic.store(false, std::memory_order_seq_cst);
    }

    std::lock_guard ioLock(st->ioMu);
    auto issueVirtualStagingLocked = [&](bool isTransitionAbsorb) {
        const size_t needBytes = static_cast<size_t>(numFramesReq) * st->format.blockAlign;
        if (st->virtualStagingBuf.size() < needBytes) {
            st->virtualStagingBuf.resize(needBytes);
        }
        if (needBytes > 0) {
            std::memset(st->virtualStagingBuf.data(), 0, needBytes);
        }
        *ppData                        = st->virtualStagingBuf.data();
        st->inFlightHwPtr              = nullptr;
        st->inFlightFrames             = numFramesReq;
        st->inFlightIsVirtual          = true;
        st->inFlightIsTransitionAbsorb = isTransitionAbsorb;
        st->inFlightSessionId          = isTransitionAbsorb ? 0ull : st->activeSessionId.load(std::memory_order_acquire);
        if (!isTransitionAbsorb) {
            st->lastPaddingWasVirtual.store(true, std::memory_order_release);
        }
        st->inFlightVirtualAtomic.store(true, std::memory_order_release);
        outHr = S_OK;
    };

    for (;;) {
        const uint32_t cap = std::max<uint32_t>(st->hwBufferFrames.load(std::memory_order_acquire), 1u);
        if (st->virtualizedActive.load(std::memory_order_acquire)) {
            const uint64_t budget   = st->grantedVirtualFrames.load(std::memory_order_acquire);
            const uint64_t rendered = st->virtualRenderedFrames.load(std::memory_order_acquire);
            if (numFramesReq > cap) {
                outHr = AUDCLNT_E_BUFFER_TOO_LARGE;
                return true;
            }
            if (numFramesReq > 0 && budget <= rendered) {
                // If the client queried GetCurrentPadding right BEFORE ActivateStreamVirtualization armed
                // virtualization (`hw -> virtual` or rapid session retry transition), absorb this single
                // stale-padding packet instead of returning AUDCLNT_E_BUFFER_TOO_LARGE (which causes XAudio2_9
                // to destroy & rebuild the stream!).
                const bool prevPadWasVirt = st->lastPaddingWasVirtual.exchange(true, std::memory_order_acq_rel);
                const bool initialAbsorb  = st->allowInitialTransitionAbsorb.exchange(false, std::memory_order_acq_rel);
                if (!prevPadWasVirt || initialAbsorb) {
                    issueVirtualStagingLocked(/*isTransitionAbsorb=*/true);
                    return true;
                }
                outHr = AUDCLNT_E_BUFFER_TOO_LARGE;
                return true;
            }
            st->allowInitialTransitionAbsorb.store(false, std::memory_order_release);
            const bool hasActiveSid = (st->activeSessionId.load(std::memory_order_acquire) != 0);
            issueVirtualStagingLocked(/*isTransitionAbsorb=*/!hasActiveSid);
            return true;
        }

        // Slow pass-through path: claim inFlightHwAtomic BEFORE re-checking virtualizedActive (seq_cst).
        st->inFlightHwAtomic.store(true, std::memory_order_seq_cst);
        if (st->virtualizedActive.load(std::memory_order_seq_cst)) {
            st->inFlightHwAtomic.store(false, std::memory_order_seq_cst);
            continue;
        }
        st->inFlightVirtualAtomic.store(false, std::memory_order_release);
        outHr = origFn ? origFn(rc, numFramesReq, ppData) : E_FAIL;
        if (SUCCEEDED(outHr)) {
            st->inFlightHwPtr              = *ppData;
            st->inFlightFrames             = numFramesReq;
            st->inFlightIsVirtual          = false;
            st->inFlightIsTransitionAbsorb = false;
            st->lastPaddingWasVirtual.store(false, std::memory_order_release);
            if (numFramesReq == 0) {
                st->inFlightHwAtomic.store(false, std::memory_order_release);
            }
        } else {
            st->inFlightHwAtomic.store(false, std::memory_order_release);
            // Symmetric `virtual -> hw` transition guard: if the client saw available virtual padding
            // right before FinalizeSession restored pass-through while hardware padding was full, absorb
            // this single packet safely so XAudio2_9 never sees a spurious AUDCLNT_E_BUFFER_TOO_LARGE!
            if (outHr == AUDCLNT_E_BUFFER_TOO_LARGE &&
                numFramesReq <= cap &&
                st->lastPaddingWasVirtual.exchange(false, std::memory_order_acq_rel))
            {
                issueVirtualStagingLocked(/*isTransitionAbsorb=*/true);
                return true;
            }
        }
        return true;
    }
}

bool DeterministicAudioManager::OnRenderClientReleaseBuffer(
    IAudioRenderClient* rc, UINT32 numFramesWritten, DWORD dwFlags, PFN_RC_ReleaseBuffer origFn, HRESULT& outHr)
{
    auto st = FindStreamByRenderClient(rc);
    if (!st) return false;
    if (origFn && !st->origReleaseBuffer) {
        std::lock_guard lock(st->hwFeedMu);
        st->origReleaseBuffer = origFn;
    }

    // Any ReleaseBuffer whose paired GetBuffer returned a real hardware buffer (not virtualStagingBuf)
    // must be forwarded directly to hardware without polluting a newly armed virtual session, and must
    // clear inFlightHwAtomic STRICTLY AFTER origReleaseBuffer returns!
    // During `Starting` pre-recording drain (`virtualizedActive == false && suppressSpeakersActive == true`)
    // OR pre-`IAudioClient::Start()` buffer pre-fills on stopped/restarting/replacement render streams while
    // a `virtual_wasapi` session has `audio_suppress_speakers=true`, stamp `AUDCLNT_BUFFERFLAGS_SILENT` so
    // non-zero pre-fill packets can NEVER leak to physical speakers upon `Start()`!
    if (!st->inFlightVirtualAtomic.load(std::memory_order_acquire)) {
        const bool suppressPassThrough =
            st->suppressSpeakersActive.load(std::memory_order_acquire) ||
            m_activeSessionSuppressSpeakers.load(std::memory_order_acquire);
        const DWORD effFlags = (suppressPassThrough && numFramesWritten > 0)
            ? (dwFlags | AUDCLNT_BUFFERFLAGS_SILENT)
            : dwFlags;
        outHr = origFn ? origFn(rc, numFramesWritten, effFlags) : E_FAIL;
        st->inFlightHwAtomic.store(false, std::memory_order_release);
        return true;
    }

    const uint64_t nowUs = NowQpcUs();
    const bool isSilent = (dwFlags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;

    std::vector<uint8_t> capturedCopy;
    uint32_t safeFrames = 0;
    bool wasVirtual = false;
    bool wasTransitionAbsorb = false;
    uint64_t pktSessionId = 0;
    bool suppressHw = false;
    bool hadNonZero = false;
    {
        std::lock_guard ioLock(st->ioMu);
        wasVirtual          = st->inFlightIsVirtual;
        wasTransitionAbsorb = st->inFlightIsTransitionAbsorb;
        pktSessionId        = st->inFlightSessionId;
        const uint64_t curSid = st->activeSessionId.load(std::memory_order_acquire);
        if (wasVirtual && (pktSessionId == 0 || pktSessionId != curSid)) {
            wasTransitionAbsorb = true;
        }
        suppressHw = st->suppressSpeakersActive.load(std::memory_order_acquire);
        safeFrames = std::min(numFramesWritten, st->inFlightFrames ? st->inFlightFrames : numFramesWritten);
        const size_t byteLen = static_cast<size_t>(safeFrames) * st->format.blockAlign;

        const uint8_t* srcPtr = wasVirtual ? st->virtualStagingBuf.data() : st->inFlightHwPtr;
        if (!wasTransitionAbsorb && safeFrames > 0) {
            capturedCopy.resize(byteLen);
            if (!isSilent && srcPtr) {
                std::memcpy(capturedCopy.data(), srcPtr, byteLen);
                hadNonZero = CheckBufferNonZero(capturedCopy.data(), safeFrames, st->format);
            } else {
                std::memset(capturedCopy.data(), 0, byteLen);
            }
            if (!wasVirtual && suppressHw && st->inFlightHwPtr) {
                std::memset(st->inFlightHwPtr, 0, byteLen);
            }
        }
        st->inFlightHwPtr              = nullptr;
        st->inFlightFrames             = 0;
        st->inFlightIsVirtual          = false;
        st->inFlightIsTransitionAbsorb = false;
        st->inFlightSessionId          = 0;
        st->inFlightVirtualAtomic.store(false, std::memory_order_release);

        if (wasVirtual && !wasTransitionAbsorb && safeFrames > 0 && suppressHw) {
            st->speakerSuppressedFrames.fetch_add(safeFrames, std::memory_order_acq_rel);
        }
    }

    if (wasTransitionAbsorb) {
        outHr = S_OK;
        return true;
    }

    // If speaker suppression is explicitly disabled (--no-suppress-speakers), feed live hardware monitor ring!
    if (wasVirtual && !suppressHw && safeFrames > 0) {
        std::lock_guard hl(st->hwFeedMu);
        if (st->virtualizedActive.load(std::memory_order_seq_cst)) {
            if (st->hwRingCapFrames > 0 && st->format.blockAlign > 0 && !capturedCopy.empty()) {
                const size_t ba = st->format.blockAlign;
                const uint8_t* src = capturedCopy.data();
                size_t toPush = safeFrames;
                if (toPush >= st->hwRingCapFrames) {
                    src += (toPush - st->hwRingCapFrames) * ba;
                    toPush = st->hwRingCapFrames;
                    st->hwRingHeadFrame   = 0;
                    st->hwRingCountFrames = 0;
                } else if (st->hwRingCountFrames + toPush > st->hwRingCapFrames) {
                    const size_t drop = (st->hwRingCountFrames + toPush) - st->hwRingCapFrames;
                    st->hwRingHeadFrame = (st->hwRingHeadFrame + drop) % st->hwRingCapFrames;
                    st->hwRingCountFrames -= drop;
                }
                const size_t writePos = (st->hwRingHeadFrame + st->hwRingCountFrames) % st->hwRingCapFrames;
                const size_t first = std::min<size_t>(toPush, st->hwRingCapFrames - writePos);
                std::memcpy(st->hwMonitorRing.data() + writePos * ba, src, first * ba);
                const size_t rem = toPush - first;
                if (rem > 0) {
                    std::memcpy(st->hwMonitorRing.data(), src + first * ba, rem * ba);
                }
                st->hwRingCountFrames += toPush;
            }
            // Event-driven streams are pumped exclusively on hardware-period boundaries by HwEventRelayCallback;
            // only polling streams (without event relay) pump directly from ReleaseBuffer!
            if (!st->hasEventRelay.load(std::memory_order_acquire)) {
                PumpHardwareMonitorLocked(*st);
            }
        }
    }

    if (safeFrames > 0) {
        st->upstreamPackets.fetch_add(1, std::memory_order_acq_rel);
        if (hadNonZero) {
            st->upstreamNonZeroFrames.fetch_add(safeFrames, std::memory_order_acq_rel);
        }
    }

    // Stream captured PCM into active session track (strict session-ID & post-Frame-0 isolation!)
    bool appendedToMatchingSession = false;
    if (safeFrames > 0 && m_sessionActive.load(std::memory_order_acquire)) {
        std::shared_ptr<ActiveSessionState> sess;
        {
            std::lock_guard sl(m_sessionMu);
            sess = m_activeSession;
        }
        if (sess && sess->backend == "virtual_wasapi" &&
            sess->cfg.sessionId == pktSessionId &&
            !sess->awaitingRecordingStart.load(std::memory_order_acquire) &&
            sess->totalCandidateSteps.load(std::memory_order_acquire) > 0)
        {
            std::shared_ptr<ActiveSessionTrack> tr;
            {
                std::lock_guard tl(sess->tracksMu);
                auto it = sess->wasapiStreamIdToTrack.find(st->streamId);
                if (it != sess->wasapiStreamIdToTrack.end()) tr = it->second;
            }
            if (tr) {
                std::lock_guard pl(tr->pcmMu);
                if (tr->firstPacketQpcUs == 0) tr->firstPacketQpcUs = nowUs;
                (void)AppendOrderedTrackPcmLocked(
                    *sess, *tr, capturedCopy.empty() ? nullptr : capturedCopy.data(), safeFrames, isSilent || capturedCopy.empty(), nowUs);
                tr->totalFramesReceived += safeFrames;
                tr->upstreamPackets += 1;
                if (hadNonZero) tr->upstreamNonZeroFrames += safeFrames;
                if (suppressHw) tr->speakerSuppressed += safeFrames;
                appendedToMatchingSession = true;
            }
        }
    }

    if (wasVirtual) {
        if (appendedToMatchingSession && safeFrames > 0) {
            std::lock_guard ioLock(st->ioMu);
            // Publish virtualRenderedFrames strictly AFTER AppendOrderedTrackPcmLocked commits PCM to the matching session,
            // establishing a happens-before edge for both DriveReservedCandidateStep and FinalizeSession tail drain!
            if (st->activeSessionId.load(std::memory_order_acquire) == pktSessionId) {
                st->virtualRenderedFrames.fetch_add(safeFrames, std::memory_order_acq_rel);
            }
        }
        st->progressCv.notify_all();
        outHr = S_OK;
        return true;
    }

    if (suppressHw && numFramesWritten > 0) {
        st->speakerSuppressedFrames.fetch_add(numFramesWritten, std::memory_order_acq_rel);
        outHr = origFn ? origFn(rc, numFramesWritten, dwFlags | AUDCLNT_BUFFERFLAGS_SILENT) : E_FAIL;
    } else {
        outHr = origFn ? origFn(rc, numFramesWritten, dwFlags) : E_FAIL;
    }
    st->inFlightHwAtomic.store(false, std::memory_order_release);
    return true;
}

bool DeterministicAudioManager::OnAudioClockGetFrequency(
    IAudioClock* clk, UINT64* pu64Freq, PFN_Clk_GetFrequency origFn, HRESULT& outHr)
{
    auto st = FindStreamByClock(clk);
    if (!st) return false;
    if (!pu64Freq) {
        outHr = E_POINTER;
        return true;
    }
    outHr = origFn ? origFn(clk, pu64Freq) : E_FAIL;
    if (SUCCEEDED(outHr) && *pu64Freq > 0) {
        std::lock_guard clkLock(st->clockMu);
        st->hwClockFreq = *pu64Freq;
    } else if (st->format.sampleRate > 0) {
        *pu64Freq = st->format.sampleRate;
        outHr = S_OK;
    }
    return true;
}

bool DeterministicAudioManager::OnAudioClockGetPosition(
    IAudioClock* clk, UINT64* pu64Pos, UINT64* pu64QpcPos, PFN_Clk_GetPosition origFn, HRESULT& outHr)
{
    auto st = FindStreamByClock(clk);
    if (!st) return false;
    if (!pu64Pos) {
        outHr = E_POINTER;
        return true;
    }

    if (origFn) {
        std::lock_guard clkLock(st->clockMu);
        if (!st->origGetClockPos) st->origGetClockPos = origFn;
    }

    if (st->virtualizedActive.load(std::memory_order_acquire)) {
        bool needInitialHwLatch = false;
        {
            std::lock_guard clkLock(st->clockMu);
            needInitialHwLatch = (!st->virtualClockBaseLatched && origFn != nullptr);
        }
        UINT64 latchedHwPos = 0;
        bool gotLatchedHw = false;
        if (needInitialHwLatch && origFn) {
            gotLatchedHw = SUCCEEDED(origFn(clk, &latchedHwPos, nullptr));
        }

        std::lock_guard clkLock(st->clockMu);
        if (!st->virtualClockBaseLatched) {
            uint64_t mapped = st->lastReturnedPos;
            if (gotLatchedHw) {
                uint64_t cur = latchedHwPos;
                if (st->hasReanchor) {
                    const uint64_t d = (latchedHwPos >= st->reanchorHwBasePos) ? (latchedHwPos - st->reanchorHwBasePos) : 0ull;
                    cur = st->reanchorVirtualPos + d;
                }
                mapped = std::max(mapped, cur);
            }
            st->virtualClockBasePos     = mapped;
            st->virtualClockBaseLatched = true;
        }
        const uint64_t freq = st->hwClockFreq ? st->hwClockFreq : std::max<uint32_t>(1u, st->format.sampleRate);
        const uint64_t rendered = st->virtualRenderedFrames.load(std::memory_order_acquire);
        const uint64_t baseFrm  = st->sessionBaseRenderedFrames.load(std::memory_order_acquire);
        const uint64_t deltaFrm = (rendered >= baseFrm) ? (rendered - baseFrm) : 0ull;
        const uint64_t deltaPos = (st->format.sampleRate > 0)
            ? ComputeScaledClockDelta(deltaFrm, freq, st->format.sampleRate)
            : deltaFrm;
        const uint64_t targetPos = st->virtualClockBasePos + deltaPos;
        const uint64_t monoPos   = std::max(st->lastReturnedPos, targetPos);
        st->lastReturnedPos      = monoPos;
        *pu64Pos = monoPos;
        if (pu64QpcPos) {
            *pu64QpcPos = NowQpcUs() * 10ull; // 100ns units matching WASAPI QPC position convention
        }
        outHr = S_OK;
        return true;
    }

    UINT64 hwPos = 0;
    UINT64 hwQpc = 0;
    outHr = origFn ? origFn(clk, &hwPos, pu64QpcPos ? &hwQpc : nullptr) : E_FAIL;
    if (FAILED(outHr)) return true;

    std::lock_guard clkLock(st->clockMu);
    if (st->needReanchorHwSample) {
        st->reanchorHwBasePos    = hwPos;
        st->hasReanchor          = true;
        st->needReanchorHwSample = false;
    }
    uint64_t outPos = hwPos;
    if (st->hasReanchor) {
        const uint64_t delta = (hwPos >= st->reanchorHwBasePos) ? (hwPos - st->reanchorHwBasePos) : 0ull;
        outPos = st->reanchorVirtualPos + delta;
    }
    outPos = std::max(st->lastReturnedPos, outPos);
    st->lastReturnedPos = outPos;
    *pu64Pos = outPos;
    if (pu64QpcPos) *pu64QpcPos = hwQpc;
    return true;
}

// --- Pure-C POD Audio Provider ABI (Groups 1-4) ---

int32_t DeterministicAudioManager::RegisterProvider(const uecap_audio_provider_desc_t* desc, uint64_t* outProviderId) {
    if (!desc || !outProviderId) return UECAP_AUDIO_ERR_INVALID_ARG;
    *outProviderId = 0;
    if (m_shuttingDown.load(std::memory_order_acquire)) return UECAP_AUDIO_ERR_SHUTTING_DOWN;
    if (desc->struct_size < sizeof(uecap_audio_provider_desc_t) ||
        desc->callbacks.struct_size < sizeof(uecap_audio_provider_callbacks_t))
    {
        return UECAP_AUDIO_ERR_ABI_MISMATCH;
    }
    if ((desc->abi_version >> 16) != UECAP_AUDIO_ABI_VERSION_MAJOR) {
        return UECAP_AUDIO_ERR_ABI_MISMATCH;
    }
    if (!desc->provider_name_utf8 || desc->provider_name_utf8[0] == '\0' ||
        !desc->callbacks.on_session_prepare || !desc->callbacks.on_session_finalize)
    {
        return UECAP_AUDIO_ERR_INVALID_ARG;
    }

    auto entry = std::make_shared<ProviderEntry>();
    entry->providerId = m_nextProviderId.fetch_add(1, std::memory_order_acq_rel);
    entry->name       = desc->provider_name_utf8;
    entry->capFlags   = desc->capability_flags;
    entry->priority   = desc->priority;
    entry->userCtx    = desc->user_ctx;
    entry->cb         = desc->callbacks;

    // Pin provider module refcount safely while registered/active (released ONLY after drain succeeds!)
    const void* pinAddr = desc->provider_module_addr
        ? desc->provider_module_addr
        : reinterpret_cast<const void*>(desc->callbacks.on_session_prepare);
    HMODULE hPin = nullptr;
    if (pinAddr && GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(pinAddr),
            &hPin))
    {
        entry->pinnedModule = hPin;
    }

    {
        std::lock_guard lock(m_providerMu);
        m_providers.push_back(entry);
    }
    *outProviderId = entry->providerId;
    return UECAP_AUDIO_OK;
}

int32_t DeterministicAudioManager::UnregisterProvider(uint64_t providerId, uint32_t drainTimeoutMs) {
    if (providerId == 0) return UECAP_AUDIO_ERR_INVALID_ARG;

    std::shared_ptr<ProviderEntry> target;
    {
        std::lock_guard lock(m_providerMu);
        for (auto it = m_providers.begin(); it != m_providers.end(); ++it) {
            if ((*it)->providerId == providerId) {
                target = *it;
                m_providers.erase(it);
                break;
            }
        }
    }
    if (!target) return UECAP_AUDIO_ERR_NOT_FOUND;

    {
        std::lock_guard cbLock(target->cbMu);
        target->unregistered.store(true, std::memory_order_release);
    }

    // Wait OUTSIDE m_providerMu for all in-flight callbacks to drain!
    bool drained = false;
    {
        std::unique_lock cbLock(target->cbMu);
        drained = target->cbCv.wait_for(
            cbLock,
            std::chrono::milliseconds(drainTimeoutMs),
            [&]() { return target->activeCallbacks.load(std::memory_order_acquire) == 0; });
    }

    if (!drained) {
        // Undrained callback: quarantine provider and keep its HMODULE pinned for process lifetime (zero unload crash)!
        target->quarantined.store(true, std::memory_order_release);
        std::lock_guard lock(m_providerMu);
        m_quarantinedProviders.push_back(target);
        return UECAP_AUDIO_ERR_TIMEOUT;
    }

    if (target->pinnedModule) {
        FreeLibrary(target->pinnedModule);
        target->pinnedModule = nullptr;
    }
    return UECAP_AUDIO_OK;
}

bool DeterministicAudioManager::FlushTrackPreRollToDiskLocked(ActiveSessionState& /*sess*/, ActiveSessionTrack& tr) {
    if (!tr.headTrimLocked || tr.writerFailed) return !tr.writerFailed;

    // 1. Discard remaining head-trim frames from the front of `preRollQueue`
    while (tr.discardedPreRollFrames < tr.trimHeadFrames && !tr.preRollQueue.empty()) {
        auto& front = tr.preRollQueue.front();
        const uint64_t needDrop = tr.trimHeadFrames - tr.discardedPreRollFrames;
        if (front.frames <= needDrop) {
            if (front.discontinuity && !tr.firstDiscontinuityOrderedRecorded) {
                tr.firstDiscontinuityOrderedRecorded = true;
                tr.firstDiscontinuityStep            = front.stepIndex;
                tr.firstDiscontinuitySample          = 0;
            }
            tr.discardedPreRollFrames += front.frames;
            tr.queuedPreRollFrames = (tr.queuedPreRollFrames >= front.frames) ? (tr.queuedPreRollFrames - front.frames) : 0;
            tr.preRollQueue.pop_front();
        } else {
            const uint32_t dropNow = static_cast<uint32_t>(needDrop);
            if (!front.data.empty()) {
                const size_t dropBytes = static_cast<size_t>(dropNow) * tr.format.blockAlign;
                if (dropBytes < front.data.size()) {
                    std::memmove(front.data.data(), front.data.data() + dropBytes, front.data.size() - dropBytes);
                    front.data.resize(front.data.size() - dropBytes);
                } else {
                    front.data.clear();
                }
            }
            front.frames -= dropNow;
            tr.discardedPreRollFrames += dropNow;
            tr.queuedPreRollFrames = (tr.queuedPreRollFrames >= dropNow) ? (tr.queuedPreRollFrames - dropNow) : 0;
            break;
        }
    }

    if (tr.preRollQueue.empty()) {
        return true;
    }

    // 2. Drain any leading zero-frame discontinuity markers before opening the WAV lazily
    while (!tr.preRollQueue.empty() && tr.preRollQueue.front().frames == 0) {
        auto chunk = std::move(tr.preRollQueue.front());
        tr.preRollQueue.pop_front();
        if (chunk.discontinuity && !tr.firstDiscontinuityOrderedRecorded) {
            tr.firstDiscontinuityOrderedRecorded = true;
            tr.firstDiscontinuityStep            = chunk.stepIndex;
            tr.firstDiscontinuitySample          = tr.writer.GetMetrics().framesWritten;
        }
    }
    if (tr.preRollQueue.empty()) {
        return true;
    }

    // 3. Open streaming WAV file lazily once real post-pre-roll frames arrive
    if (!tr.writerOpened) {
        if (!tr.writer.Open(tr.streamingWavPath, tr.format, tr.writerErr)) {
            tr.writerFailed = true;
            tr.preRollQueue.clear();
            tr.queuedPreRollFrames = 0;
            return false;
        }
        tr.writerOpened = true;
    }

    // 4. Stream all post-pre-roll chunks directly to disk and free memory immediately
    while (!tr.preRollQueue.empty()) {
        auto chunk = std::move(tr.preRollQueue.front());
        tr.preRollQueue.pop_front();
        tr.queuedPreRollFrames = (tr.queuedPreRollFrames >= chunk.frames) ? (tr.queuedPreRollFrames - chunk.frames) : 0;
        if (chunk.discontinuity && !tr.firstDiscontinuityOrderedRecorded) {
            tr.firstDiscontinuityOrderedRecorded = true;
            tr.firstDiscontinuityStep            = chunk.stepIndex;
            tr.firstDiscontinuitySample          = tr.writer.GetMetrics().framesWritten;
        }
        if (chunk.frames == 0) continue;
        const void* ptr = (!chunk.isSilent && !chunk.data.empty()) ? chunk.data.data() : nullptr;
        if (!tr.writer.WriteFrames(ptr, chunk.frames, chunk.isSilent || !ptr, chunk.qpcUs, tr.writerErr)) {
            tr.writerFailed = true;
            tr.preRollQueue.clear();
            tr.queuedPreRollFrames = 0;
            return false;
        }
    }
    return true;
}

bool DeterministicAudioManager::AppendOrderedTrackPcmLocked(
    ActiveSessionState& sess,
    ActiveSessionTrack& tr,
    const uint8_t*      data,
    uint32_t            frames,
    bool                isSilent,
    uint64_t            qpcUs,
    bool                discontinuity,
    uint64_t            stepIndex)
{
    if (tr.writerFailed) return false;
    if (frames == 0 && !discontinuity) return true;

    if (!tr.headTrimLocked) {
        // Bounded pre-roll eviction: discard frames already proven to belong to skipped/excluded pre-roll steps!
        const uint64_t confirmedPreSteps = sess.preRollStepsCount.load(std::memory_order_acquire);
        const uint64_t confirmedTrim = (confirmedPreSteps > tr.startStep)
            ? ComputeRationalSampleTarget(confirmedPreSteps - tr.startStep, tr.format.sampleRate, sess.fpsNum, sess.fpsDen)
            : 0ull;
        while (tr.discardedPreRollFrames < confirmedTrim && !tr.preRollQueue.empty()) {
            auto& front = tr.preRollQueue.front();
            const uint64_t needDrop = confirmedTrim - tr.discardedPreRollFrames;
            if (front.frames <= needDrop) {
                if (front.discontinuity && !tr.firstDiscontinuityOrderedRecorded) {
                    tr.firstDiscontinuityOrderedRecorded = true;
                    tr.firstDiscontinuityStep            = front.stepIndex;
                    tr.firstDiscontinuitySample          = 0;
                }
                tr.discardedPreRollFrames += front.frames;
                tr.queuedPreRollFrames = (tr.queuedPreRollFrames >= front.frames) ? (tr.queuedPreRollFrames - front.frames) : 0;
                tr.preRollQueue.pop_front();
            } else {
                const uint32_t dropNow = static_cast<uint32_t>(needDrop);
                if (!front.data.empty()) {
                    const size_t dropBytes = static_cast<size_t>(dropNow) * tr.format.blockAlign;
                    if (dropBytes < front.data.size()) {
                        std::memmove(front.data.data(), front.data.data() + dropBytes, front.data.size() - dropBytes);
                        front.data.resize(front.data.size() - dropBytes);
                    } else {
                        front.data.clear();
                    }
                }
                front.frames -= dropNow;
                tr.discardedPreRollFrames += dropNow;
                tr.queuedPreRollFrames = (tr.queuedPreRollFrames >= dropNow) ? (tr.queuedPreRollFrames - dropNow) : 0;
                break;
            }
        }

        // Also enforce a hard 5-second safety cap on uncommitted pre-roll buffer memory
        const uint64_t maxPreRollFrames = static_cast<uint64_t>(std::max<uint32_t>(tr.format.sampleRate, 48000u)) * 5ull;
        while (tr.queuedPreRollFrames + frames > maxPreRollFrames && !tr.preRollQueue.empty()) {
            auto& front = tr.preRollQueue.front();
            if (front.discontinuity && !tr.firstDiscontinuityOrderedRecorded) {
                tr.firstDiscontinuityOrderedRecorded = true;
                tr.firstDiscontinuityStep            = front.stepIndex;
                tr.firstDiscontinuitySample          = 0;
            }
            tr.discardedPreRollFrames += front.frames;
            tr.queuedPreRollFrames = (tr.queuedPreRollFrames >= front.frames) ? (tr.queuedPreRollFrames - front.frames) : 0;
            tr.preRollQueue.pop_front();
        }

        ActiveSessionTrack::PreRollChunk chunk{};
        chunk.frames        = frames;
        chunk.isSilent      = isSilent || !data;
        chunk.qpcUs         = qpcUs;
        chunk.discontinuity = discontinuity;
        chunk.stepIndex     = stepIndex;
        if (!chunk.isSilent) {
            const size_t bytes = static_cast<size_t>(frames) * tr.format.blockAlign;
            chunk.data.assign(data, data + bytes);
        }
        tr.queuedPreRollFrames += frames;
        tr.preRollQueue.push_back(std::move(chunk));
        return true;
    }

    // Head trim is already locked: flush any leftover pre-roll first, trim residual head frames, then stream directly!
    if (!tr.preRollQueue.empty()) {
        if (!FlushTrackPreRollToDiskLocked(sess, tr)) return false;
    }

    uint32_t offsetFrames = 0;
    if (tr.discardedPreRollFrames < tr.trimHeadFrames) {
        const uint64_t remTrim = tr.trimHeadFrames - tr.discardedPreRollFrames;
        if (frames <= remTrim) {
            if (discontinuity && !tr.firstDiscontinuityOrderedRecorded) {
                tr.firstDiscontinuityOrderedRecorded = true;
                tr.firstDiscontinuityStep            = stepIndex;
                tr.firstDiscontinuitySample          = 0;
            }
            tr.discardedPreRollFrames += frames;
            return true;
        }
        offsetFrames = static_cast<uint32_t>(remTrim);
        tr.discardedPreRollFrames += offsetFrames;
    }

    const uint32_t writeFrames = frames - offsetFrames;
    if (writeFrames == 0) {
        if (discontinuity && !tr.firstDiscontinuityOrderedRecorded) {
            tr.firstDiscontinuityOrderedRecorded = true;
            tr.firstDiscontinuityStep            = stepIndex;
            tr.firstDiscontinuitySample          = tr.writer.GetMetrics().framesWritten;
        }
        return true;
    }

    if (!tr.writerOpened) {
        if (!tr.writer.Open(tr.streamingWavPath, tr.format, tr.writerErr)) {
            tr.writerFailed = true;
            return false;
        }
        tr.writerOpened = true;
    }
    if (discontinuity && !tr.firstDiscontinuityOrderedRecorded) {
        tr.firstDiscontinuityOrderedRecorded = true;
        tr.firstDiscontinuityStep            = stepIndex;
        tr.firstDiscontinuitySample          = tr.writer.GetMetrics().framesWritten;
    }
    const uint8_t* ptr = (!isSilent && data) ? (data + static_cast<size_t>(offsetFrames) * tr.format.blockAlign) : nullptr;
    if (!tr.writer.WriteFrames(ptr, writeFrames, isSilent || !ptr, qpcUs, tr.writerErr)) {
        tr.writerFailed = true;
        return false;
    }
    return true;
}

void DeterministicAudioManager::FlushProviderReorderWindowLocked(
    ActiveSessionState& sess,
    ActiveSessionTrack& tr,
    uint64_t            latestStepHint,
    bool                flushRemainderOnStop)
{
    // Sliding seal horizon (at least 16 steps and strictly beyond `effectiveLookahead`) lets same-step
    // multi-packet submissions (both in-order and interleaved with out-of-order neighbors) accumulate
    // in `stepReorderMap[step]` before sealing and advancing `minOpenStep`.
    const uint64_t sealHorizon = std::max<uint64_t>(16ull, static_cast<uint64_t>(sess.effectiveLookahead) + 4ull);
    if (!flushRemainderOnStop) {
        if (latestStepHint == UINT64_MAX || latestStepHint < tr.minOpenStep + sealHorizon) {
            return;
        }
        const uint64_t sealEnd = latestStepHint - sealHorizon;
        while (tr.minOpenStep <= sealEnd) {
            auto it = tr.stepReorderMap.find(tr.minOpenStep);
            if (it == tr.stepReorderMap.end()) {
                tr.stepOrderError = true;
                ++tr.minOpenStep;
                continue;
            }
            for (const auto& chunk : it->second) {
                const uint8_t* ptr = (!chunk.isSilent && !chunk.data.empty()) ? chunk.data.data() : nullptr;
                (void)AppendOrderedTrackPcmLocked(sess, tr, ptr, chunk.frames, chunk.isSilent, chunk.qpcUs, chunk.discontinuity, chunk.stepIndex);
            }
            tr.stepReorderMap.erase(it);
            ++tr.minOpenStep;
        }
        return;
    }

    if (tr.stepReorderMap.empty()) {
        return;
    }
    for (auto it = tr.stepReorderMap.begin(); it != tr.stepReorderMap.end(); ++it) {
        if (it->first > tr.minOpenStep) {
            // Missing intermediate step detected -> flag step order gap so Tier 1 is refused, then drain in ascending order!
            tr.stepOrderError = true;
        }
        for (const auto& chunk : it->second) {
            const uint8_t* ptr = (!chunk.isSilent && !chunk.data.empty()) ? chunk.data.data() : nullptr;
            (void)AppendOrderedTrackPcmLocked(sess, tr, ptr, chunk.frames, chunk.isSilent, chunk.qpcUs, chunk.discontinuity, chunk.stepIndex);
        }
        tr.minOpenStep = it->first + 1;
    }
    tr.stepReorderMap.clear();
}

void DeterministicAudioManager::AdvanceProviderVerificationWatermarkLocked(ActiveSessionState& sess, bool sealAllPending) {
    bool     hasOpenTaggedTrack      = false;
    bool     hasOpenNonUntaggedTrack = false;
    bool     hasOpenUntaggedTrack    = false;
    uint64_t minContig               = UINT64_MAX;
    uint64_t minVerified             = UINT64_MAX;
    constexpr size_t kMaxPendingProofEntries = 4096u;
    const uint64_t sealHorizon = std::max<uint64_t>(16ull, static_cast<uint64_t>(sess.effectiveLookahead) + 4ull);

    for (const auto& tr : sess.providerTracksForStepMu) {
        if (!tr) continue;
        // Stage 2c backpressure cursor advances on any packet arrival for a step so chunk-quantum
        // Tier-2 providers (e.g. 960/960/480) never trigger spurious Stage 2c timeouts.
        while (tr->submittedSteps.find(tr->contiguousSubmittedCursor) != tr->submittedSteps.end()) {
            ++tr->contiguousSubmittedCursor;
        }
        while (true) {
            const uint64_t s = tr->verifiedStepCursor;
            auto itSub = tr->submittedSteps.find(s);
            auto itExp = sess.stepToBindToken.find(s);
            auto itSeq = sess.stepToExpectedSourceSeq.find(s);
            auto itBnd = sess.providerBoundSteps.find(s);
            if (itSub == tr->submittedSteps.end() ||
                itExp == sess.stepToBindToken.end() ||
                itSeq == sess.stepToExpectedSourceSeq.end() ||
                itBnd == sess.providerBoundSteps.end())
            {
                break;
            }
            const uint64_t relStep = (s >= tr->startStep) ? (s - tr->startStep) : 0ull;
            const uint64_t expectedStepFrames =
                ComputeRationalSampleTarget(relStep + 1ull, tr->format.sampleRate, sess.fpsNum, sess.fpsDen) -
                ComputeRationalSampleTarget(relStep,        tr->format.sampleRate, sess.fpsNum, sess.fpsDen);
            if (itSub->second.frames < expectedStepFrames) {
                const bool stepSealedByHorizon = (tr->contiguousSubmittedCursor > s + sealHorizon);
                if (!sealAllPending && !stepSealedByHorizon) {
                    // Additional packets for step `s` (e.g. 400 + 400 = 800) may still arrive within the open horizon.
                    break;
                }
                tr->stepProofMismatch        = true;
                tr->stepSampleBudgetMismatch = true;
            } else if (itSub->second.frames > expectedStepFrames) {
                tr->stepProofMismatch        = true;
                tr->stepSampleBudgetMismatch = true;
            }
            if (!itSub->second.hasToken ||
                itSub->second.token != itExp->second ||
                itBnd->second.token != itExp->second ||
                itBnd->second.sourceSeq != itSeq->second)
            {
                tr->stepProofMismatch = true;
            }
            tr->submittedSteps.erase(itSub);
            ++tr->verifiedStepCursor;
            if (tr->contiguousSubmittedCursor < tr->verifiedStepCursor) {
                tr->contiguousSubmittedCursor = tr->verifiedStepCursor;
            }
        }
        if (tr->submittedSteps.size() > kMaxPendingProofEntries) {
            sess.stepProofOverflow = true;
            tr->submittedSteps.erase(tr->submittedSteps.begin());
        }
        if (!tr->closedMidSession.load(std::memory_order_acquire)) {
            if (tr->sawUntaggedPacket) {
                hasOpenUntaggedTrack = true;
            } else {
                // Keep `minVerified` across all open non-untagged tracks (including not-yet-classified tracks)
                // so a multi-track tagged provider whose 2nd tagged track lags by a few ms never loses step 0 proof!
                hasOpenNonUntaggedTrack = true;
                minVerified             = std::min(minVerified, tr->verifiedStepCursor);
                // Stage 2c `minContig` only tracks streams that have actually claimed step-tagged submission,
                // preventing late-arriving `UINT64_MAX` continuous companion tracks from stalling primary Stage 2c!
                if (tr->sawTaggedPacket) {
                    hasOpenTaggedTrack = true;
                    minContig          = std::min(minContig, tr->contiguousSubmittedCursor);
                }
            }
        }
    }

    if (hasOpenTaggedTrack) {
        if (minContig > sess.contiguousProviderStep) {
            sess.contiguousProviderStep = minContig;
        }
    } else if (!hasOpenNonUntaggedTrack && hasOpenUntaggedTrack) {
        if (sess.dispatchedProviderSteps > sess.contiguousProviderStep) {
            sess.contiguousProviderStep = sess.dispatchedProviderSteps;
        }
    }

    if (hasOpenNonUntaggedTrack) {
        while (sess.retiredStepFloor < minVerified) {
            sess.stepToBindToken.erase(sess.retiredStepFloor);
            sess.stepToExpectedSourceSeq.erase(sess.retiredStepFloor);
            sess.providerBoundSteps.erase(sess.retiredStepFloor);
            ++sess.retiredStepFloor;
        }
    } else if (hasOpenUntaggedTrack) {
        while (sess.retiredStepFloor < sess.dispatchedProviderSteps) {
            sess.stepToBindToken.erase(sess.retiredStepFloor);
            sess.stepToExpectedSourceSeq.erase(sess.retiredStepFloor);
            sess.providerBoundSteps.erase(sess.retiredStepFloor);
            ++sess.retiredStepFloor;
        }
    }

    // Hard O(1) bound even for untagged or non-binding providers so step maps never grow with duration!
    while (sess.stepToBindToken.size() > kMaxPendingProofEntries) {
        sess.stepProofOverflow = true;
        if (sess.stepToBindToken.erase(sess.retiredStepFloor) == 0) {
            sess.stepToBindToken.erase(sess.stepToBindToken.begin());
        }
        sess.stepToExpectedSourceSeq.erase(sess.retiredStepFloor);
        sess.providerBoundSteps.erase(sess.retiredStepFloor);
        ++sess.retiredStepFloor;
    }
    while (sess.stepToExpectedSourceSeq.size() > kMaxPendingProofEntries) {
        sess.stepProofOverflow = true;
        sess.stepToExpectedSourceSeq.erase(sess.stepToExpectedSourceSeq.begin());
    }
    while (sess.providerBoundSteps.size() > kMaxPendingProofEntries) {
        sess.stepProofOverflow = true;
        sess.providerBoundSteps.erase(sess.providerBoundSteps.begin());
    }
}

int32_t DeterministicAudioManager::OpenProviderStream(
    uint64_t providerId, uint64_t sessionId, const uecap_audio_stream_format_t* fmt, uint64_t* outStreamHandle)
{
    if (!fmt || !outStreamHandle || providerId == 0 || sessionId == 0) return UECAP_AUDIO_ERR_INVALID_ARG;
    *outStreamHandle = 0;

    AudioPcmFormat parsed{};
    std::string fmtErr;
    if (!AudioPcmFormat::FromAbiFormat(*fmt, parsed, fmtErr)) {
        return UECAP_AUDIO_ERR_UNSUPPORTED_FORMAT;
    }

    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        sess = m_activeSession;
    }
    if (!sess || sess->cfg.sessionId != sessionId || !sess->provider || sess->provider->providerId != providerId) {
        return UECAP_AUDIO_ERR_STALE_GENERATION;
    }

    auto tr = std::make_shared<ActiveSessionTrack>();
    tr->streamId                  = m_nextStreamId.fetch_add(1, std::memory_order_acq_rel);
    tr->formatGeneration          = fmt->format_generation ? fmt->format_generation : 1u;
    tr->isUpstreamBus             = (fmt->is_upstream_bus != 0);
    tr->formatProven              = sess->providerFormatProven;
    tr->format                    = parsed;
    tr->startStep                 = sess->totalCandidateSteps.load(std::memory_order_acquire);
    tr->minOpenStep               = tr->startStep;
    tr->contiguousSubmittedCursor = tr->startStep;
    tr->verifiedStepCursor        = tr->startStep;
    if (fmt->stream_role[0] != '\0') {
        size_t len = 0;
        while (len < sizeof(fmt->stream_role) && fmt->stream_role[len] != '\0') ++len;
        tr->role.assign(fmt->stream_role, len);
    }
    {
        std::lock_guard stl(sess->stepMu);
        if (sess->firstCommittedSet && tr->startStep >= sess->firstCommittedStepOrdinal) {
            tr->trimHeadFrames = 0;
            tr->headTrimLocked = true;
        }
        sess->providerTracksForStepMu.push_back(tr);
    }

    std::lock_guard tl(sess->tracksMu);
    tr->providerStreamHandle = sess->nextProviderStreamHandle++;
    tr->segmentIndex         = static_cast<uint32_t>(sess->tracks.size());
    tr->streamingWavPath     = BuildStreamingTrackTempPath(
        sess->cfg.audioWavPath, sess->cfg.sessionId, tr->streamId, tr->segmentIndex);
    sess->tracks.push_back(tr);
    sess->providerHandleToTrack[tr->providerStreamHandle] = tr;
    *outStreamHandle = tr->providerStreamHandle;
    return UECAP_AUDIO_OK;
}

int32_t DeterministicAudioManager::CloseProviderStream(uint64_t providerId, uint64_t sessionId, uint64_t streamHandle) {
    if (providerId == 0 || sessionId == 0 || streamHandle == 0) return UECAP_AUDIO_ERR_INVALID_ARG;
    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        sess = m_activeSession;
    }
    if (!sess || sess->cfg.sessionId != sessionId || !sess->provider || sess->provider->providerId != providerId) {
        return UECAP_AUDIO_ERR_STALE_GENERATION;
    }
    std::shared_ptr<ActiveSessionTrack> tr;
    {
        std::lock_guard tl(sess->tracksMu);
        auto it = sess->providerHandleToTrack.find(streamHandle);
        if (it == sess->providerHandleToTrack.end() || !it->second) return UECAP_AUDIO_ERR_NOT_FOUND;
        tr = it->second;
    }
    {
        std::lock_guard pl(tr->pcmMu);
        FlushProviderReorderWindowLocked(*sess, *tr, UINT64_MAX, true);
        tr->closedMidSession.store(true, std::memory_order_release);
        tr->endStep = sess->totalCandidateSteps.load(std::memory_order_acquire);
    }
    {
        std::lock_guard stl(sess->stepMu);
        AdvanceProviderVerificationWatermarkLocked(*sess);
        sess->stepCv.notify_all();
    }
    return UECAP_AUDIO_OK;
}

int32_t DeterministicAudioManager::BindProviderStepFrame(
    uint64_t providerId, uint64_t sessionId, uint64_t stepIndex, uint64_t sourceSeq, uint64_t frameBindToken)
{
    if (providerId == 0 || sessionId == 0 || frameBindToken == 0) return UECAP_AUDIO_ERR_INVALID_ARG;
    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        sess = m_activeSession;
    }
    if (!sess || sess->cfg.sessionId != sessionId || !sess->provider || sess->provider->providerId != providerId) {
        return UECAP_AUDIO_ERR_STALE_GENERATION;
    }
    std::lock_guard stl(sess->stepMu);
    if (stepIndex >= sess->retiredStepFloor) {
        sess->providerBoundSteps[stepIndex] = ActiveSessionState::BoundStepProof{ frameBindToken, sourceSeq };
    }
    AdvanceProviderVerificationWatermarkLocked(*sess);
    return UECAP_AUDIO_OK;
}

int32_t DeterministicAudioManager::SubmitProviderPcm(uint64_t providerId, const uecap_audio_pcm_packet_t* pkt) {
    if (!pkt || providerId == 0) return UECAP_AUDIO_ERR_INVALID_ARG;
    if (pkt->struct_size < sizeof(uecap_audio_pcm_packet_t)) return UECAP_AUDIO_ERR_ABI_MISMATCH;

    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        sess = m_activeSession;
    }
    if (!sess || sess->cfg.sessionId != pkt->session_id || !sess->provider || sess->provider->providerId != providerId) {
        return UECAP_AUDIO_ERR_STALE_GENERATION;
    }

    std::shared_ptr<ActiveSessionTrack> tr;
    {
        std::lock_guard tl(sess->tracksMu);
        auto it = sess->providerHandleToTrack.find(pkt->stream_handle);
        if (it != sess->providerHandleToTrack.end()) tr = it->second;
    }
    if (!tr || tr->formatGeneration != pkt->format_generation) {
        return UECAP_AUDIO_ERR_STALE_GENERATION;
    }
    if (tr->closedMidSession.load(std::memory_order_acquire)) {
        return UECAP_AUDIO_ERR_STATE_CONFLICT;
    }

    const size_t expectedBytes = static_cast<size_t>(pkt->frame_count) * tr->format.blockAlign;
    const bool isSilent = (pkt->packet_flags & UECAP_AUDIO_PKT_FLAG_SILENT) != 0;
    if (!isSilent && expectedBytes > 0 && (!pkt->pcm_data || pkt->byte_size < expectedBytes)) {
        return UECAP_AUDIO_ERR_INVALID_ARG;
    }

    const uint64_t qpc = pkt->qpc_us ? pkt->qpc_us : NowQpcUs();
    const bool hadNonZero = (!isSilent && pkt->pcm_data && pkt->frame_count > 0)
        ? CheckBufferNonZero(static_cast<const uint8_t*>(pkt->pcm_data), pkt->frame_count, tr->format)
        : false;

    {
        std::lock_guard pl(tr->pcmMu);
        if (tr->closedMidSession.load(std::memory_order_acquire)) {
            return UECAP_AUDIO_ERR_STATE_CONFLICT;
        }
        if (tr->firstPacketQpcUs == 0) tr->firstPacketQpcUs = qpc;

        const bool pktDiscont = (pkt->packet_flags & UECAP_AUDIO_PKT_FLAG_DISCONTINUITY) != 0;
        if (pkt->step_index != UINT64_MAX) {
            constexpr uint64_t kMaxReorderWindowSteps = 64ull;
            if (pkt->step_index < tr->minOpenStep ||
                (pkt->step_index - tr->minOpenStep) >= kMaxReorderWindowSteps)
            {
                tr->stepOrderError = true;
                return UECAP_AUDIO_ERR_STATE_CONFLICT;
            }
            ActiveSessionTrack::PreRollChunk chunk{};
            chunk.frames        = pkt->frame_count;
            chunk.isSilent      = isSilent || !pkt->pcm_data;
            chunk.qpcUs         = qpc;
            chunk.discontinuity = pktDiscont;
            chunk.stepIndex     = pkt->step_index;
            if (!chunk.isSilent && expectedBytes > 0) {
                const auto* p = static_cast<const uint8_t*>(pkt->pcm_data);
                chunk.data.assign(p, p + expectedBytes);
            }
            tr->stepReorderMap[pkt->step_index].push_back(std::move(chunk));
            FlushProviderReorderWindowLocked(*sess, *tr, pkt->step_index, false);
        } else {
            const uint8_t* ptr = (!isSilent && pkt->pcm_data) ? static_cast<const uint8_t*>(pkt->pcm_data) : nullptr;
            (void)AppendOrderedTrackPcmLocked(*sess, *tr, ptr, pkt->frame_count, isSilent || !ptr, qpc, pktDiscont, UINT64_MAX);
        }

        tr->totalFramesReceived += pkt->frame_count;
        tr->upstreamPackets += 1;
        if (hadNonZero) tr->upstreamNonZeroFrames += pkt->frame_count;
        if (sess->providerSpeakerSuppressed) tr->speakerSuppressed += pkt->frame_count;
        if (pktDiscont) {
            tr->discontinuityFlagged = true;
            tr->discontinuityCount += 1;
        }
        if ((pkt->packet_flags & UECAP_AUDIO_PKT_FLAG_UPSTREAM_MUTED) != 0) tr->upstreamMutedFlagged = true;
    }

    {
        std::lock_guard stl(sess->stepMu);
        if (pkt->step_index == UINT64_MAX) {
            tr->sawUntaggedPacket = true;
        } else {
            tr->sawTaggedPacket = true;
            if (pkt->step_index < tr->verifiedStepCursor) {
                if (pkt->frame_count > 0 ||
                    pkt->frame_bind_token != MakeExpectedStepBindToken(sess->cfg.sessionId, pkt->step_index))
                {
                    tr->stepProofMismatch = true;
                    if (pkt->frame_count > 0) tr->stepSampleBudgetMismatch = true;
                }
            } else {
                auto& acc = tr->submittedSteps[pkt->step_index];
                if (!acc.hasToken) {
                    acc.hasToken = true;
                    acc.token    = pkt->frame_bind_token;
                } else if (acc.token != pkt->frame_bind_token) {
                    tr->stepProofMismatch = true;
                }
                acc.frames += pkt->frame_count;
            }
        }
        AdvanceProviderVerificationWatermarkLocked(*sess, false);
        sess->stepCv.notify_all();
    }
    return UECAP_AUDIO_OK;
}

bool DeterministicAudioManager::HasRegisteredProvider() const {
    std::lock_guard lock(m_providerMu);
    return !m_providers.empty();
}

uint32_t DeterministicAudioManager::GetQuarantinedProviderCount() const {
    std::lock_guard lock(m_providerMu);
    return static_cast<uint32_t>(m_quarantinedProviders.size());
}

// --- Video Session Lifecycle Coordination ---

bool DeterministicAudioManager::BeginSession(const DetAudioSessionConfig& cfg, std::string& outErr) {
    outErr.clear();
    if (m_shuttingDown.load(std::memory_order_acquire)) {
        outErr = "audio_manager_shutting_down";
        return false;
    }
    if (m_sessionActive.load(std::memory_order_acquire)) {
        outErr = "deterministic_audio_session_already_active";
        return false;
    }
    if (!IsSupportedExplicitMixChannels(cfg.mixChannels)) {
        outErr = "unsupported_audio_mix_channels: supported layouts are 1, 2, 4, 6, 8 (or 0 for default 2)";
        return false;
    }

    auto sess = std::make_shared<ActiveSessionState>();
    sess->cfg = cfg;
    if (cfg.fpsNum > 0u && cfg.fpsDen > 0u) {
        sess->fpsNum = cfg.fpsNum;
        sess->fpsDen = cfg.fpsDen;
    } else {
        FpsDoubleToRational(cfg.fps, sess->fpsNum, sess->fpsDen);
    }
    sess->startQpcUs        = NowQpcUs();
    sess->effectiveLookahead = std::clamp(cfg.maxStepLookahead, 1u, 32u);

    // 1. Check registered external C-ABI audio providers first (sorted by highest priority, invoked OUTSIDE locks!)
    std::vector<std::shared_ptr<ProviderEntry>> candidates;
    {
        std::lock_guard lock(m_providerMu);
        candidates = m_providers;
    }
    std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
        return a->priority > b->priority;
    });

    // Expose session pointer early so provider `on_session_prepare` can call `uecap_audio_open_stream`!
    {
        std::lock_guard sl(m_sessionMu);
        m_activeSession = sess;
    }

    for (auto& prov : candidates) {
        if (!prov || !prov->TryEnterCallback()) continue;
        sess->provider = prov;
        sess->backend  = "c_abi_provider";

        uecap_audio_session_params_t params{};
        params.struct_size              = sizeof(params);
        params.session_id               = cfg.sessionId;
        params.fps_num                  = sess->fpsNum;
        params.fps_den                  = sess->fpsDen;
        params.requested_max_tier       = MaxTierFromString(cfg.audioMaxTier);
        params.suppress_speakers        = cfg.suppressSpeakers ? 1u : 0u;
        params.max_step_lookahead       = sess->effectiveLookahead;
        params.step_progress_timeout_ms = cfg.stepProgressTimeoutMs;

        uecap_audio_session_plan_t plan{};
        plan.struct_size = sizeof(plan);

        int32_t rc = UECAP_AUDIO_ERR_INVALID_ARG;
        {
            ScopedProviderCallbackTls tlsGuard;
            rc = prov->cb.on_session_prepare(prov->userCtx, &params, &plan);
        }
        prov->LeaveCallback();

        if (rc == UECAP_AUDIO_OK && plan.accepted != 0) {
            sess->providerFormatProven      = (plan.format_proven != 0);
            sess->providerSpeakerSuppressed = (plan.speaker_suppressed != 0);
            {
                std::lock_guard tl(sess->tracksMu);
                for (auto& tr : sess->tracks) {
                    if (tr) tr->formatProven = sess->providerFormatProven;
                }
            }
            if (plan.max_step_lookahead > 0) {
                sess->effectiveLookahead = std::clamp(plan.max_step_lookahead, 1u, 32u);
            }
            m_sessionActive.store(true, std::memory_order_release);
            return true;
        }
        if (plan.reject_reason[0] != '\0') {
            sess->providerRejectReason = plan.reject_reason;
        }
        sess->provider.reset();
        {
            std::lock_guard tl(sess->tracksMu);
            for (auto& tr : sess->tracks) {
                if (tr && tr->writer.IsOpen()) {
                    tr->writer.AbortAndClose();
                    DeleteFileW(tr->streamingWavPath.c_str());
                }
            }
            sess->tracks.clear();
            sess->providerHandleToTrack.clear();
        }
        {
            std::lock_guard stl(sess->stepMu);
            sess->providerTracksForStepMu.clear();
        }
    }

    // 2. No external C-ABI provider claimed the session -> bind ONLY actively started eRender WASAPI streams!
    std::vector<std::shared_ptr<TrackedRenderStream>> liveStreams;
    AcquireSRWLockShared(&m_ledgerLock);
    for (const auto& kv : m_clientMap) {
        if (kv.second &&
            kv.second->alive.load(std::memory_order_acquire) &&
            kv.second->started.load(std::memory_order_acquire))
        {
            liveStreams.push_back(kv.second);
        }
    }
    ReleaseSRWLockShared(&m_ledgerLock);

    std::sort(liveStreams.begin(), liveStreams.end(), [](const auto& a, const auto& b) {
        return a->streamId < b->streamId;
    });

    if (liveStreams.empty()) {
        if (cfg.allowVideoOnlyOnUnavailable) {
            sess->backend = "video_only";
            m_sessionActive.store(true, std::memory_order_release);
            return true;
        }
        {
            std::lock_guard sl(m_sessionMu);
            m_activeSession.reset();
        }
        outErr = (EarlyObserver::Instance().GetAudioObserverMode() == AudioObserverMode::UnprovenLateAttach)
            ? "no_active_render_stream_unproven_late_attach"
            : "no_active_render_stream_observed";
        return false;
    }

    sess->backend = "virtual_wasapi";
    uint32_t virtCount = 0;
    for (auto& ws : liveStreams) {
        if (!ws->virtualizable) {
            sess->hasNonVirtualizableStream = true;
            sess->nonVirtualizableReason    = ws->rejectReason.empty() ? "stream_not_virtualizable" : ws->rejectReason;
            continue;
        }
        auto tr = std::make_shared<ActiveSessionTrack>();
        tr->streamId         = ws->streamId;
        tr->formatGeneration = ws->formatGeneration;
        tr->segmentIndex     = 0;
        tr->role             = (virtCount == 0) ? "master" : ("render_" + std::to_string(virtCount));
        tr->formatProven     = (EarlyObserver::Instance().GetAudioObserverMode() == AudioObserverMode::EarlyWasapiObserved);
        tr->format           = ws->format;
        tr->wasapiStream     = ws;
        tr->startStep        = 0;
        tr->minOpenStep      = 0;
        tr->streamingWavPath = BuildStreamingTrackTempPath(cfg.audioWavPath, cfg.sessionId, tr->streamId, 0u);

        {
            std::lock_guard tl(sess->tracksMu);
            sess->tracks.push_back(tr);
            sess->wasapiStreamIdToTrack[ws->streamId] = tr;
        }
        ++virtCount;
    }

    if (virtCount == 0) {
        {
            std::lock_guard sl(m_sessionMu);
            m_activeSession.reset();
        }
        outErr = sess->nonVirtualizableReason.empty()
            ? "no_virtualizable_render_stream"
            : sess->nonVirtualizableReason;
        return false;
    }

    if (sess->hasNonVirtualizableStream && MaxTierFromString(cfg.audioMaxTier) == 1u) {
        {
            std::lock_guard sl(m_sessionMu);
            m_activeSession.reset();
        }
        outErr = "tier1_rejected_non_virtualizable_stream: " + sess->nonVirtualizableReason;
        return false;
    }

    // Enforce session-level speaker suppression BEFORE arming individual streams so pre-`Start()` pre-fills on
    // stopped/restarting/replacement streams during `Starting` or `Recording` cannot leak audible PCM to speakers!
    m_activeSessionSuppressSpeakers.store(cfg.suppressSpeakers, std::memory_order_release);

    // When starting in `Starting` state (engine/camera/HDR handshake pending), keep WASAPI running in
    // pass-through drain mode (silenced if `suppressSpeakers`) so stale pre-start / previous-session buffers
    // flush out of XAudio2 before `ActivateSessionVirtualization` arms virtual lockstep at `Starting -> Recording`!
    if (cfg.startsInStartingState) {
        sess->awaitingRecordingStart.store(true, std::memory_order_release);
        for (auto& ws : liveStreams) {
            if (!ws->virtualizable) continue;
            ws->suppressSpeakersActive.store(cfg.suppressSpeakers, std::memory_order_release);
        }
    } else {
        sess->awaitingRecordingStart.store(false, std::memory_order_release);
        // Arm virtual deterministic propulsion & latch baseline IAudioClock position on all active virtualizable streams!
        for (auto& ws : liveStreams) {
            if (!ws->virtualizable) continue;
            ActivateStreamVirtualization(*ws, cfg.sessionId, cfg.suppressSpeakers);
        }
    }

    m_sessionActive.store(true, std::memory_order_release);
    return true;
}

void DeterministicAudioManager::ActivateSessionVirtualization(uint64_t sessionId) {
    if (sessionId == 0 || !m_sessionActive.load(std::memory_order_acquire)) return;
    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        sess = m_activeSession;
    }
    if (!sess || sess->cfg.sessionId != sessionId || sess->backend != "virtual_wasapi") {
        return;
    }
    std::lock_guard vl(sess->virtualizeMu);
    if (sess->stopping.load(std::memory_order_acquire) ||
        sess->cancelRequested.load(std::memory_order_acquire) ||
        !sess->awaitingRecordingStart.load(std::memory_order_acquire))
    {
        return;
    }
    sess->awaitingRecordingStart.store(false, std::memory_order_release);
    std::vector<std::shared_ptr<ActiveSessionTrack>> tracksSnap;
    {
        std::lock_guard tl(sess->tracksMu);
        tracksSnap = sess->tracks;
    }
    for (auto& tr : tracksSnap) {
        if (!tr || !tr->wasapiStream || tr->closedMidSession.load(std::memory_order_acquire)) continue;
        auto& ws = tr->wasapiStream;
        if (!ws->alive.load(std::memory_order_acquire) ||
            !ws->started.load(std::memory_order_acquire) ||
            !ws->virtualizable)
        {
            continue;
        }
        ActivateStreamVirtualization(*ws, sessionId, sess->cfg.suppressSpeakers);
    }
}

void DeterministicAudioManager::SetOneFrameThreadLagZeroVerified(uint64_t sessionId, bool verified) {
    std::lock_guard sl(m_sessionMu);
    if (m_activeSession && m_activeSession->cfg.sessionId == sessionId) {
        m_activeSession->oneFrameThreadLagZeroVerified.store(verified, std::memory_order_release);
    }
}

void DeterministicAudioManager::SetPacingDegraded(uint64_t sessionId, bool degraded) {
    std::lock_guard sl(m_sessionMu);
    if (m_activeSession && m_activeSession->cfg.sessionId == sessionId) {
        m_activeSession->pacingDegraded.store(degraded, std::memory_order_release);
    }
}

bool DeterministicAudioManager::ReserveCandidateStep(
    uint64_t                        sessionId,
    uint64_t                        candidateFrameIdx,
    bool                            tickDeltaExactOne,
    bool                            wasPreSkipped,
    uint64_t&                       outStepOrdinal,
    const DetAudioTickMismatchInfo* mismatchInfo)
{
    outStepOrdinal = 0;
    if (!m_sessionActive.load(std::memory_order_acquire)) return false;
    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        sess = m_activeSession;
    }
    if (!sess || sess->cfg.sessionId != sessionId ||
        sess->stopping.load(std::memory_order_acquire) ||
        sess->cancelRequested.load(std::memory_order_acquire))
    {
        return false;
    }
    if (sess->backend == "video_only") {
        outStepOrdinal = sess->totalCandidateSteps.fetch_add(1, std::memory_order_acq_rel);
        return false;
    }

    const uint64_t stepOrdinal = sess->totalCandidateSteps.fetch_add(1, std::memory_order_acq_rel);
    outStepOrdinal = stepOrdinal;
    if (wasPreSkipped) {
        sess->preRollStepsCount.fetch_add(1, std::memory_order_acq_rel);
    } else {
        const bool isMismatch = !tickDeltaExactOne;
        if (isMismatch) {
            sess->tickDeltaMismatches.fetch_add(1, std::memory_order_acq_rel);
        }
        std::lock_guard stl(sess->stepMu);
        if (isMismatch && (sess->cfg.pacingIsGameTick || (mismatchInfo && mismatchInfo->valid)) &&
            !sess->firstTickMismatch.valid)
        {
            if (mismatchInfo && mismatchInfo->valid) {
                sess->firstTickMismatch             = *mismatchInfo;
                sess->firstTickMismatch.stepOrdinal = stepOrdinal;
            } else {
                sess->firstTickMismatch.valid       = true;
                sess->firstTickMismatch.frameIndex  = candidateFrameIdx;
                sess->firstTickMismatch.stepOrdinal = stepOrdinal;
                sess->firstTickMismatch.qpcUs       = NowQpcUs();
                sess->firstTickMismatch.stage       = (stepOrdinal == 0) ? "frame0_anchor" : "mid_session";
            }
        }
        if (!sess->firstCommittedSet) {
            // Bounded pre-roll map: cleared completely upon NotifyFirstFrameCommitted (O(1) steady-state memory)!
            constexpr size_t kMaxPreCommitCandidates = 4096u;
            if (sess->candidateIdxToStepOrd.size() >= kMaxPreCommitCandidates) {
                sess->candidateIdxToStepOrd.erase(sess->candidateIdxToStepOrd.begin());
            }
            sess->candidateIdxToStepOrd[candidateFrameIdx] = stepOrdinal;
        }
    }
    return true;
}

void DeterministicAudioManager::DriveReservedCandidateStep(
    uint64_t sessionId,
    uint64_t stepOrdinal,
    uint64_t engineTickSeq,
    bool     /*wasPreSkipped*/)
{
    if (!m_sessionActive.load(std::memory_order_acquire)) return;
    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        sess = m_activeSession;
    }
    if (!sess || sess->cfg.sessionId != sessionId ||
        sess->stopping.load(std::memory_order_acquire) ||
        sess->cancelRequested.load(std::memory_order_acquire))
    {
        return;
    }
    if (sess->backend == "video_only") return;
    if (sess->backend == "virtual_wasapi" && sess->awaitingRecordingStart.load(std::memory_order_acquire)) {
        ActivateSessionVirtualization(sessionId);
    }

    {
        std::lock_guard stl(sess->stepMu);
        if (sess->stopping.load(std::memory_order_acquire) ||
            sess->cancelRequested.load(std::memory_order_acquire))
        {
            return;
        }
        ++sess->activeStepDrives;
    }
    struct ScopedStepDriveLease {
        ActiveSessionState* s = nullptr;
        explicit ScopedStepDriveLease(ActiveSessionState* st) : s(st) {}
        ~ScopedStepDriveLease() {
            if (!s) return;
            bool notify = false;
            {
                std::lock_guard stl(s->stepMu);
                if (s->activeStepDrives > 0) {
                    --s->activeStepDrives;
                }
                notify = (s->activeStepDrives == 0);
            }
            if (notify) {
                s->stepCv.notify_all();
            }
        }
    } stepDriveLease(sess.get());

    const uint64_t nextStepCount = stepOrdinal + 1;

    if (sess->backend == "c_abi_provider" && sess->provider) {
        auto prov = sess->provider;
        if (!prov->TryEnterCallback()) return;

        // Stage 2a: Pre-step resource readiness check ONLY (soundbank/preload/capacity, never waits on step PCM!)
        if (prov->cb.on_query_step_readiness) {
            const uint64_t deadlineMs = GetTickCount64() + sess->cfg.stepProgressTimeoutMs;
            bool ready = false;
            while (!sess->stopping.load(std::memory_order_acquire) &&
                   !sess->cancelRequested.load(std::memory_order_acquire) &&
                   GetTickCount64() < deadlineMs)
            {
                uint32_t readyFlags = 0;
                int32_t rrc = UECAP_AUDIO_ERR_INVALID_ARG;
                {
                    ScopedProviderCallbackTls tlsGuard;
                    rrc = prov->cb.on_query_step_readiness(prov->userCtx, sessionId, stepOrdinal, &readyFlags);
                }
                if (rrc == UECAP_AUDIO_OK && (readyFlags & UECAP_AUDIO_STEP_READY_RESOURCES) != 0) {
                    ready = true;
                    break;
                }
                if ((readyFlags & UECAP_AUDIO_STEP_READY_BUSY_RETRY) == 0 && rrc != UECAP_AUDIO_OK) {
                    break;
                }
                Sleep(1);
            }
            if (!ready) {
                if (!sess->stopping.load(std::memory_order_acquire) &&
                    !sess->cancelRequested.load(std::memory_order_acquire))
                {
                    sess->providerStepReadinessFailed = true;
                }
                prov->LeaveCallback();
                return;
            }
        }

        // Stage 2b: Issue step advance command with explicit frame_bind_token & source sequence
        const uint64_t token = MakeExpectedStepBindToken(sessionId, stepOrdinal);
        {
            std::lock_guard stl(sess->stepMu);
            if (sess->stopping.load(std::memory_order_acquire) ||
                sess->cancelRequested.load(std::memory_order_acquire))
            {
                prov->LeaveCallback();
                return;
            }
            sess->stepToBindToken[stepOrdinal]         = token;
            sess->stepToExpectedSourceSeq[stepOrdinal] = engineTickSeq;
            sess->dispatchedProviderSteps              = nextStepCount;
            AdvanceProviderVerificationWatermarkLocked(*sess);
        }
        if (prov->cb.on_advance_step) {
            uecap_audio_step_cmd_t cmd{};
            cmd.struct_size      = sizeof(cmd);
            cmd.session_id       = sessionId;
            cmd.step_index       = stepOrdinal;
            cmd.engine_tick_seq  = engineTickSeq;
            cmd.frame_bind_token = token;
            cmd.fps_num          = sess->fpsNum;
            cmd.fps_den          = sess->fpsDen;
            ScopedProviderCallbackTls tlsGuard;
            (void)prov->cb.on_advance_step(prov->userCtx, &cmd);
        }
        prov->LeaveCallback();

        // Stage 2c: Enforce bounded lookahead watermark on contiguous PCM arrivals
        if ((prov->capFlags & UECAP_AUDIO_CAP_EXPLICIT_STEP_TAG) != 0) {
            const uint64_t minContiguous = (nextStepCount > sess->effectiveLookahead)
                ? (nextStepCount - sess->effectiveLookahead)
                : 0ull;
            if (minContiguous > 0) {
                std::unique_lock stl(sess->stepMu);
                const bool okWait = sess->stepCv.wait_for(
                    stl,
                    std::chrono::milliseconds(sess->cfg.stepProgressTimeoutMs),
                    [&]() {
                        return sess->stopping.load(std::memory_order_acquire) ||
                               sess->cancelRequested.load(std::memory_order_acquire) ||
                               sess->contiguousProviderStep >= minContiguous;
                    });
                if (!okWait &&
                    !sess->stopping.load(std::memory_order_acquire) &&
                    !sess->cancelRequested.load(std::memory_order_acquire))
                {
                    sess->providerStepTimeoutHit = true;
                }
            }
        }
        return;
    }

    // Virtual WASAPI propulsion: grant rational sample budget S_R(nextStepCount) to each live track!
    std::vector<std::shared_ptr<ActiveSessionTrack>> tracksSnap;
    {
        std::lock_guard tl(sess->tracksMu);
        tracksSnap = sess->tracks;
    }

    auto pulseStreamEvent = [](TrackedRenderStream& ws) {
        std::lock_guard hl(ws.hwFeedMu);
        if (ws.dupAppEvt && !ws.relayStopping.load(std::memory_order_acquire)) {
            SetEvent(ws.dupAppEvt);
        }
    };

    for (auto& tr : tracksSnap) {
        if (!tr || !tr->wasapiStream) continue;
        auto& ws = tr->wasapiStream;
        if (!ws->alive.load(std::memory_order_acquire) || !ws->virtualizedActive.load(std::memory_order_acquire)) {
            continue;
        }
        const uint64_t relStep = (nextStepCount > tr->startStep) ? (nextStepCount - tr->startStep) : 0ull;
        const uint64_t targetRelFrames = ComputeRationalSampleTarget(relStep, tr->format.sampleRate, sess->fpsNum, sess->fpsDen);
        const uint64_t baseRendered    = ws->sessionBaseRenderedFrames.load(std::memory_order_acquire);
        const uint64_t targetAbsFrames = baseRendered + targetRelFrames;
        uint64_t prevGrant = ws->grantedVirtualFrames.load(std::memory_order_acquire);
        while (targetAbsFrames > prevGrant &&
               !ws->grantedVirtualFrames.compare_exchange_weak(prevGrant, targetAbsFrames, std::memory_order_acq_rel)) {}

        // Wake event-driven mixer thread immediately (supports 180->60 fast step driving & 10->60 exact lockstep!)
        pulseStreamEvent(*ws);

        // Wait boundedly for mixer thread to render up to watermark if stream is running.
        // If an async middleware has a GameThread-coupled pipeline lag (e.g. 2-3 quanta behind OnPresent),
        // transition adaptively to bounded lookahead slack with short non-stalling wait (and degrade honestly to Tier 2).
        if (ws->started.load(std::memory_order_acquire)) {
            std::unique_lock ioLock(ws->ioMu);
            if (ws->virtualRenderedFrames.load(std::memory_order_acquire) >= targetAbsFrames) {
                tr->consecutiveWaitTimeouts = 0;
                continue;
            }

            uint64_t waitTargetAbs = targetAbsFrames;
            uint32_t waitBudgetMs  = std::min<uint32_t>(sess->cfg.stepProgressTimeoutMs, 150u);
            if (tr->asyncPipelineLagDetected) {
                waitTargetAbs = (targetAbsFrames > baseRendered + tr->asyncLagSlackFrames)
                    ? (targetAbsFrames - tr->asyncLagSlackFrames)
                    : baseRendered;
                waitBudgetMs  = std::min<uint32_t>(sess->cfg.stepProgressTimeoutMs, 15u);
            }

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitBudgetMs);
            while (!sess->stopping.load(std::memory_order_acquire) &&
                   !sess->cancelRequested.load(std::memory_order_acquire) &&
                   ws->alive.load(std::memory_order_acquire) &&
                   ws->started.load(std::memory_order_acquire) &&
                   ws->virtualRenderedFrames.load(std::memory_order_acquire) < waitTargetAbs)
            {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    break;
                }
                const auto sliceEnd = std::min(deadline, now + std::chrono::milliseconds(2));
                (void)ws->progressCv.wait_until(ioLock, sliceEnd);
                if (ws->virtualRenderedFrames.load(std::memory_order_acquire) < waitTargetAbs &&
                    std::chrono::steady_clock::now() < deadline &&
                    !sess->stopping.load(std::memory_order_acquire) &&
                    !sess->cancelRequested.load(std::memory_order_acquire))
                {
                    ioLock.unlock();
                    pulseStreamEvent(*ws);
                    ioLock.lock();
                }
            }

            const uint64_t afterRendered = ws->virtualRenderedFrames.load(std::memory_order_acquire);
            if (afterRendered >= targetAbsFrames) {
                tr->consecutiveWaitTimeouts = 0;
            } else if (!sess->stopping.load(std::memory_order_acquire) &&
                       !sess->cancelRequested.load(std::memory_order_acquire) &&
                       ws->alive.load(std::memory_order_acquire) &&
                       ws->started.load(std::memory_order_acquire) &&
                       afterRendered < waitTargetAbs)
            {
                const uint64_t prevTimeoutRendered = tr->lastWaitTimeoutRendered;
                tr->lastWaitTimeoutRendered = afterRendered;
                ++tr->consecutiveWaitTimeouts;
                if (tr->consecutiveWaitTimeouts >= 2u) {
                    if (afterRendered > prevTimeoutRendered) {
                        sess->virtualWasapiAsyncLagSawProgress.store(true, std::memory_order_release);
                    }
                    tr->asyncPipelineLagDetected = true;
                    sess->virtualWasapiAsyncLagDetected.store(true, std::memory_order_release);
                    const uint64_t observedLag = targetAbsFrames - afterRendered;
                    const uint64_t stepSamples = std::max<uint64_t>(
                        1ull, ComputeRationalSampleTarget(1ull, tr->format.sampleRate, sess->fpsNum, sess->fpsDen));
                    const uint64_t maxSlack = std::max<uint64_t>(
                        static_cast<uint64_t>(ws->periodFrames) * 4ull,
                        stepSamples * static_cast<uint64_t>(sess->effectiveLookahead));
                    tr->asyncLagSlackFrames = std::min<uint64_t>(
                        maxSlack,
                        std::max<uint64_t>(tr->asyncLagSlackFrames, observedLag + ws->periodFrames));
                }
            } else if (tr->asyncPipelineLagDetected && afterRendered > tr->lastWaitTimeoutRendered) {
                sess->virtualWasapiAsyncLagSawProgress.store(true, std::memory_order_release);
                tr->lastWaitTimeoutRendered = afterRendered;
            }
        }
    }
}

void DeterministicAudioManager::OnCandidateStepAdvanced(
    uint64_t                        sessionId,
    uint64_t                        candidateFrameIdx,
    uint64_t                        engineTickSeq,
    bool                            tickDeltaExactOne,
    bool                            wasPreSkipped,
    const DetAudioTickMismatchInfo* mismatchInfo)
{
    uint64_t stepOrdinal = 0;
    if (!ReserveCandidateStep(sessionId, candidateFrameIdx, tickDeltaExactOne, wasPreSkipped, stepOrdinal, mismatchInfo)) {
        return;
    }
    DriveReservedCandidateStep(sessionId, stepOrdinal, engineTickSeq, wasPreSkipped);
}

void DeterministicAudioManager::NotifyCandidateFrameExcluded(uint64_t sessionId, uint64_t candidateFrameIdx) {
    if (!m_sessionActive.load(std::memory_order_acquire)) return;
    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        sess = m_activeSession;
    }
    if (!sess || sess->cfg.sessionId != sessionId) return;

    std::lock_guard stl(sess->stepMu);
    if (!sess->firstCommittedSet) {
        auto it = sess->candidateIdxToStepOrd.find(candidateFrameIdx);
        if (it != sess->candidateIdxToStepOrd.end()) {
            const uint64_t excludedEnd = it->second + 1;
            uint64_t curPre = sess->preRollStepsCount.load(std::memory_order_acquire);
            while (excludedEnd > curPre &&
                   !sess->preRollStepsCount.compare_exchange_weak(curPre, excludedEnd, std::memory_order_acq_rel)) {}
        }
    }
}

void DeterministicAudioManager::NotifyFirstFrameCommitted(
    uint64_t sessionId, uint64_t firstCommittedFrameIdx, uint64_t /*qpcUs*/)
{
    if (!m_sessionActive.load(std::memory_order_acquire)) return;
    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        sess = m_activeSession;
    }
    if (!sess || sess->cfg.sessionId != sessionId) return;

    uint64_t firstStepOrd = 0;
    {
        std::lock_guard stl(sess->stepMu);
        if (sess->firstCommittedSet) return;
        sess->firstCommittedSet          = true;
        sess->firstCommittedCandidateIdx = firstCommittedFrameIdx;
        auto it = sess->candidateIdxToStepOrd.find(firstCommittedFrameIdx);
        firstStepOrd = (it != sess->candidateIdxToStepOrd.end())
            ? it->second
            : sess->preRollStepsCount.load(std::memory_order_acquire);
        sess->firstCommittedStepOrdinal = firstStepOrd;
        // Release pre-roll index map memory immediately once Frame 0 zero-point is locked (O(1) steady-state memory)!
        std::unordered_map<uint64_t, uint64_t>().swap(sess->candidateIdxToStepOrd);
    }

    // Lock head-trim sample count S_R(firstStepOrd) on every track and flush buffered pre-roll to streaming WAV immediately!
    std::vector<std::shared_ptr<ActiveSessionTrack>> tracksSnap;
    {
        std::lock_guard tl(sess->tracksMu);
        tracksSnap = sess->tracks;
    }
    for (auto& tr : tracksSnap) {
        if (!tr) continue;
        std::lock_guard pl(tr->pcmMu);
        if (tr->headTrimLocked) continue;
        if (firstStepOrd > tr->startStep) {
            const uint64_t skipSteps = firstStepOrd - tr->startStep;
            tr->trimHeadFrames = ComputeRationalSampleTarget(skipSteps, tr->format.sampleRate, sess->fpsNum, sess->fpsDen);
        } else {
            tr->trimHeadFrames = 0;
        }
        tr->headTrimLocked = true;
        (void)FlushTrackPreRollToDiskLocked(*sess, *tr);
    }
}

bool DeterministicAudioManager::GenerateExplicitAntiAliasedMix(
    const ActiveSessionState&               sess,
    const std::vector<DetAudioTrackReport>& finalizedTracks,
    uint64_t                                effectiveDeliveredSteps,
    const std::wstring&                     outMixPath,
    uint32_t                                targetRate,
    uint16_t                                targetChannels,
    WavWriteMetrics&                        outMetrics,
    std::string&                            outErr)
{
    outErr.clear();
    // Guard against upstream + downstream mirror double-summing!
    bool hasUpstreamBus = false;
    bool hasDownstreamWasapi = false;
    for (const auto& tr : sess.tracks) {
        if (!tr) continue;
        if (tr->isUpstreamBus) hasUpstreamBus = true;
        if (tr->wasapiStream) hasDownstreamWasapi = true;
    }
    if (hasUpstreamBus && hasDownstreamWasapi) {
        outErr = "refused_upstream_downstream_mirror_double_sum";
        return false;
    }

    uint32_t effRate = targetRate;
    if (effRate == 0) {
        effRate = 48000u;
        for (const auto& rep : finalizedTracks) {
            if (rep.format.sampleRate > 0) {
                effRate = rep.format.sampleRate;
                break;
            }
        }
    }
    if (!IsSupportedExplicitMixChannels(targetChannels)) {
        outErr = "unsupported_audio_mix_channels: supported layouts are 1, 2, 4, 6, 8 (or 0 for default 2)";
        return false;
    }
    const uint16_t effCh = (targetChannels == 0u) ? 2u : targetChannels;

    const uint64_t totalOutFrames = ComputeRationalSampleTarget(effectiveDeliveredSteps, effRate, sess.fpsNum, sess.fpsDen);
    if (totalOutFrames == 0) {
        outErr = "explicit_mix_zero_target_frames";
        return false;
    }

    const uint64_t baseStepOrd = sess.firstCommittedSet
        ? sess.firstCommittedStepOrdinal
        : sess.preRollStepsCount.load(std::memory_order_acquire);

    struct OpenMixSource {
        std::unique_ptr<WavTrackSliceReader> reader;
        AudioPcmFormat                       fmt{};
        uint64_t                             totalFrames = 0;
        uint64_t                             outStart    = 0;
        uint64_t                             outEnd      = 0;
        double                               ratio       = 1.0;
        int                                  halfTaps    = 16;
    };

    std::vector<OpenMixSource> sources;
    sources.reserve(finalizedTracks.size());
    for (const auto& rep : finalizedTracks) {
        if (rep.framesWritten == 0 || rep.wavPath.empty()) continue;
        uint64_t relStartSteps = 0;
        if (rep.startStep > baseStepOrd) {
            relStartSteps = rep.startStep - baseStepOrd;
            if (relStartSteps >= effectiveDeliveredSteps) continue; // Started after delivered video end
        }
        const uint64_t trackOutStart = ComputeRationalSampleTarget(relStartSteps, effRate, sess.fpsNum, sess.fpsDen);
        if (trackOutStart >= totalOutFrames) continue;

        auto rdr = std::make_unique<WavTrackSliceReader>();
        std::string rErr;
        if (!rdr->Open(rep.wavPath, rErr)) {
            outErr = "explicit_mix_open_track_failed: " + rErr;
            return false;
        }
        OpenMixSource src{};
        src.fmt         = rep.format;
        src.totalFrames = rdr->GetTotalFrames();
        if (src.totalFrames == 0) continue;
        src.outStart    = trackOutStart;
        src.ratio       = static_cast<double>(src.fmt.sampleRate) / static_cast<double>(effRate);
        src.halfTaps    = (effRate < src.fmt.sampleRate)
            ? std::clamp(static_cast<int>(std::ceil(16.0 * src.ratio)), 16, 64)
            : 16;
        const uint64_t trackOutSpan = (src.fmt.sampleRate == effRate)
            ? src.totalFrames
            : static_cast<uint64_t>(std::ceil(static_cast<double>(src.totalFrames) / src.ratio));
        src.outEnd      = std::min<uint64_t>(totalOutFrames, trackOutStart + trackOutSpan);
        src.reader      = std::move(rdr);
        sources.push_back(std::move(src));
    }

    AudioPcmFormat mixFmt{};
    mixFmt.sampleRate         = effRate;
    mixFmt.channels           = effCh;
    mixFmt.bitsPerSample      = 32;
    mixFmt.validBitsPerSample = 32;
    mixFmt.blockAlign         = static_cast<uint16_t>(effCh * 4u);
    mixFmt.channelMask        = FallbackChannelMaskForCount(effCh);
    mixFmt.isFloat            = true;
    mixFmt.useExtensible      = (effCh > 2);

    WavMasterWriter writer;
    if (!writer.Open(outMixPath, mixFmt, outErr)) return false;

    // Chunked streaming mix: O(1) bounded memory independent of total recording duration!
    constexpr uint32_t kMixOutChunkFrames = 16384u;
    std::vector<float>   mixChunk;
    std::vector<uint8_t> rawWindow;
    std::vector<float>   decodedWindow;
    std::vector<float>   foldedWindow;
    const uint64_t nowUs = NowQpcUs();

    for (uint64_t outPos = 0; outPos < totalOutFrames; outPos += kMixOutChunkFrames) {
        const uint32_t chunkFrames = static_cast<uint32_t>(std::min<uint64_t>(kMixOutChunkFrames, totalOutFrames - outPos));
        const uint64_t outEndPos   = outPos + chunkFrames;
        mixChunk.assign(static_cast<size_t>(chunkFrames) * effCh, 0.0f);

        for (const auto& src : sources) {
            const uint64_t ovStart = std::max(outPos, src.outStart);
            const uint64_t ovEnd   = std::min(outEndPos, src.outEnd);
            if (ovStart >= ovEnd) continue;

            const uint64_t localOut0   = ovStart - src.outStart;
            const uint32_t localOutLen = static_cast<uint32_t>(ovEnd - ovStart);

            int64_t reqInStart = 0;
            int64_t reqInEnd   = 0;
            if (src.fmt.sampleRate == effRate) {
                reqInStart = static_cast<int64_t>(localOut0);
                reqInEnd   = static_cast<int64_t>(localOut0 + localOutLen);
            } else {
                const double cMin = static_cast<double>(localOut0) * src.ratio;
                const double cMax = static_cast<double>(localOut0 + localOutLen - 1ull) * src.ratio;
                reqInStart = static_cast<int64_t>(std::floor(cMin)) - src.halfTaps - 1;
                reqInEnd   = static_cast<int64_t>(std::ceil(cMax)) + src.halfTaps + 2;
            }
            const uint64_t clampedStart = (reqInStart > 0) ? static_cast<uint64_t>(reqInStart) : 0ull;
            const uint64_t clampedEnd   = (reqInEnd > 0) ? std::min<uint64_t>(src.totalFrames, static_cast<uint64_t>(reqInEnd)) : 0ull;
            if (clampedStart >= clampedEnd) continue;

            const uint32_t readCnt = static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX, clampedEnd - clampedStart));
            uint32_t gotFrames = 0;
            if (!src.reader->ReadFramesAt(clampedStart, readCnt, rawWindow, gotFrames, outErr)) {
                writer.AbortAndClose();
                DeleteFileW(outMixPath.c_str());
                return false;
            }
            if (gotFrames == 0) continue;

            DecodePcmToFloat32(rawWindow.data(), gotFrames, src.fmt, decodedWindow);
            FoldChannelsFloat(decodedWindow.data(), gotFrames, src.fmt.channels, src.fmt.channelMask, foldedWindow, effCh);

            float* dstPtr = mixChunk.data() + static_cast<size_t>(ovStart - outPos) * effCh;
            ResampleAntiAliasedFirWindowAccum(
                foldedWindow.data(),
                clampedStart,
                gotFrames,
                src.totalFrames,
                src.fmt.sampleRate,
                effCh,
                effRate,
                localOut0,
                localOutLen,
                dstPtr);
        }

        if (!writer.WriteFrames(mixChunk.data(), chunkFrames, false, nowUs, outErr)) {
            writer.AbortAndClose();
            DeleteFileW(outMixPath.c_str());
            return false;
        }
    }

    if (!writer.Finalize(outErr)) {
        writer.AbortAndClose();
        DeleteFileW(outMixPath.c_str());
        return false;
    }
    outMetrics = writer.GetMetrics();
    return true;
}

DetAudioSessionSummary DeterministicAudioManager::FinalizeSession(
    uint64_t                          sessionId,
    uint64_t                          deliveredVideoFrames,
    bool                              aborted,
    const char*                       cancelReason,
    uint32_t                          drainTimeoutMs,
    const DetAudioGtRhiSyncTelemetry* gtRhiSync)
{
    std::shared_ptr<ActiveSessionState> sess;
    {
        std::lock_guard sl(m_sessionMu);
        if (m_activeSession && (sessionId == 0 || m_activeSession->cfg.sessionId == sessionId)) {
            sess = m_activeSession;
        }
    }

    DetAudioSessionSummary sum{};
    if (!sess) {
        std::lock_guard sl(m_sessionMu);
        return m_lastSummary;
    }

    {
        std::lock_guard stl(sess->stepMu);
        sess->stopping.store(true, std::memory_order_release);
        if (aborted) {
            sess->cancelRequested.store(true, std::memory_order_release);
        }
    }
    sess->stepCv.notify_all();
    {
        std::vector<std::shared_ptr<ActiveSessionTrack>> wakeTracks;
        {
            std::lock_guard tl(sess->tracksMu);
            wakeTracks = sess->tracks;
        }
        for (auto& tr : wakeTracks) {
            if (tr && tr->wasapiStream) {
                tr->wasapiStream->progressCv.notify_all();
            }
        }
    }
    uint64_t actualDispatchedSteps = 0;
    bool stepDrivesDrained = false;
    {
        std::unique_lock stl(sess->stepMu);
        stepDrivesDrained = sess->stepCv.wait_for(
            stl,
            std::chrono::milliseconds(std::max<uint32_t>(drainTimeoutMs, 2000u)),
            [&]() { return sess->activeStepDrives == 0; });
        actualDispatchedSteps = sess->dispatchedProviderSteps;
        sum.firstTickMismatch = sess->firstTickMismatch;
    }

    sum.sessionId                     = sess->cfg.sessionId;
    sum.fpsNum                        = sess->fpsNum;
    sum.fpsDen                        = sess->fpsDen;
    sum.backend                       = sess->backend;
    sum.providerName                  = sess->provider ? sess->provider->name : "";
    sum.startQpcUs                    = sess->startQpcUs;
    sum.deliveredVideoFrames          = deliveredVideoFrames;
    sum.totalStepsAdvanced            = (sess->backend == "c_abi_provider")
        ? actualDispatchedSteps
        : sess->totalCandidateSteps.load(std::memory_order_acquire);
    sum.tickDeltaMismatches           = sess->tickDeltaMismatches.load(std::memory_order_acquire);
    sum.oneFrameThreadLagZeroVerified = sess->oneFrameThreadLagZeroVerified.load(std::memory_order_acquire);
    sum.deviceSwitchDetected          = sess->deviceSwitchDetected.load(std::memory_order_acquire);
    sum.speakerSuppressionRequested   = sess->cfg.suppressSpeakers;
    sum.speakerSuppressionActive      = (sess->backend == "c_abi_provider")
        ? sess->providerSpeakerSuppressed
        : sess->cfg.suppressSpeakers;
    sum.audioDelivery                 = sess->cfg.audioDelivery;
    sum.audioCodec                    = sess->cfg.audioCodec;
    sum.sidecarJsonPath               = sess->cfg.sidecarJsonPath;
    if (gtRhiSync) {
        sum.gtRhiSyncWaits        = gtRhiSync->waits;
        sum.gtRhiSyncWaitTotalUs  = gtRhiSync->waitTotalUs;
        sum.gtRhiSyncWaitMaxUs    = gtRhiSync->waitMaxUs;
        sum.gtRhiSyncWaitTimeouts = gtRhiSync->waitTimeouts;
    }

    // 1. Finalize or cancel external C-ABI provider OUTSIDE locks (and check on_session_finalize return code!)
    bool providerFinalizeFailed = false;
    int32_t providerFinalizeRc  = UECAP_AUDIO_OK;
    if (sess->backend == "c_abi_provider" && sess->provider) {
        auto prov = sess->provider;
        if (!stepDrivesDrained) {
            providerFinalizeFailed = true;
            providerFinalizeRc     = UECAP_AUDIO_ERR_TIMEOUT;
        } else if (prov->TryEnterCallback()) {
            ScopedProviderCallbackTls tlsGuard;
            if (aborted) {
                sess->cancelRequested.store(true, std::memory_order_release);
                if (prov->cb.on_session_cancel) {
                    prov->cb.on_session_cancel(prov->userCtx, sess->cfg.sessionId, cancelReason ? cancelReason : "aborted");
                }
            } else if (prov->cb.on_session_finalize) {
                providerFinalizeRc = prov->cb.on_session_finalize(prov->userCtx, sess->cfg.sessionId, actualDispatchedSteps, drainTimeoutMs);
                if (providerFinalizeRc != UECAP_AUDIO_OK) {
                    providerFinalizeFailed = true;
                }
            }
            prov->LeaveCallback();
        }
        // Wait briefly for trailing submitted PCM if explicit step-tagged
        if (stepDrivesDrained && !aborted && (prov->capFlags & UECAP_AUDIO_CAP_EXPLICIT_STEP_TAG) != 0 && actualDispatchedSteps > 0) {
            std::unique_lock stl(sess->stepMu);
            sess->stepCv.wait_for(
                stl,
                std::chrono::milliseconds(std::min<uint32_t>(drainTimeoutMs, 2000u)),
                [&]() { return sess->contiguousProviderStep >= actualDispatchedSteps; });
        }
    }

    // 2. Bounded virtual WASAPI tail drain BEFORE restoring live hardware audio (captures trailing 1-3 quanta cleanly!)
    std::vector<std::shared_ptr<ActiveSessionTrack>> tracksSnap;
    {
        std::lock_guard tl(sess->tracksMu);
        tracksSnap = sess->tracks;
    }

    const uint64_t effectiveDeliveredSteps = (deliveredVideoFrames > 0) ? deliveredVideoFrames : sum.totalStepsAdvanced;
    uint64_t baseStepOrd = 0;
    {
        std::lock_guard stl(sess->stepMu);
        baseStepOrd = sess->firstCommittedSet
            ? sess->firstCommittedStepOrdinal
            : sess->preRollStepsCount.load(std::memory_order_acquire);
    }

    if (!aborted && sess->backend == "virtual_wasapi" &&
        (deliveredVideoFrames > 0 || sum.totalStepsAdvanced > baseStepOrd))
    {
        const auto totalDrainEnd = std::chrono::steady_clock::now() +
                                   std::chrono::milliseconds(std::min<uint32_t>(drainTimeoutMs, 350u));
        for (auto& tr : tracksSnap) {
            if (!tr || !tr->wasapiStream || tr->closedMidSession.load(std::memory_order_acquire)) continue;
            auto& ws = tr->wasapiStream;
            if (!ws->alive.load(std::memory_order_acquire) ||
                !ws->started.load(std::memory_order_acquire) ||
                !ws->virtualizedActive.load(std::memory_order_acquire))
            {
                continue;
            }
            const uint64_t skipSteps = (baseStepOrd > tr->startStep) ? (baseStepOrd - tr->startStep) : 0ull;
            const uint64_t trimHead  = ComputeRationalSampleTarget(skipSteps, tr->format.sampleRate, sess->fpsNum, sess->fpsDen);
            uint64_t trackDeliveredSteps = effectiveDeliveredSteps;
            if (tr->startStep > baseStepOrd) {
                const uint64_t relStart = tr->startStep - baseStepOrd;
                trackDeliveredSteps = (relStart < effectiveDeliveredSteps) ? (effectiveDeliveredSteps - relStart) : 0ull;
            }
            const uint64_t expF      = ComputeRationalSampleTarget(trackDeliveredSteps, tr->format.sampleRate, sess->fpsNum, sess->fpsDen);
            const uint64_t targetAbs = ws->sessionBaseRenderedFrames.load(std::memory_order_acquire) + trimHead + expF;

            uint64_t prevGrant = ws->grantedVirtualFrames.load(std::memory_order_acquire);
            while (targetAbs > prevGrant &&
                   !ws->grantedVirtualFrames.compare_exchange_weak(prevGrant, targetAbs, std::memory_order_acq_rel)) {}

            if (ws->virtualRenderedFrames.load(std::memory_order_acquire) >= targetAbs) continue;

            uint64_t lastRendered = ws->virtualRenderedFrames.load(std::memory_order_acquire);
            auto lastProgressTime = std::chrono::steady_clock::now();
            while (ws->alive.load(std::memory_order_acquire) &&
                   ws->started.load(std::memory_order_acquire) &&
                   ws->virtualizedActive.load(std::memory_order_acquire) &&
                   ws->virtualRenderedFrames.load(std::memory_order_acquire) < targetAbs)
            {
                const auto now = std::chrono::steady_clock::now();
                if (now >= totalDrainEnd) break;
                {
                    std::lock_guard hl(ws->hwFeedMu);
                    if (ws->dupAppEvt && !ws->relayStopping.load(std::memory_order_acquire)) {
                        SetEvent(ws->dupAppEvt);
                    }
                }
                {
                    std::unique_lock ioLock(ws->ioMu);
                    const auto sliceEnd = std::min(totalDrainEnd, now + std::chrono::milliseconds(5));
                    (void)ws->progressCv.wait_until(ioLock, sliceEnd);
                }
                const uint64_t curRendered = ws->virtualRenderedFrames.load(std::memory_order_acquire);
                if (curRendered > lastRendered) {
                    lastRendered     = curRendered;
                    lastProgressTime = std::chrono::steady_clock::now();
                } else if (std::chrono::steady_clock::now() - lastProgressTime >= std::chrono::milliseconds(60)) {
                    break;
                }
            }
        }
    }

    // 2b. Restore all virtualized WASAPI streams immediately with monotonic IAudioClock re-anchoring!
    // Serialize under `sess->virtualizeMu` against any concurrent `ActivateSessionVirtualization` / `OnRenderStreamStart`!
    {
        std::lock_guard vl(sess->virtualizeMu);
        sess->awaitingRecordingStart.store(false, std::memory_order_release);
        m_activeSessionSuppressSpeakers.store(false, std::memory_order_release);
        {
            std::lock_guard tl(sess->tracksMu);
            tracksSnap = sess->tracks;
        }
        for (auto& tr : tracksSnap) {
            if (!tr || !tr->wasapiStream) continue;
            auto& ws = tr->wasapiStream;
            {
                std::lock_guard ioLock(ws->ioMu);
                if (ws->activeSessionId.load(std::memory_order_acquire) == sess->cfg.sessionId) {
                    ws->activeSessionId.store(0, std::memory_order_release);
                }
            }
            const bool wasVirt = ws->virtualizedActive.load(std::memory_order_acquire);
            if (wasVirt) {
                std::lock_guard clkLock(ws->clockMu);
                ws->reanchorVirtualPos      = ws->lastReturnedPos;
                ws->needReanchorHwSample    = true;
                ws->virtualClockBaseLatched = false;
            }
            // Serialize against any in-flight `HwEventRelayCallback` hardware keepalive BEFORE waking app!
            HANDLE dupEvt = nullptr;
            {
                std::lock_guard hl(ws->hwFeedMu);
                ws->virtualizedActive.store(false, std::memory_order_seq_cst);
                ws->suppressSpeakersActive.store(false, std::memory_order_release);
                ws->hwRingHeadFrame   = 0;
                ws->hwRingCountFrames = 0;
                dupEvt = ws->dupAppEvt;
            }
            ws->progressCv.notify_all();
            if (wasVirt && dupEvt) {
                SetEvent(dupEvt);
            }
        }
    }

    // Clear active session pointer so no late packet mutates finalized tracks
    m_sessionActive.store(false, std::memory_order_release);
    {
        std::lock_guard sl(m_sessionMu);
        if (m_activeSession == sess) {
            m_activeSession.reset();
        }
    }

    sum.endQpcUs = NowQpcUs();

    if (aborted) {
        for (auto& tr : tracksSnap) {
            if (!tr) continue;
            std::lock_guard pl(tr->pcmMu);
            if (tr->writer.IsOpen()) {
                tr->writer.AbortAndClose();
            }
            if (!tr->streamingWavPath.empty()) {
                DeleteFileW(tr->streamingWavPath.c_str());
            }
            tr->preRollQueue.clear();
            tr->stepReorderMap.clear();
        }
        sum.ok        = false;
        sum.tier      = "video_only";
        sum.lastError = cancelReason ? cancelReason : "session_aborted";
        sum.masterWavPath.clear();
        if (!sum.sidecarJsonPath.empty()) {
            std::string sideErr;
            if (!WriteAudioEvidenceSidecarAtomic(sum.sidecarJsonPath, BuildEvidenceJson(sum), sideErr)) {
                sum.ok = false;
                if (!sum.lastError.empty()) sum.lastError += "; ";
                sum.lastError += "sidecar_write_failed: " + sideErr;
            }
        }
        std::lock_guard sl(m_sessionMu);
        m_lastSummary = sum;
        return sum;
    }

    // 3. Video-only graceful fallback path (explicitly opted in!)
    if (sess->backend == "video_only") {
        sum.ok                     = true;
        sum.tier                   = "video_only";
        sum.filmSyncVerified       = false;
        sum.formatProven           = false;
        sum.audioUnavailableReason = "no_active_render_stream";
        sum.tierReason             = "video_only_opted_in_on_audio_unavailable";
        sum.masterWavPath.clear();
        if (!sum.sidecarJsonPath.empty()) {
            std::string sideErr;
            if (!WriteAudioEvidenceSidecarAtomic(sum.sidecarJsonPath, BuildEvidenceJson(sum), sideErr)) {
                sum.ok = false;
                if (sum.lastError.empty()) sum.lastError = "sidecar_write_failed: " + sideErr;
            }
        }
        std::lock_guard sl(m_sessionMu);
        m_lastSummary = sum;
        return sum;
    }

    // 4. Finalize streaming `raw_master` WAV file(s) with exact rational step boundary S_R(deliveredVideoFrames)
    const size_t totalTracks = tracksSnap.size();
    bool anyWriteErr = false;
    bool allFormatProven = (totalTracks > 0);
    bool anyTailShortfall = false;
    bool anyUpstreamMutedFlag = false;
    bool anyStepOrderError = false;
    uint64_t totalFramesWrittenAcrossTracks = 0;
    double bestPeakDb = -120.0;
    double bestRmsDb  = -120.0;
    std::vector<std::wstring> createdWavPaths;

    // Pass 1: Flush reorder buffers & pre-roll queues across all observed tracks, tallying session-wide counters
    // and separating genuinely written deliverable tracks from empty/retired 0-frame tracks!
    std::vector<std::shared_ptr<ActiveSessionTrack>> deliverableTracks;
    deliverableTracks.reserve(totalTracks);
    std::shared_ptr<ActiveSessionTrack> fallbackMuteTrack;

    for (size_t i = 0; i < totalTracks; ++i) {
        auto& tr = tracksSnap[i];
        if (!tr) continue;

        if (!tr->formatProven) allFormatProven = false;

        uint64_t trackDeliveredSteps = effectiveDeliveredSteps;
        if (tr->startStep > baseStepOrd) {
            const uint64_t relStart = tr->startStep - baseStepOrd;
            trackDeliveredSteps = (relStart < effectiveDeliveredSteps) ? (effectiveDeliveredSteps - relStart) : 0ull;
        }
        const uint64_t expectedFrames = ComputeRationalSampleTarget(
            trackDeliveredSteps, tr->format.sampleRate, sess->fpsNum, sess->fpsDen);

        std::lock_guard pl(tr->pcmMu);
        FlushProviderReorderWindowLocked(*sess, *tr, UINT64_MAX, true);
        if (!tr->headTrimLocked) {
            const uint64_t skipSteps = (baseStepOrd > tr->startStep) ? (baseStepOrd - tr->startStep) : 0ull;
            tr->trimHeadFrames = ComputeRationalSampleTarget(skipSteps, tr->format.sampleRate, sess->fpsNum, sess->fpsDen);
            tr->headTrimLocked = true;
        }
        (void)FlushTrackPreRollToDiskLocked(*sess, *tr);

        sum.upstreamPacketsSubmitted += tr->upstreamPackets;
        sum.upstreamNonZeroFrames    += tr->upstreamNonZeroFrames;
        sum.speakerSuppressedFrames  += tr->speakerSuppressed;
        if (tr->upstreamMutedFlagged) anyUpstreamMutedFlag = true;
        if (tr->stepOrderError) anyStepOrderError = true;

        if (tr->writerFailed) {
            anyWriteErr = true;
            if (sum.lastError.empty()) sum.lastError = "wav_stream_write_failed: " + tr->writerErr;
            if (tr->writer.IsOpen()) tr->writer.AbortAndClose();
            if (!tr->streamingWavPath.empty()) DeleteFileW(tr->streamingWavPath.c_str());
        } else if (tr->writerOpened) {
            deliverableTracks.push_back(tr);
        } else {
            // 0-frame track with no disk WAV: never list a missing file in deliverable `sum.tracks`!
            // If the track remained open (not closed before writing) and expected >0 frames, flag shortfall.
            if (!tr->closedMidSession.load(std::memory_order_acquire) && expectedFrames > 0) {
                anyTailShortfall = true;
            }
            if (!fallbackMuteTrack || (!tr->closedMidSession.load(std::memory_order_acquire) &&
                                       fallbackMuteTrack->closedMidSession.load(std::memory_order_acquire)))
            {
                fallbackMuteTrack = tr;
            }
        }
    }

    // Pass 2: Truncate, finalize, and atomically promote each deliverable track's streaming WAV!
    const size_t delivCount = deliverableTracks.size();
    for (size_t i = 0; i < delivCount; ++i) {
        auto& tr = deliverableTracks[i];
        DetAudioTrackReport rep{};
        rep.streamId         = tr->streamId;
        rep.formatGeneration = tr->formatGeneration;
        rep.segmentIndex     = tr->segmentIndex;
        rep.role             = tr->role;
        rep.isUpstreamBus    = tr->isUpstreamBus;
        rep.formatProven     = tr->formatProven;
        rep.format           = tr->format;
        rep.startStep        = tr->startStep;
        rep.endStep          = tr->closedMidSession.load(std::memory_order_acquire) ? tr->endStep : sum.totalStepsAdvanced;
        rep.wavPath          = BuildTrackPath(sess->cfg.audioWavPath, i, tr->segmentIndex, delivCount);

        uint64_t trackDeliveredSteps = effectiveDeliveredSteps;
        if (tr->startStep > baseStepOrd) {
            const uint64_t relStart = tr->startStep - baseStepOrd;
            trackDeliveredSteps = (relStart < effectiveDeliveredSteps) ? (effectiveDeliveredSteps - relStart) : 0ull;
        }
        const uint64_t expectedFrames = ComputeRationalSampleTarget(
            trackDeliveredSteps, tr->format.sampleRate, sess->fpsNum, sess->fpsDen);
        rep.expectedFrames = expectedFrames;

        std::string wErr;
        {
            std::lock_guard pl(tr->pcmMu);
            rep.upstreamPackets      = tr->upstreamPackets;
            rep.upstreamNonZeroFrms  = tr->upstreamNonZeroFrames;
            rep.speakerSuppressed    = tr->speakerSuppressed;
            rep.discontinuityFlagged     = tr->discontinuityFlagged;
            rep.discontinuityCount       = tr->discontinuityCount;
            rep.firstDiscontinuityStep   = tr->firstDiscontinuityStep;
            rep.firstDiscontinuitySample = tr->firstDiscontinuitySample;
            if (tr->discontinuityCount > 0) {
                const bool isEarlier =
                    (sum.discontinuityCount == 0) ||
                    (tr->firstDiscontinuityStep != UINT64_MAX && sum.firstDiscontinuityStep != UINT64_MAX
                        ? (tr->firstDiscontinuityStep < sum.firstDiscontinuityStep ||
                           (tr->firstDiscontinuityStep == sum.firstDiscontinuityStep &&
                            tr->firstDiscontinuitySample < sum.firstDiscontinuitySample))
                        : (tr->firstDiscontinuitySample < sum.firstDiscontinuitySample));
                if (isEarlier) {
                    sum.firstDiscontinuityStreamId = tr->streamId;
                    sum.firstDiscontinuityStep     = tr->firstDiscontinuityStep;
                    sum.firstDiscontinuitySample   = tr->firstDiscontinuitySample;
                }
                sum.discontinuityCount += tr->discontinuityCount;
            }

            const uint64_t availFrames = tr->writer.GetMetrics().framesWritten;
            const uint64_t quantumTol  = tr->wasapiStream ? static_cast<uint64_t>(tr->wasapiStream->periodFrames) : 512ull;
            if (expectedFrames > 0 && (availFrames + quantumTol) < expectedFrames) {
                anyTailShortfall = true;
            }
            bool wOk = true;
            if (expectedFrames > 0 && availFrames > expectedFrames) {
                wOk = tr->writer.TruncateToFrames(expectedFrames, wErr);
            }
            if (wOk) wOk = tr->writer.Finalize(wErr);
            if (!wOk) {
                tr->writer.AbortAndClose();
                anyWriteErr = true;
                if (sum.lastError.empty()) sum.lastError = "wav_finalize_failed: " + wErr;
                DeleteFileW(tr->streamingWavPath.c_str());
                rep.wavPath.clear();
            } else {
                const WavWriteMetrics m = tr->writer.GetMetrics();
                if (!MoveFileExW(tr->streamingWavPath.c_str(), rep.wavPath.c_str(),
                                 MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                {
                    anyWriteErr = true;
                    if (sum.lastError.empty()) {
                        sum.lastError = "wav_atomic_promote_failed_" + std::to_string(GetLastError());
                    }
                    DeleteFileW(tr->streamingWavPath.c_str());
                    rep.wavPath.clear();
                } else {
                    createdWavPaths.push_back(rep.wavPath);
                    rep.framesWritten     = m.framesWritten;
                    rep.firstNonZeroFrame = m.firstNonZeroFrame;
                    rep.firstNonZeroQpcUs = m.firstNonZeroQpcUs;
                    rep.peakDb            = m.peakDb;
                    rep.rmsDb             = m.rmsDb;
                    rep.rf64Promoted      = m.rf64Promoted;
                    totalFramesWrittenAcrossTracks += m.framesWritten;
                    if (m.peakDb > bestPeakDb) bestPeakDb = m.peakDb;
                    if (m.rmsDb > bestRmsDb) bestRmsDb = m.rmsDb;
                }
            }
        }

        if (i == 0) {
            sum.framesWritten = rep.framesWritten;
            sum.durationSec   = (rep.format.sampleRate > 0)
                ? (static_cast<double>(rep.framesWritten) / static_cast<double>(rep.format.sampleRate))
                : 0.0;
        }
        sum.tracks.push_back(std::move(rep));
    }

    sum.peakDb = bestPeakDb;
    sum.rmsDb  = bestRmsDb;

    // 5. Dual-chain real session-mute integrity check (NEVER treats policy flag `allowSessionMute` as mute evidence!)
    const bool realSessionMuteObserved =
        m_testObservedSessionMute.load(std::memory_order_acquire) ||
        anyUpstreamMutedFlag ||
        (sum.upstreamNonZeroFrames == 0 && effectiveDeliveredSteps > 0 && QueryCurrentProcessWasapiSessionMuted());
    if (realSessionMuteObserved && sum.upstreamNonZeroFrames == 0 && effectiveDeliveredSteps > 0) {
        sum.silentDueToSessionMute = true;
    }

    const uint32_t maxAllowedTier = MaxTierFromString(sess->cfg.audioMaxTier);

    // If explicitly allowed muted session stopped producing packets (0 frames written) under Tier >= 2,
    // emit a valid silent WAV matching delivered video duration so downstream tools never see a missing/0-frame file.
    if (!anyWriteErr && sum.silentDueToSessionMute && sess->cfg.allowSessionMute && maxAllowedTier >= 2u &&
        totalFramesWrittenAcrossTracks == 0 && fallbackMuteTrack)
    {
        DetAudioTrackReport rep0{};
        rep0.streamId         = fallbackMuteTrack->streamId;
        rep0.formatGeneration = fallbackMuteTrack->formatGeneration;
        rep0.segmentIndex     = fallbackMuteTrack->segmentIndex;
        rep0.role             = fallbackMuteTrack->role;
        rep0.isUpstreamBus    = fallbackMuteTrack->isUpstreamBus;
        rep0.formatProven     = fallbackMuteTrack->formatProven;
        rep0.format           = fallbackMuteTrack->format;
        rep0.startStep        = fallbackMuteTrack->startStep;
        rep0.endStep          = sum.totalStepsAdvanced;
        rep0.wavPath          = BuildTrackPath(sess->cfg.audioWavPath, 0, fallbackMuteTrack->segmentIndex, 1);
        rep0.expectedFrames   = ComputeRationalSampleTarget(
            effectiveDeliveredSteps, rep0.format.sampleRate, sess->fpsNum, sess->fpsDen);
        const uint64_t silFrames = std::max<uint64_t>(1ull, rep0.expectedFrames);
        WavMasterWriter silWriter;
        std::string sErr;
        const bool silOpened = silWriter.Open(rep0.wavPath, rep0.format, sErr);
        bool silOk = silOpened;
        if (silOk) {
            silOk = silWriter.WriteSilenceFrames(
                static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX, silFrames)), sum.startQpcUs, sErr);
        }
        if (silOk) {
            silOk = silWriter.Finalize(sErr);
        }
        if (silOk) {
            const WavWriteMetrics m = silWriter.GetMetrics();
            createdWavPaths.push_back(rep0.wavPath);
            rep0.framesWritten = m.framesWritten;
            totalFramesWrittenAcrossTracks += m.framesWritten;
            sum.framesWritten = m.framesWritten;
            sum.durationSec   = (rep0.format.sampleRate > 0)
                ? (static_cast<double>(m.framesWritten) / static_cast<double>(rep0.format.sampleRate))
                : 0.0;
            sum.tracks.push_back(std::move(rep0));
        } else {
            silWriter.AbortAndClose();
            if (silOpened) {
                DeleteFileW(rep0.wavPath.c_str());
            }
            anyWriteErr = true;
            if (sum.lastError.empty()) sum.lastError = "silent_fallback_wav_failed: " + sErr;
        }
    }

    // 6. Optional EXPLICIT chunked anti-aliased derived mix when multi-track & mix_policy == "explicit_mix"
    if (!anyWriteErr && sum.tracks.size() >= 2 && sess->cfg.mixPolicy == "explicit_mix" && totalFramesWrittenAcrossTracks > 0) {
        WavWriteMetrics mixMetrics{};
        std::string mixErr;
        if (!GenerateExplicitAntiAliasedMix(
                *sess, sum.tracks, effectiveDeliveredSteps, sess->cfg.audioWavPath,
                sess->cfg.mixSampleRate, sess->cfg.mixChannels, mixMetrics, mixErr))
        {
            anyWriteErr = true;
            if (sum.lastError.empty()) sum.lastError = mixErr;
        } else {
            createdWavPaths.push_back(sess->cfg.audioWavPath);
            sum.masterWavPath        = sess->cfg.audioWavPath;
            sum.explicitMixGenerated = true;
            sum.framesWritten        = mixMetrics.framesWritten;
            const uint32_t mixRate   = sess->cfg.mixSampleRate ? sess->cfg.mixSampleRate : sum.tracks[0].format.sampleRate;
            sum.durationSec          = (mixRate > 0) ? (static_cast<double>(mixMetrics.framesWritten) / static_cast<double>(mixRate)) : 0.0;
            sum.peakDb               = mixMetrics.peakDb;
            sum.rmsDb                = mixMetrics.rmsDb;
        }
    } else if (!anyWriteErr && sum.tracks.size() == 1) {
        sum.masterWavPath = sum.tracks[0].wavPath;
    }

    // 7. Honest 3-Tier Evaluation (NEVER disguise unproven sync or untagged companion streams as Tier 1!)
    sum.formatProven = allFormatProven && !sess->hasNonVirtualizableStream;

    bool stepBindingVerified = false;
    std::string capReason;

    if (sess->backend == "c_abi_provider" && sess->provider) {
        const bool hasExplicitTagCap = (sess->provider->capFlags & UECAP_AUDIO_CAP_EXPLICIT_STEP_TAG) != 0;
        bool allStepsMatched = hasExplicitTagCap && effectiveDeliveredSteps > 0 && !anyStepOrderError && !deliverableTracks.empty();
        bool anyTaggedTrack = false;
        bool anyUntaggedTrack = false;
        bool anyProofMismatch = false;
        bool anyBudgetMismatch = false;
        {
            std::lock_guard stl(sess->stepMu);
            AdvanceProviderVerificationWatermarkLocked(*sess, true);
            if (sess->stepProofOverflow) {
                allStepsMatched = false;
            }
            const uint64_t startOrd       = sess->firstCommittedSet ? sess->firstCommittedStepOrdinal : 0ull;
            const uint64_t requiredEndOrd = startOrd + effectiveDeliveredSteps;
            for (const auto& tr : tracksSnap) {
                if (tr && tr->sawTaggedPacket) anyTaggedTrack = true;
            }
            for (const auto& tr : deliverableTracks) {
                if (!tr) continue;
                if (tr->sawUntaggedPacket) {
                    anyUntaggedTrack = true;
                    allStepsMatched  = false;
                }
                if (tr->stepSampleBudgetMismatch) {
                    anyBudgetMismatch = true;
                    allStepsMatched   = false;
                }
                if (tr->stepProofMismatch) {
                    anyProofMismatch = true;
                    allStepsMatched  = false;
                }
                if (tr->closedMidSession.load(std::memory_order_acquire) ||
                    tr->startStep > startOrd ||
                    tr->verifiedStepCursor < requiredEndOrd)
                {
                    allStepsMatched = false;
                }
            }
            // If no track ever claimed step-tagged mode and untagged continuous audio delivered frames,
            // do not fail Tier 2 due to Stage 2c step-tag lookahead timeout before the first untagged batch arrived.
            if (!anyTaggedTrack && anyUntaggedTrack && totalFramesWrittenAcrossTracks > 0) {
                sess->providerStepTimeoutHit = false;
            }
        }
        const bool hasDiscontinuity = (sum.discontinuityCount > 0);
        if (hasDiscontinuity) {
            allStepsMatched = false;
        }
        if (allStepsMatched && !sess->providerStepTimeoutHit && !sess->providerStepReadinessFailed && !providerFinalizeFailed) {
            stepBindingVerified = true;
            sum.stepBindingMode = "c_abi_explicit_step_tag";
        } else {
            sum.stepBindingMode = hasExplicitTagCap ? "c_abi_step_binding_incomplete" : "c_abi_stream_untagged";
            capReason = providerFinalizeFailed ? ("provider_finalize_failed_" + std::to_string(providerFinalizeRc))
                      : (sess->providerStepTimeoutHit ? "provider_step_progress_timeout"
                      : (sess->providerStepReadinessFailed ? "provider_pre_step_readiness_failed"
                      : (hasDiscontinuity ? "provider_packet_discontinuity"
                      : (anyStepOrderError ? "provider_step_order_or_gap_violation"
                      : (anyUntaggedTrack ? "provider_untagged_companion_stream_present"
                      : (anyBudgetMismatch ? "provider_step_sample_budget_mismatch"
                      : (anyProofMismatch ? "provider_step_frame_binding_mismatch"
                                          : "provider_missing_explicit_step_frame_binding")))))));
        }
    } else if (sess->backend == "virtual_wasapi") {
        const bool asyncLagDegraded    = sess->virtualWasapiAsyncLagDetected.load(std::memory_order_acquire);
        const bool asyncLagSawProgress = sess->virtualWasapiAsyncLagSawProgress.load(std::memory_order_acquire);
        if (sess->cfg.pacingIsGameTick &&
            !sess->pacingDegraded.load(std::memory_order_acquire) &&
            sum.oneFrameThreadLagZeroVerified &&
            sum.tickDeltaMismatches == 0 &&
            !asyncLagDegraded &&
            !anyTailShortfall &&
            !sum.deviceSwitchDetected)
        {
            stepBindingVerified = true;
            sum.stepBindingMode = "lockstep_gametick_lag0_verified";
        } else {
            sum.stepBindingMode = sess->cfg.pacingIsGameTick ? "gametick_unverified_step_binding" : "present_paced_unproven_step";
            if (sum.deviceSwitchDetected) capReason = "mid_session_device_or_stream_switch";
            else if (anyTailShortfall && !asyncLagSawProgress) capReason = "audio_stream_tail_shortfall";
            else if (asyncLagDegraded) capReason = "virtual_wasapi_async_pipeline_lag";
            else if (anyTailShortfall) capReason = "audio_stream_tail_shortfall";
            else if (!sess->cfg.pacingIsGameTick) capReason = "unproven_step_frame_binding_present_paced";
            else if (sess->pacingDegraded.load(std::memory_order_acquire)) capReason = "game_tick_pacing_degraded";
            else if (!sum.oneFrameThreadLagZeroVerified) capReason = "one_frame_thread_lag_unverified";
            else if (sum.tickDeltaMismatches > 0) capReason = "multi_tick_coalesced_per_frame";
            else capReason = "step_frame_binding_unproven";
        }
    }

    const bool tier1Qualified =
        !anyWriteErr &&
        !providerFinalizeFailed &&
        !sum.silentDueToSessionMute &&
        sum.formatProven &&
        stepBindingVerified &&
        !anyTailShortfall &&
        !sum.deviceSwitchDetected &&
        (totalFramesWrittenAcrossTracks > 0) &&
        !sum.tracks.empty();

    if (tier1Qualified) {
        sum.tier             = "tier1_verified_deterministic";
        sum.filmSyncVerified = true;
        sum.tierReason       = "verified_format_ownership_and_step_frame_binding";
    } else {
        sum.tier             = "tier2_candidate_deterministic";
        sum.filmSyncVerified = false;
        sum.tierReason       = !capReason.empty()
            ? capReason
            : (!sum.formatProven ? "format_or_ownership_unproven"
               : (sum.silentDueToSessionMute ? "silent_due_to_session_mute" : "unverified_deterministic_candidate"));
    }

    const uint32_t actualTierNum = sum.filmSyncVerified ? 1u : 2u;

    if (anyWriteErr) {
        sum.ok = false;
    } else if (providerFinalizeFailed) {
        sum.ok = false;
        sum.lastError = "provider_finalize_failed_" + std::to_string(providerFinalizeRc);
    } else if (sum.silentDueToSessionMute && !sess->cfg.allowSessionMute) {
        sum.ok = false;
        sum.lastError = "silent_due_to_session_mute: game produced zero non-zero audio under observed session mute; use per-stream speaker suppression or pass allow_session_mute";
    } else if (sess->providerStepTimeoutHit || sess->providerStepReadinessFailed) {
        sum.ok = false;
        sum.lastError = "provider_deterministic_step_failed: " + sum.tierReason;
    } else if (actualTierNum > maxAllowedTier) {
        sum.ok = false;
        sum.lastError = "audio_tier_requirement_not_met (" + sum.tier + " > " + sess->cfg.audioMaxTier + "): " + sum.tierReason;
    } else if (anyTailShortfall && maxAllowedTier == 1u) {
        sum.ok = false;
        sum.lastError = "audio_stream_tail_shortfall";
    } else if (totalTracks == 0 || totalFramesWrittenAcrossTracks == 0) {
        sum.ok = false;
        sum.lastError = (totalTracks == 0) ? "zero_audio_tracks_produced" : "zero_audio_frames_captured";
    } else {
        sum.ok = true;
    }

    auto cleanupIntermediateMuxWavs = [&]() {
        if (sess->cfg.audioDelivery != "mux") return;
        for (const auto& p : createdWavPaths) {
            if (!p.empty()) {
                DeleteFileW(p.c_str());
            }
        }
        createdWavPaths.clear();
        for (auto& t : sum.tracks) {
            t.wavPath.clear();
        }
        sum.masterWavPath.clear();
    };

    if (!sum.ok) {
        cleanupIntermediateMuxWavs();
    }

    if (!sum.sidecarJsonPath.empty()) {
        std::string sideErr;
        if (!WriteAudioEvidenceSidecarAtomic(sum.sidecarJsonPath, BuildEvidenceJson(sum), sideErr)) {
            sum.ok = false;
            if (!sum.lastError.empty()) sum.lastError += "; ";
            sum.lastError += "sidecar_write_failed: " + sideErr;
            cleanupIntermediateMuxWavs();
        }
    }

    std::lock_guard sl(m_sessionMu);
    m_lastSummary = sum;
    return sum;
}

void DeterministicAudioManager::CancelActiveSession(const char* reason) {
    if (!m_sessionActive.load(std::memory_order_acquire)) return;
    (void)FinalizeSession(0, 0, true, reason ? reason : "cancelled", 1000);
}

void DeterministicAudioManager::ShutdownAll(uint32_t drainTimeoutMs) {
    m_shuttingDown.store(true, std::memory_order_release);
    CancelActiveSession("shutdown");
    m_activeSessionSuppressSpeakers.store(false, std::memory_order_release);

    // If any live game IAudioClient still has an active hwShadowEvt->dupAppEvt relay, pin module to avoid crash!
    if (HasLiveEventRelays()) {
        hook::PinModuleForProcessLifetime(reinterpret_cast<const void*>(&DeterministicAudioManager::HwEventRelayCallback));
    }

    std::vector<std::shared_ptr<TrackedRenderStream>> deadStreams;
    std::vector<HANDLE> wakeEvents;
    AcquireSRWLockExclusive(&m_ledgerLock);
    for (const auto& kv : m_clientMap) {
        auto& st = kv.second;
        if (!st) continue;
        HANDLE wakeEvt = nullptr;
        {
            std::lock_guard hl(st->hwFeedMu);
            st->virtualizedActive.store(false, std::memory_order_seq_cst);
            st->suppressSpeakersActive.store(false, std::memory_order_release);
            st->activeSessionId.store(0, std::memory_order_release);
            if (st->alive.load(std::memory_order_acquire) && st->hasEventRelay.load(std::memory_order_acquire)) {
                wakeEvt = st->dupAppEvt;
            }
        }
        st->progressCv.notify_all();
        if (st->alive.load(std::memory_order_acquire) && st->hasEventRelay.load(std::memory_order_acquire)) {
            // Preserve live pass-through event relay in `m_retiredLiveRelays` until the game releases IAudioClient to 0!
            m_retiredLiveRelays[st->client] = st;
            if (wakeEvt) wakeEvents.push_back(wakeEvt);
        } else {
            st->alive.store(false, std::memory_order_release);
            deadStreams.push_back(st);
        }
    }
    m_clientMap.clear();
    m_renderClientMap.clear();
    m_clockMap.clear();
    m_trackedCount.store(0, std::memory_order_release);
    m_retiredRelayCount.store(static_cast<uint32_t>(m_retiredLiveRelays.size()), std::memory_order_release);
    ReleaseSRWLockExclusive(&m_ledgerLock);

    for (HANDLE hEvt : wakeEvents) {
        SetEvent(hEvt);
    }
    for (auto& st : deadStreams) {
        st->CleanupEventRelay();
    }

    // Drain all registered providers cleanly
    std::vector<uint64_t> provIds;
    {
        std::lock_guard lock(m_providerMu);
        for (const auto& p : m_providers) {
            if (p) provIds.push_back(p->providerId);
        }
    }
    for (uint64_t pid : provIds) {
        (void)UnregisterProvider(pid, drainTimeoutMs);
    }
    m_shuttingDown.store(false, std::memory_order_release);
}

DetAudioSessionSummary DeterministicAudioManager::GetSummarySnapshot() const {
    std::lock_guard sl(m_sessionMu);
    if (m_activeSession) {
        DetAudioSessionSummary live{};
        live.active                  = true;
        live.ok                      = true;
        live.sessionId               = m_activeSession->cfg.sessionId;
        live.fpsNum                  = m_activeSession->fpsNum;
        live.fpsDen                  = m_activeSession->fpsDen;
        live.backend                 = m_activeSession->backend;
        live.providerName            = m_activeSession->provider ? m_activeSession->provider->name : "";
        live.startQpcUs              = m_activeSession->startQpcUs;
        live.totalStepsAdvanced      = m_activeSession->totalCandidateSteps.load(std::memory_order_acquire);
        live.tickDeltaMismatches     = m_activeSession->tickDeltaMismatches.load(std::memory_order_acquire);
        {
            std::lock_guard stl(m_activeSession->stepMu);
            live.firstTickMismatch = m_activeSession->firstTickMismatch;
        }
        live.speakerSuppressionRequested = m_activeSession->cfg.suppressSpeakers;
        live.speakerSuppressionActive    = (m_activeSession->backend == "c_abi_provider")
            ? m_activeSession->providerSpeakerSuppressed
            : m_activeSession->cfg.suppressSpeakers;
        live.audioDelivery           = m_activeSession->cfg.audioDelivery;
        live.audioCodec              = m_activeSession->cfg.audioCodec;
        live.masterWavPath           = m_activeSession->cfg.audioWavPath;
        live.sidecarJsonPath         = m_activeSession->cfg.sidecarJsonPath;
        std::lock_guard tl(m_activeSession->tracksMu);
        for (const auto& tr : m_activeSession->tracks) {
            if (!tr) continue;
            std::lock_guard pl(tr->pcmMu);
            live.upstreamPacketsSubmitted += tr->upstreamPackets;
            live.upstreamNonZeroFrames    += tr->upstreamNonZeroFrames;
            live.speakerSuppressedFrames  += tr->speakerSuppressed;
            live.framesWritten            += tr->totalFramesReceived;
        }
        return live;
    }
    return m_lastSummary;
}

std::string DeterministicAudioManager::BuildEvidenceJson(const DetAudioSessionSummary& s) {
    std::ostringstream oss;
    oss << "{"
        << "\"schema_version\":1"
        << ",\"ok\":" << (s.ok ? "true" : "false")
        << ",\"active\":" << (s.active ? "true" : "false")
        << ",\"session_id\":" << s.sessionId
        << ",\"backend\":\"" << EscapeJsonAudio(s.backend) << "\""
        << ",\"provider_name\":\"" << EscapeJsonAudio(s.providerName) << "\""
        << ",\"tier\":\"" << EscapeJsonAudio(s.tier) << "\""
        << ",\"tier_reason\":\"" << EscapeJsonAudio(s.tierReason) << "\""
        << ",\"step_binding_mode\":\"" << EscapeJsonAudio(s.stepBindingMode) << "\""
        << ",\"film_sync_verified\":" << (s.filmSyncVerified ? "true" : "false")
        << ",\"format_proven\":" << (s.formatProven ? "true" : "false")
        << ",\"one_frame_thread_lag_zero_verified\":" << (s.oneFrameThreadLagZeroVerified ? "true" : "false")
        << ",\"device_switch_detected\":" << (s.deviceSwitchDetected ? "true" : "false")
        << ",\"silent_due_to_session_mute\":" << (s.silentDueToSessionMute ? "true" : "false")
        << ",\"speaker_suppression_requested\":" << (s.speakerSuppressionRequested ? "true" : "false")
        << ",\"speaker_suppression_active\":" << (s.speakerSuppressionActive ? "true" : "false")
        << ",\"discontinuity_count\":" << s.discontinuityCount;
    if (s.discontinuityCount > 0) {
        oss << ",\"first_discontinuity\":{"
            << "\"stream_id\":" << s.firstDiscontinuityStreamId
            << ",\"step_index\":" << (s.firstDiscontinuityStep == UINT64_MAX ? -1LL : static_cast<long long>(s.firstDiscontinuityStep))
            << ",\"sample_frame\":" << s.firstDiscontinuitySample
            << "}";
    }
    oss << ",\"explicit_mix_generated\":" << (s.explicitMixGenerated ? "true" : "false")
        << ",\"fps_num\":" << s.fpsNum
        << ",\"fps_den\":" << s.fpsDen
        << ",\"delivered_video_frames\":" << s.deliveredVideoFrames
        << ",\"total_steps_advanced\":" << s.totalStepsAdvanced
        << ",\"tick_delta_mismatches\":" << s.tickDeltaMismatches;
    if (s.tickDeltaMismatches > 0 && s.firstTickMismatch.valid) {
        oss << ",\"first_tick_mismatch\":{"
            << "\"frame_index\":" << s.firstTickMismatch.frameIndex
            << ",\"step_ordinal\":" << s.firstTickMismatch.stepOrdinal
            << ",\"present_seq\":" << s.firstTickMismatch.presentSeq
            << ",\"prev_tick\":" << s.firstTickMismatch.prevTick
            << ",\"tick\":" << s.firstTickMismatch.tick
            << ",\"tick_delta\":" << s.firstTickMismatch.tickDelta
            << ",\"qpc_us\":" << s.firstTickMismatch.qpcUs
            << ",\"stage\":\"" << EscapeJsonAudio(s.firstTickMismatch.stage) << "\""
            << "}";
    }
    oss << ",\"gt_rhi_sync_waits\":" << s.gtRhiSyncWaits
        << ",\"gt_rhi_sync_wait_total_us\":" << s.gtRhiSyncWaitTotalUs
        << ",\"gt_rhi_sync_wait_max_us\":" << s.gtRhiSyncWaitMaxUs
        << ",\"gt_rhi_sync_wait_timeouts\":" << s.gtRhiSyncWaitTimeouts
        << ",\"upstream_packets_submitted\":" << s.upstreamPacketsSubmitted
        << ",\"upstream_nonzero_frames\":" << s.upstreamNonZeroFrames
        << ",\"speaker_suppressed_frames\":" << s.speakerSuppressedFrames
        << ",\"frames_written\":" << s.framesWritten
        << ",\"duration_sec\":" << s.durationSec
        << ",\"peak_db\":" << s.peakDb
        << ",\"rms_db\":" << s.rmsDb
        << ",\"start_qpc_us\":" << s.startQpcUs
        << ",\"end_qpc_us\":" << s.endQpcUs
        << ",\"audio_delivery\":\"" << EscapeJsonAudio(s.audioDelivery) << "\""
        << ",\"audio_codec\":\"" << EscapeJsonAudio(s.audioCodec) << "\""
        << ",\"output_path\":\"" << EscapeJsonAudio(WStrToUtf8Audio(s.masterWavPath)) << "\""
        << ",\"sidecar_path\":\"" << EscapeJsonAudio(WStrToUtf8Audio(s.sidecarJsonPath)) << "\""
        << ",\"audio_unavailable_reason\":\"" << EscapeJsonAudio(s.audioUnavailableReason) << "\""
        << ",\"last_error\":\"" << EscapeJsonAudio(s.lastError) << "\""
        << ",\"tracks\":[";
    for (size_t i = 0; i < s.tracks.size(); ++i) {
        const auto& t = s.tracks[i];
        if (i > 0) oss << ",";
        oss << "{"
            << "\"stream_id\":" << t.streamId
            << ",\"format_generation\":" << t.formatGeneration
            << ",\"segment_index\":" << t.segmentIndex
            << ",\"role\":\"" << EscapeJsonAudio(t.role) << "\""
            << ",\"is_upstream_bus\":" << (t.isUpstreamBus ? "true" : "false")
            << ",\"format_proven\":" << (t.formatProven ? "true" : "false")
            << ",\"wav_path\":\"" << EscapeJsonAudio(WStrToUtf8Audio(t.wavPath)) << "\""
            << ",\"sample_rate\":" << t.format.sampleRate
            << ",\"channels\":" << t.format.channels
            << ",\"bits_per_sample\":" << t.format.bitsPerSample
            << ",\"valid_bits_per_sample\":" << t.format.validBitsPerSample
            << ",\"block_align\":" << t.format.blockAlign
            << ",\"channel_mask\":" << t.format.channelMask
            << ",\"encoding\":\"" << t.format.EncodingName() << "\""
            << ",\"start_step\":" << t.startStep
            << ",\"end_step\":" << t.endStep
            << ",\"expected_frames\":" << t.expectedFrames
            << ",\"frames_written\":" << t.framesWritten
            << ",\"first_nonzero_frame\":" << (t.firstNonZeroFrame == UINT64_MAX ? -1LL : static_cast<long long>(t.firstNonZeroFrame))
            << ",\"first_nonzero_qpc_us\":" << t.firstNonZeroQpcUs
            << ",\"peak_db\":" << t.peakDb
            << ",\"rms_db\":" << t.rmsDb
            << ",\"rf64_promoted\":" << (t.rf64Promoted ? "true" : "false")
            << ",\"upstream_packets\":" << t.upstreamPackets
            << ",\"upstream_nonzero_frames\":" << t.upstreamNonZeroFrms
            << ",\"speaker_suppressed_frames\":" << t.speakerSuppressed
            << ",\"discontinuity_flagged\":" << (t.discontinuityFlagged ? "true" : "false")
            << ",\"discontinuity_count\":" << t.discontinuityCount
            << ",\"first_discontinuity_step\":" << (t.firstDiscontinuityStep == UINT64_MAX ? -1LL : static_cast<long long>(t.firstDiscontinuityStep))
            << ",\"first_discontinuity_sample\":" << t.firstDiscontinuitySample
            << "}";
    }
    oss << "]}";
    return oss.str();
}

} // namespace uecap

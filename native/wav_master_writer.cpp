#include "wav_master_writer.h"

#include <winioctl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace uecap {

namespace {

constexpr GUID kSubtypePcm = {
    0x00000001u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

constexpr GUID kSubtypeIeeeFloat = {
    0x00000003u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

inline bool GuidEquals(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

uint32_t DefaultChannelMaskForCount(uint16_t ch) {
    switch (ch) {
        case 1: return 0x00000004u; // FC
        case 2: return 0x00000003u; // FL | FR
        case 4: return 0x00000033u; // Quad
        case 6: return 0x0000003Fu; // 5.1 (FL FR FC LFE BL BR)
        case 8: return 0x0000063Fu; // 7.1 (5.1 + SL SR)
        default: return 0u;
    }
}

#pragma pack(push, 1)
struct WavHeaderStd80 {
    char     riff[4]         = { 'R', 'I', 'F', 'F' };
    uint32_t riffSize        = 0;
    char     wave[4]         = { 'W', 'A', 'V', 'E' };
    char     ds64OrJunkId[4] = { 'J', 'U', 'N', 'K' };
    uint32_t ds64OrJunkSize  = 28;
    uint64_t riffSize64      = 0;
    uint64_t dataSize64      = 0;
    uint64_t sampleCount64   = 0;
    uint32_t tableLength     = 0;
    char     fmt[4]          = { 'f', 'm', 't', ' ' };
    uint32_t fmtSize         = 16;
    uint16_t audioFormat     = WAVE_FORMAT_IEEE_FLOAT;
    uint16_t numChannels     = 2;
    uint32_t sampleRate      = 48000;
    uint32_t byteRate        = 48000 * 2 * 4;
    uint16_t blockAlign      = 8;
    uint16_t bitsPerSample   = 32;
    char     data[4]         = { 'd', 'a', 't', 'a' };
    uint32_t dataSize        = 0;
};

struct WavHeaderExt104 {
    char     riff[4]            = { 'R', 'I', 'F', 'F' };
    uint32_t riffSize           = 0;
    char     wave[4]            = { 'W', 'A', 'V', 'E' };
    char     ds64OrJunkId[4]    = { 'J', 'U', 'N', 'K' };
    uint32_t ds64OrJunkSize     = 28;
    uint64_t riffSize64         = 0;
    uint64_t dataSize64         = 0;
    uint64_t sampleCount64      = 0;
    uint32_t tableLength        = 0;
    char     fmt[4]             = { 'f', 'm', 't', ' ' };
    uint32_t fmtSize            = 40;
    uint16_t audioFormat        = WAVE_FORMAT_EXTENSIBLE;
    uint16_t numChannels        = 2;
    uint32_t sampleRate         = 48000;
    uint32_t byteRate           = 48000 * 2 * 4;
    uint16_t blockAlign         = 8;
    uint16_t bitsPerSample      = 32;
    uint16_t cbSize             = 22;
    uint16_t validBitsPerSample = 32;
    uint32_t channelMask        = 0x00000003u;
    GUID     subFormat          = kSubtypeIeeeFloat;
    char     data[4]            = { 'd', 'a', 't', 'a' };
    uint32_t dataSize           = 0;
};
#pragma pack(pop)

static_assert(sizeof(WavHeaderStd80) == 80, "WavHeaderStd80 must be 80 bytes");
static_assert(sizeof(WavHeaderExt104) == 104, "WavHeaderExt104 must be 104 bytes");

bool EnsureParentDirsExist(const std::wstring& filePath) {
    const size_t slash = filePath.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash == 0) return true;
    std::wstring dir = filePath.substr(0, slash);
    for (size_t i = 0; i < dir.size(); ++i) {
        if (dir[i] == L'\\' || dir[i] == L'/') {
            if (i == 2 && dir[1] == L':') continue;
            if (i <= 1) continue;
            CreateDirectoryW(dir.substr(0, i).c_str(), nullptr);
        }
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return true;
}

bool WriteAllBytes(HANDLE hf, const void* buf, size_t len, std::string& outErr) {
    const auto* ptr = static_cast<const uint8_t*>(buf);
    size_t rem = len;
    while (rem > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(rem, 64u * 1024u * 1024u));
        DWORD written = 0;
        if (!WriteFile(hf, ptr, chunk, &written, nullptr) || written != chunk) {
            outErr = "WriteFile failed (Win32=" + std::to_string(GetLastError()) + ")";
            return false;
        }
        ptr += written;
        rem -= written;
    }
    return true;
}

bool VerifyWavFileReadable(const std::wstring& path, uint32_t minHeaderBytes) {
    for (int i = 0; i < 40; ++i) {
        HANDLE hf = CreateFileW(
            path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            const BOOL okSz = GetFileSizeEx(hf, &sz);
            CloseHandle(hf);
            if (okSz && sz.QuadPart >= static_cast<LONGLONG>(minHeaderBytes)) {
                return true;
            }
        }
        Sleep(10);
    }
    return false;
}

} // namespace

bool AudioPcmFormat::FromWaveFormatEx(const WAVEFORMATEX* wf, AudioPcmFormat& outFmt, std::string& outErr) {
    outFmt = AudioPcmFormat{};
    outErr.clear();
    if (!wf) {
        outErr = "null_waveformat";
        return false;
    }

    outFmt.sampleRate    = wf->nSamplesPerSec;
    outFmt.channels      = wf->nChannels;
    outFmt.bitsPerSample = wf->wBitsPerSample;
    outFmt.blockAlign    = wf->nBlockAlign;

    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        outFmt.isFloat            = false;
        outFmt.validBitsPerSample = wf->wBitsPerSample;
        outFmt.channelMask        = DefaultChannelMaskForCount(wf->nChannels);
    } else if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        outFmt.isFloat            = true;
        outFmt.validBitsPerSample = wf->wBitsPerSample;
        outFmt.channelMask        = DefaultChannelMaskForCount(wf->nChannels);
    } else if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        if (wf->cbSize < 22) {
            outErr = "invalid_extensible_cbsize";
            return false;
        }
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (GuidEquals(ext->SubFormat, kSubtypePcm)) {
            outFmt.isFloat = false;
        } else if (GuidEquals(ext->SubFormat, kSubtypeIeeeFloat)) {
            outFmt.isFloat = true;
        } else {
            outErr = "unsupported_compressed_or_non_pcm_subformat";
            return false;
        }
        outFmt.validBitsPerSample = ext->Samples.wValidBitsPerSample
            ? ext->Samples.wValidBitsPerSample
            : wf->wBitsPerSample;
        outFmt.channelMask = ext->dwChannelMask;
    } else {
        outErr = "unsupported_wave_format_tag_" + std::to_string(wf->wFormatTag);
        return false;
    }

    if (outFmt.blockAlign == 0 && outFmt.channels > 0 && outFmt.bitsPerSample > 0 && (outFmt.bitsPerSample % 8u) == 0) {
        outFmt.blockAlign = static_cast<uint16_t>(outFmt.channels * (outFmt.bitsPerSample / 8u));
    }

    outFmt.useExtensible =
        (outFmt.channels > 2) ||
        (outFmt.validBitsPerSample != outFmt.bitsPerSample) ||
        (outFmt.bitsPerSample == 24) ||
        (!outFmt.isFloat && outFmt.bitsPerSample == 32) ||
        (outFmt.channelMask != 0 &&
         !((outFmt.channels == 1 && outFmt.channelMask == 0x4u) ||
           (outFmt.channels == 2 && outFmt.channelMask == 0x3u)));

    return outFmt.Validate(outErr);
}

bool AudioPcmFormat::FromAbiFormat(const uecap_audio_stream_format_t& abiFmt, AudioPcmFormat& outFmt, std::string& outErr) {
    outFmt = AudioPcmFormat{};
    outErr.clear();
    if (abiFmt.struct_size < sizeof(uecap_audio_stream_format_t)) {
        outErr = "abi_stream_format_size_mismatch";
        return false;
    }
    if (abiFmt.sample_encoding == UECAP_AUDIO_ENCODING_PCM_INT) {
        outFmt.isFloat = false;
    } else if (abiFmt.sample_encoding == UECAP_AUDIO_ENCODING_IEEE_FLOAT) {
        outFmt.isFloat = true;
    } else {
        outErr = "unsupported_abi_sample_encoding";
        return false;
    }
    outFmt.sampleRate         = abiFmt.sample_rate;
    outFmt.channels           = abiFmt.channels;
    outFmt.bitsPerSample      = abiFmt.bits_per_sample;
    outFmt.validBitsPerSample = abiFmt.valid_bits_per_sample ? abiFmt.valid_bits_per_sample : abiFmt.bits_per_sample;
    outFmt.blockAlign         = abiFmt.block_align
        ? abiFmt.block_align
        : static_cast<uint16_t>(abiFmt.channels * (abiFmt.bits_per_sample / 8u));
    outFmt.channelMask        = abiFmt.channel_mask ? abiFmt.channel_mask : DefaultChannelMaskForCount(abiFmt.channels);
    outFmt.useExtensible =
        (outFmt.channels > 2) ||
        (outFmt.validBitsPerSample != outFmt.bitsPerSample) ||
        (outFmt.bitsPerSample == 24) ||
        (!outFmt.isFloat && outFmt.bitsPerSample == 32) ||
        (outFmt.channelMask != 0 &&
         !((outFmt.channels == 1 && outFmt.channelMask == 0x4u) ||
           (outFmt.channels == 2 && outFmt.channelMask == 0x3u)));
    return outFmt.Validate(outErr);
}

bool AudioPcmFormat::Validate(std::string& outErr) const {
    if (sampleRate < 8000u || sampleRate > 384000u) {
        outErr = "unsupported_sample_rate_" + std::to_string(sampleRate);
        return false;
    }
    if (channels < 1u || channels > 16u) {
        outErr = "unsupported_channel_count_" + std::to_string(channels);
        return false;
    }
    if (isFloat) {
        if (bitsPerSample != 32u && bitsPerSample != 64u) {
            outErr = "unsupported_float_bit_depth_" + std::to_string(bitsPerSample);
            return false;
        }
    } else {
        if (bitsPerSample != 16u && bitsPerSample != 24u && bitsPerSample != 32u) {
            outErr = "unsupported_pcm_bit_depth_" + std::to_string(bitsPerSample);
            return false;
        }
    }
    if (validBitsPerSample == 0 || validBitsPerSample > bitsPerSample) {
        outErr = "invalid_valid_bits_per_sample";
        return false;
    }
    const uint32_t expectedAlign = static_cast<uint32_t>(channels) * static_cast<uint32_t>(bitsPerSample / 8u);
    if (blockAlign != expectedAlign || blockAlign == 0) {
        outErr = "invalid_block_align";
        return false;
    }
    return true;
}

bool AudioPcmFormat::EqualsExact(const AudioPcmFormat& o) const {
    return sampleRate == o.sampleRate &&
           channels == o.channels &&
           bitsPerSample == o.bitsPerSample &&
           validBitsPerSample == o.validBitsPerSample &&
           blockAlign == o.blockAlign &&
           channelMask == o.channelMask &&
           isFloat == o.isFloat;
}

std::string AudioPcmFormat::EncodingName() const {
    return isFloat ? "ieee_float" : "pcm_int";
}

std::string AudioPcmFormat::Describe() const {
    char buf[128]{};
    std::snprintf(
        buf, sizeof(buf),
        "%uHz_%uch_%s_%u(%u)bit_mask0x%X",
        sampleRate,
        static_cast<unsigned>(channels),
        isFloat ? "f" : "s",
        static_cast<unsigned>(bitsPerSample),
        static_cast<unsigned>(validBitsPerSample),
        channelMask);
    return buf;
}

uint32_t AudioPcmFormat::WavHeaderByteSize() const {
    return useExtensible ? sizeof(WavHeaderExt104) : sizeof(WavHeaderStd80);
}

WavMasterWriter::~WavMasterWriter() {
    AbortAndClose();
}

bool WavMasterWriter::Open(const std::wstring& path, const AudioPcmFormat& fmt, std::string& outErr) {
    AbortAndClose();
    outErr.clear();
    if (path.empty()) {
        outErr = "empty_wav_path";
        return false;
    }
    if (!fmt.Validate(outErr)) {
        return false;
    }

    EnsureParentDirsExist(path);
    HANDLE hf = CreateFileW(
        path.c_str(),
        GENERIC_WRITE | GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        outErr = "CreateFileW failed for WAV output (Win32=" + std::to_string(GetLastError()) + ")";
        return false;
    }

    m_file              = hf;
    m_path              = path;
    m_fmt               = fmt;
    m_headerSize        = fmt.WavHeaderByteSize();
    m_framesWritten     = 0;
    m_dataBytesWritten  = 0;
    m_firstNonZeroFrame = UINT64_MAX;
    m_firstNonZeroQpcUs = 0;
    m_peakAbs           = 0.0;
    m_sumSq             = 0.0;
    m_totalSamples      = 0;
    m_rf64Promoted      = false;
    m_finalized         = false;

    if (!WritePlaceholderHeader(outErr)) {
        AbortAndClose();
        DeleteFileW(path.c_str());
        return false;
    }
    return true;
}

bool WavMasterWriter::WritePlaceholderHeader(std::string& outErr) {
    if (m_fmt.useExtensible) {
        WavHeaderExt104 hdr{};
        hdr.numChannels        = m_fmt.channels;
        hdr.sampleRate         = m_fmt.sampleRate;
        hdr.blockAlign         = m_fmt.blockAlign;
        hdr.byteRate           = m_fmt.sampleRate * m_fmt.blockAlign;
        hdr.bitsPerSample      = m_fmt.bitsPerSample;
        hdr.validBitsPerSample = m_fmt.validBitsPerSample;
        hdr.channelMask        = m_fmt.channelMask;
        hdr.subFormat          = m_fmt.isFloat ? kSubtypeIeeeFloat : kSubtypePcm;
        return WriteAllBytes(m_file, &hdr, sizeof(hdr), outErr);
    }

    WavHeaderStd80 hdr{};
    hdr.audioFormat   = m_fmt.isFloat ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    hdr.numChannels   = m_fmt.channels;
    hdr.sampleRate    = m_fmt.sampleRate;
    hdr.blockAlign    = m_fmt.blockAlign;
    hdr.byteRate      = m_fmt.sampleRate * m_fmt.blockAlign;
    hdr.bitsPerSample = m_fmt.bitsPerSample;
    return WriteAllBytes(m_file, &hdr, sizeof(hdr), outErr);
}

void WavMasterWriter::AnalyzePcmMetrics(const uint8_t* bytes, uint32_t frameCount, uint64_t qpcUs) {
    const uint32_t ch = m_fmt.channels;
    if (!bytes || frameCount == 0 || ch == 0) return;

    const uint64_t baseFrame = m_framesWritten;
    double localPeak = m_peakAbs;
    double localSumSq = 0.0;

    if (m_fmt.isFloat && m_fmt.bitsPerSample == 32u) {
        const auto* samples = reinterpret_cast<const float*>(bytes);
#pragma loop(no_vector)
        for (uint32_t f = 0; f < frameCount; ++f) {
            bool frameNonZero = false;
#pragma loop(no_vector)
            for (uint32_t c = 0; c < ch; ++c) {
                const double s = static_cast<double>(samples[static_cast<size_t>(f) * ch + c]);
                const double a = std::fabs(s);
                if (a > localPeak) localPeak = a;
                localSumSq += s * s;
                if (a > 1e-6) frameNonZero = true;
            }
            if (frameNonZero && m_firstNonZeroFrame == UINT64_MAX) {
                m_firstNonZeroFrame = baseFrame + f;
                m_firstNonZeroQpcUs = qpcUs;
            }
        }
    } else if (m_fmt.isFloat && m_fmt.bitsPerSample == 64u) {
        const auto* samples = reinterpret_cast<const double*>(bytes);
#pragma loop(no_vector)
        for (uint32_t f = 0; f < frameCount; ++f) {
            bool frameNonZero = false;
#pragma loop(no_vector)
            for (uint32_t c = 0; c < ch; ++c) {
                const double s = samples[static_cast<size_t>(f) * ch + c];
                const double a = std::fabs(s);
                if (a > localPeak) localPeak = a;
                localSumSq += s * s;
                if (a > 1e-6) frameNonZero = true;
            }
            if (frameNonZero && m_firstNonZeroFrame == UINT64_MAX) {
                m_firstNonZeroFrame = baseFrame + f;
                m_firstNonZeroQpcUs = qpcUs;
            }
        }
    } else if (!m_fmt.isFloat && m_fmt.bitsPerSample == 16u) {
        const auto* samples = reinterpret_cast<const int16_t*>(bytes);
        constexpr double kScale = 1.0 / 32768.0;
#pragma loop(no_vector)
        for (uint32_t f = 0; f < frameCount; ++f) {
            bool frameNonZero = false;
#pragma loop(no_vector)
            for (uint32_t c = 0; c < ch; ++c) {
                const double s = static_cast<double>(samples[static_cast<size_t>(f) * ch + c]) * kScale;
                const double a = std::fabs(s);
                if (a > localPeak) localPeak = a;
                localSumSq += s * s;
                if (a > 1e-5) frameNonZero = true;
            }
            if (frameNonZero && m_firstNonZeroFrame == UINT64_MAX) {
                m_firstNonZeroFrame = baseFrame + f;
                m_firstNonZeroQpcUs = qpcUs;
            }
        }
    } else if (!m_fmt.isFloat && m_fmt.bitsPerSample == 24u) {
        constexpr double kScale = 1.0 / 8388608.0;
#pragma loop(no_vector)
        for (uint32_t f = 0; f < frameCount; ++f) {
            bool frameNonZero = false;
#pragma loop(no_vector)
            for (uint32_t c = 0; c < ch; ++c) {
                const size_t off = (static_cast<size_t>(f) * ch + c) * 3u;
                int32_t v = static_cast<int32_t>(bytes[off]) |
                            (static_cast<int32_t>(bytes[off + 1]) << 8) |
                            (static_cast<int32_t>(bytes[off + 2]) << 16);
                if (v & 0x00800000) v |= static_cast<int32_t>(0xFF000000u);
                const double s = static_cast<double>(v) * kScale;
                const double a = std::fabs(s);
                if (a > localPeak) localPeak = a;
                localSumSq += s * s;
                if (a > 1e-6) frameNonZero = true;
            }
            if (frameNonZero && m_firstNonZeroFrame == UINT64_MAX) {
                m_firstNonZeroFrame = baseFrame + f;
                m_firstNonZeroQpcUs = qpcUs;
            }
        }
    } else if (!m_fmt.isFloat && m_fmt.bitsPerSample == 32u) {
        const auto* samples = reinterpret_cast<const int32_t*>(bytes);
        constexpr double kScale = 1.0 / 2147483648.0;
#pragma loop(no_vector)
        for (uint32_t f = 0; f < frameCount; ++f) {
            bool frameNonZero = false;
#pragma loop(no_vector)
            for (uint32_t c = 0; c < ch; ++c) {
                const double s = static_cast<double>(samples[static_cast<size_t>(f) * ch + c]) * kScale;
                const double a = std::fabs(s);
                if (a > localPeak) localPeak = a;
                localSumSq += s * s;
                if (a > 1e-6) frameNonZero = true;
            }
            if (frameNonZero && m_firstNonZeroFrame == UINT64_MAX) {
                m_firstNonZeroFrame = baseFrame + f;
                m_firstNonZeroQpcUs = qpcUs;
            }
        }
    }

    m_peakAbs = localPeak;
    m_sumSq += localSumSq;
    m_totalSamples += static_cast<uint64_t>(frameCount) * static_cast<uint64_t>(ch);
}

bool WavMasterWriter::WriteFrames(
    const void* pcmData, uint32_t frameCount, bool isSilentFlag, uint64_t qpcUs, std::string& outErr)
{
    if (m_file == INVALID_HANDLE_VALUE || m_finalized) {
        outErr = "wav_writer_not_open";
        return false;
    }
    if (frameCount == 0) return true;
    if (isSilentFlag || !pcmData) {
        return WriteSilenceFrames(frameCount, qpcUs, outErr);
    }

    const size_t byteLen = static_cast<size_t>(frameCount) * static_cast<size_t>(m_fmt.blockAlign);
    AnalyzePcmMetrics(static_cast<const uint8_t*>(pcmData), frameCount, qpcUs);
    if (!WriteAllBytes(m_file, pcmData, byteLen, outErr)) {
        return false;
    }
    m_framesWritten += frameCount;
    m_dataBytesWritten += byteLen;
    return true;
}

bool WavMasterWriter::WriteSilenceFrames(uint32_t frameCount, uint64_t /*qpcUs*/, std::string& outErr) {
    if (m_file == INVALID_HANDLE_VALUE || m_finalized) {
        outErr = "wav_writer_not_open";
        return false;
    }
    if (frameCount == 0) return true;

    const size_t totalBytes = static_cast<size_t>(frameCount) * static_cast<size_t>(m_fmt.blockAlign);
    const size_t scratchTarget = std::min<size_t>(totalBytes, 65536u);
    if (m_zeroScratch.size() < scratchTarget) {
        m_zeroScratch.assign(scratchTarget, 0u);
    }
    size_t rem = totalBytes;
    while (rem > 0) {
        const size_t chunk = std::min(rem, m_zeroScratch.size());
        if (!WriteAllBytes(m_file, m_zeroScratch.data(), chunk, outErr)) {
            return false;
        }
        rem -= chunk;
    }
    m_framesWritten += frameCount;
    m_dataBytesWritten += totalBytes;
    m_totalSamples += static_cast<uint64_t>(frameCount) * static_cast<uint64_t>(m_fmt.channels);
    return true;
}

bool WavMasterWriter::TruncateToFrames(uint64_t maxFrames, std::string& outErr) {
    outErr.clear();
    if (m_file == INVALID_HANDLE_VALUE || m_finalized) {
        outErr = "wav_writer_not_open";
        return false;
    }
    if (m_framesWritten <= maxFrames) {
        return true;
    }
    const uint64_t newDataBytes = maxFrames * static_cast<uint64_t>(m_fmt.blockAlign);
    LARGE_INTEGER targetPos{};
    targetPos.QuadPart = static_cast<LONGLONG>(m_headerSize) + static_cast<LONGLONG>(newDataBytes);
    if (!SetFilePointerEx(m_file, targetPos, nullptr, FILE_BEGIN) || !SetEndOfFile(m_file)) {
        outErr = "wav_truncate_failed_" + std::to_string(GetLastError());
        return false;
    }

    const uint64_t prevFirstNonZeroFrame = m_firstNonZeroFrame;
    const uint64_t prevFirstNonZeroQpcUs = m_firstNonZeroQpcUs;
    m_framesWritten     = 0;
    m_dataBytesWritten  = 0;
    m_peakAbs           = 0.0;
    m_sumSq             = 0.0;
    m_totalSamples      = 0;
    m_firstNonZeroFrame = UINT64_MAX;
    m_firstNonZeroQpcUs = 0;

    if (newDataBytes > 0) {
        LARGE_INTEGER dataStart{};
        dataStart.QuadPart = static_cast<LONGLONG>(m_headerSize);
        if (!SetFilePointerEx(m_file, dataStart, nullptr, FILE_BEGIN)) {
            outErr = "wav_truncate_rescan_seek_failed_" + std::to_string(GetLastError());
            m_framesWritten    = maxFrames;
            m_dataBytesWritten = newDataBytes;
            m_totalSamples     = maxFrames * static_cast<uint64_t>(m_fmt.channels);
            (void)SetFilePointerEx(m_file, targetPos, nullptr, FILE_BEGIN);
            return false;
        }
        const uint32_t blockAlign = m_fmt.blockAlign;
        const uint32_t maxChunkFrames = std::max<uint32_t>(1u, 65536u / std::max<uint32_t>(1u, blockAlign));
        std::vector<uint8_t> scanBuf(static_cast<size_t>(maxChunkFrames) * blockAlign);
        uint64_t remFrames = maxFrames;
        while (remFrames > 0) {
            const uint32_t chunkFrames = static_cast<uint32_t>(std::min<uint64_t>(remFrames, maxChunkFrames));
            const DWORD chunkBytes = static_cast<DWORD>(chunkFrames) * static_cast<DWORD>(blockAlign);
            DWORD gotTotal = 0;
            while (gotTotal < chunkBytes) {
                DWORD got = 0;
                if (!ReadFile(m_file, scanBuf.data() + gotTotal, chunkBytes - gotTotal, &got, nullptr) || got == 0) {
                    outErr = "wav_truncate_rescan_read_failed_" + std::to_string(GetLastError());
                    m_framesWritten    = maxFrames;
                    m_dataBytesWritten = newDataBytes;
                    m_totalSamples     = maxFrames * static_cast<uint64_t>(m_fmt.channels);
                    (void)SetFilePointerEx(m_file, targetPos, nullptr, FILE_BEGIN);
                    return false;
                }
                gotTotal += got;
            }
            AnalyzePcmMetrics(scanBuf.data(), chunkFrames, 0u);
            m_framesWritten    += chunkFrames;
            m_dataBytesWritten += chunkBytes;
            remFrames          -= chunkFrames;
        }
        if (m_firstNonZeroFrame != UINT64_MAX && m_firstNonZeroFrame == prevFirstNonZeroFrame) {
            m_firstNonZeroQpcUs = prevFirstNonZeroQpcUs;
        }
        if (!SetFilePointerEx(m_file, targetPos, nullptr, FILE_BEGIN)) {
            outErr = "wav_truncate_seek_eof_failed_" + std::to_string(GetLastError());
            return false;
        }
    }
    return true;
}

bool WavMasterWriter::AdvanceSparseBytesForTest(uint64_t extraZeroBytes, std::string& outErr) {
    if (m_file == INVALID_HANDLE_VALUE || m_finalized) {
        outErr = "wav_writer_not_open";
        return false;
    }
    if (extraZeroBytes == 0 || (extraZeroBytes % m_fmt.blockAlign) != 0) {
        outErr = "sparse_bytes_not_aligned";
        return false;
    }
    DWORD bytesRet = 0;
    if (!DeviceIoControl(m_file, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &bytesRet, nullptr)) {
        outErr = "FSCTL_SET_SPARSE_failed_" + std::to_string(GetLastError());
        return false;
    }
    LARGE_INTEGER dist{};
    dist.QuadPart = static_cast<LONGLONG>(extraZeroBytes);
    if (!SetFilePointerEx(m_file, dist, nullptr, FILE_CURRENT) || !SetEndOfFile(m_file)) {
        outErr = "sparse_extend_failed_" + std::to_string(GetLastError());
        return false;
    }
    const uint64_t extraFrames = extraZeroBytes / m_fmt.blockAlign;
    m_framesWritten += extraFrames;
    m_dataBytesWritten += extraZeroBytes;
    m_totalSamples += extraFrames * static_cast<uint64_t>(m_fmt.channels);
    return true;
}

bool WavMasterWriter::WriteFinalHeader(std::string& outErr) {
    const uint64_t riffSize64 = static_cast<uint64_t>(m_headerSize - 8u) + m_dataBytesWritten;
    const bool useRf64 = (riffSize64 >= 0xFFFFFFFFull) || (m_dataBytesWritten >= 0xFFFFFFFFull);
    m_rf64Promoted = useRf64;

    LARGE_INTEGER zeroPos{};
    if (!SetFilePointerEx(m_file, zeroPos, nullptr, FILE_BEGIN)) {
        outErr = "SetFilePointerEx(0) failed";
        return false;
    }

    if (m_fmt.useExtensible) {
        WavHeaderExt104 hdr{};
        hdr.numChannels        = m_fmt.channels;
        hdr.sampleRate         = m_fmt.sampleRate;
        hdr.blockAlign         = m_fmt.blockAlign;
        hdr.byteRate           = m_fmt.sampleRate * m_fmt.blockAlign;
        hdr.bitsPerSample      = m_fmt.bitsPerSample;
        hdr.validBitsPerSample = m_fmt.validBitsPerSample;
        hdr.channelMask        = m_fmt.channelMask;
        hdr.subFormat          = m_fmt.isFloat ? kSubtypeIeeeFloat : kSubtypePcm;
        if (useRf64) {
            std::memcpy(hdr.riff, "RF64", 4);
            hdr.riffSize = 0xFFFFFFFFu;
            std::memcpy(hdr.ds64OrJunkId, "ds64", 4);
            hdr.riffSize64    = riffSize64;
            hdr.dataSize64    = m_dataBytesWritten;
            hdr.sampleCount64 = m_framesWritten;
            hdr.tableLength   = 0;
            hdr.dataSize      = 0xFFFFFFFFu;
        } else {
            hdr.riffSize = static_cast<uint32_t>(riffSize64);
            hdr.dataSize = static_cast<uint32_t>(m_dataBytesWritten);
        }
        return WriteAllBytes(m_file, &hdr, sizeof(hdr), outErr);
    }

    WavHeaderStd80 hdr{};
    hdr.audioFormat   = m_fmt.isFloat ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    hdr.numChannels   = m_fmt.channels;
    hdr.sampleRate    = m_fmt.sampleRate;
    hdr.blockAlign    = m_fmt.blockAlign;
    hdr.byteRate      = m_fmt.sampleRate * m_fmt.blockAlign;
    hdr.bitsPerSample = m_fmt.bitsPerSample;
    if (useRf64) {
        std::memcpy(hdr.riff, "RF64", 4);
        hdr.riffSize = 0xFFFFFFFFu;
        std::memcpy(hdr.ds64OrJunkId, "ds64", 4);
        hdr.riffSize64    = riffSize64;
        hdr.dataSize64    = m_dataBytesWritten;
        hdr.sampleCount64 = m_framesWritten;
        hdr.tableLength   = 0;
        hdr.dataSize      = 0xFFFFFFFFu;
    } else {
        hdr.riffSize = static_cast<uint32_t>(riffSize64);
        hdr.dataSize = static_cast<uint32_t>(m_dataBytesWritten);
    }
    return WriteAllBytes(m_file, &hdr, sizeof(hdr), outErr);
}

bool WavMasterWriter::Finalize(std::string& outErr) {
    outErr.clear();
    if (m_file == INVALID_HANDLE_VALUE) {
        outErr = "wav_writer_not_open";
        return false;
    }
    if (m_finalized) return true;

    const bool hdrOk = WriteFinalHeader(outErr);
    const bool flushOk = hdrOk && (FlushFileBuffers(m_file) != 0);
    if (hdrOk && !flushOk) {
        outErr = "FlushFileBuffers failed (Win32=" + std::to_string(GetLastError()) + ")";
    }
    CloseHandle(m_file);
    m_file      = INVALID_HANDLE_VALUE;
    m_finalized = true;

    if (!hdrOk || !flushOk) return false;
    if (!VerifyWavFileReadable(m_path, m_headerSize)) {
        outErr = "wav_file_not_readable_after_finalize";
        return false;
    }
    return true;
}

void WavMasterWriter::AbortAndClose() {
    if (m_file != INVALID_HANDLE_VALUE) {
        CloseHandle(m_file);
        m_file = INVALID_HANDLE_VALUE;
    }
    m_finalized = false;
}

WavWriteMetrics WavMasterWriter::GetMetrics() const {
    WavWriteMetrics m{};
    m.framesWritten     = m_framesWritten;
    m.dataBytesWritten  = m_dataBytesWritten;
    m.firstNonZeroFrame = m_firstNonZeroFrame;
    m.firstNonZeroQpcUs = m_firstNonZeroQpcUs;
    m.rf64Promoted      = m_rf64Promoted;
    m.peakDb            = (m_peakAbs > 1e-9) ? (20.0 * std::log10(m_peakAbs)) : -120.0;
    const double rms    = (m_totalSamples > 0) ? std::sqrt(m_sumSq / static_cast<double>(m_totalSamples)) : 0.0;
    m.rmsDb             = (rms > 1e-9) ? (20.0 * std::log10(rms)) : -120.0;
    return m;
}

WavTrackSliceReader::~WavTrackSliceReader() {
    Close();
}

void WavTrackSliceReader::Close() {
    if (m_file != INVALID_HANDLE_VALUE) {
        CloseHandle(m_file);
        m_file = INVALID_HANDLE_VALUE;
    }
    m_fmt         = AudioPcmFormat{};
    m_isRf64      = false;
    m_dataOffset  = 0;
    m_dataBytes   = 0;
    m_totalFrames = 0;
}

bool WavTrackSliceReader::Open(const std::wstring& path, std::string& outErr) {
    Close();
    outErr.clear();
    if (path.empty()) {
        outErr = "empty_wav_read_path";
        return false;
    }
    HANDLE hf = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        outErr = "open_wav_read_failed_" + std::to_string(GetLastError());
        return false;
    }
    LARGE_INTEGER fileSz{};
    if (!GetFileSizeEx(hf, &fileSz) || fileSz.QuadPart < 44) {
        CloseHandle(hf);
        outErr = "wav_file_too_small";
        return false;
    }
    const uint64_t totalFileBytes = static_cast<uint64_t>(fileSz.QuadPart);

    auto readExactAt = [&](uint64_t offset, void* dst, size_t len) -> bool {
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(hf, pos, nullptr, FILE_BEGIN)) return false;
        auto* p = static_cast<uint8_t*>(dst);
        size_t rem = len;
        while (rem > 0) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(rem, 16u * 1024u * 1024u));
            DWORD got = 0;
            if (!ReadFile(hf, p, chunk, &got, nullptr) || got == 0) return false;
            p += got;
            rem -= got;
        }
        return true;
    };

    uint8_t topHdr[12]{};
    if (!readExactAt(0, topHdr, sizeof(topHdr))) {
        CloseHandle(hf);
        outErr = "wav_read_top_header_failed";
        return false;
    }
    const bool isRiff = (std::memcmp(topHdr, "RIFF", 4) == 0);
    const bool isRf64 = (std::memcmp(topHdr, "RF64", 4) == 0);
    if ((!isRiff && !isRf64) || std::memcmp(topHdr + 8, "WAVE", 4) != 0) {
        CloseHandle(hf);
        outErr = "wav_invalid_riff_wave_magic";
        return false;
    }

    uint64_t cursor = 12;
    uint64_t ds64DataSize = 0;
    bool hasDs64 = false;
    bool hasFmt = false;
    bool hasData = false;
    AudioPcmFormat parsedFmt{};
    uint64_t dataOff = 0;
    uint64_t dataBytes = 0;

    while (cursor + 8 <= totalFileBytes && !hasData) {
        uint8_t chHdr[8]{};
        if (!readExactAt(cursor, chHdr, sizeof(chHdr))) break;
        uint32_t chSize = 0;
        std::memcpy(&chSize, chHdr + 4, 4);
        const uint64_t payloadOff = cursor + 8;

        if (std::memcmp(chHdr, "ds64", 4) == 0 && chSize >= 28 && payloadOff + 28 <= totalFileBytes) {
            uint8_t ds[28]{};
            if (!readExactAt(payloadOff, ds, sizeof(ds))) break;
            std::memcpy(&ds64DataSize, ds + 8, 8);
            hasDs64 = true;
        } else if (std::memcmp(chHdr, "fmt ", 4) == 0 && chSize >= 16 && chSize <= 1024 && payloadOff + chSize <= totalFileBytes) {
            std::vector<uint8_t> fmtBuf(std::max<size_t>(chSize, sizeof(WAVEFORMATEX)), 0u);
            if (!readExactAt(payloadOff, fmtBuf.data(), chSize)) break;
            const auto* wf = reinterpret_cast<const WAVEFORMATEX*>(fmtBuf.data());
            if (!AudioPcmFormat::FromWaveFormatEx(wf, parsedFmt, outErr)) {
                CloseHandle(hf);
                return false;
            }
            hasFmt = true;
        } else if (std::memcmp(chHdr, "data", 4) == 0) {
            dataOff = payloadOff;
            dataBytes = (isRf64 && hasDs64 && chSize == 0xFFFFFFFFu) ? ds64DataSize : static_cast<uint64_t>(chSize);
            if (dataOff <= totalFileBytes) {
                dataBytes = std::min(dataBytes, totalFileBytes - dataOff);
            } else {
                dataBytes = 0;
            }
            hasData = true;
            break;
        }

        const uint64_t advance = static_cast<uint64_t>(chSize) + (static_cast<uint64_t>(chSize) & 1ull);
        if (payloadOff + advance <= cursor || payloadOff + advance > totalFileBytes) break;
        cursor = payloadOff + advance;
    }

    if (!hasFmt || !hasData || parsedFmt.blockAlign == 0) {
        CloseHandle(hf);
        outErr = "wav_missing_fmt_or_data_chunk";
        return false;
    }

    m_file        = hf;
    m_fmt         = parsedFmt;
    m_isRf64      = isRf64;
    m_dataOffset  = dataOff;
    m_dataBytes   = dataBytes;
    m_totalFrames = dataBytes / parsedFmt.blockAlign;
    return true;
}

bool WavTrackSliceReader::ReadFramesAt(
    uint64_t              startFrame,
    uint32_t              frameCount,
    std::vector<uint8_t>& outBytes,
    uint32_t&             outFramesRead,
    std::string&          outErr) const
{
    outBytes.clear();
    outFramesRead = 0;
    outErr.clear();
    if (m_file == INVALID_HANDLE_VALUE || m_fmt.blockAlign == 0) {
        outErr = "wav_reader_not_open";
        return false;
    }
    if (frameCount == 0 || startFrame >= m_totalFrames) {
        return true;
    }
    const uint64_t avail = m_totalFrames - startFrame;
    const uint32_t take  = static_cast<uint32_t>(std::min<uint64_t>(frameCount, avail));
    const size_t   bytes = static_cast<size_t>(take) * static_cast<size_t>(m_fmt.blockAlign);
    outBytes.resize(bytes);

    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(m_dataOffset) +
                   static_cast<LONGLONG>(startFrame * static_cast<uint64_t>(m_fmt.blockAlign));
    if (!SetFilePointerEx(m_file, pos, nullptr, FILE_BEGIN)) {
        outBytes.clear();
        outErr = "wav_read_seek_failed_" + std::to_string(GetLastError());
        return false;
    }
    size_t gotTotal = 0;
    while (gotTotal < bytes) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes - gotTotal, 16u * 1024u * 1024u));
        DWORD got = 0;
        if (!ReadFile(m_file, outBytes.data() + gotTotal, chunk, &got, nullptr) || got == 0) {
            outBytes.clear();
            outErr = "wav_read_payload_failed_" + std::to_string(GetLastError());
            return false;
        }
        gotTotal += got;
    }
    outFramesRead = take;
    return true;
}

bool WriteAudioEvidenceSidecarAtomic(const std::wstring& path, const std::string& utf8Content, std::string& outErr) {
    outErr.clear();
    if (path.empty()) {
        outErr = "empty_sidecar_path";
        return false;
    }
    EnsureParentDirsExist(path);
    const std::wstring tmpPath = path + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    HANDLE hf = CreateFileW(
        tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        outErr = "CreateFileW failed for sidecar tmp (Win32=" + std::to_string(GetLastError()) + ")";
        return false;
    }
    bool ok = WriteAllBytes(hf, utf8Content.data(), utf8Content.size(), outErr);
    if (ok && !FlushFileBuffers(hf)) {
        ok = false;
        outErr = "FlushFileBuffers failed for sidecar tmp";
    }
    CloseHandle(hf);
    if (!ok) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        outErr = "MoveFileExW failed for sidecar (Win32=" + std::to_string(GetLastError()) + ")";
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

} // namespace uecap

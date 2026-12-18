#pragma once

#include "simd_pack.h"
#include <windows.h>
#include <stdint.h>
#include <atomic>
#include <string>
#include <vector>

namespace uecap {

struct EncoderConfig {
    std::wstring outputPath;
    std::wstring ffmpegPath;                // Validated trusted ffmpeg.exe; ignored if untrusted override
    std::string  encoder          = "auto"; // "auto", "nvenc", "amf", "qsv", "mf", "software", or exact ffmpeg codec
    std::string  codec            = "auto"; // "auto", "hevc", "h264", "av1"
    std::string  chroma           = "420";  // "420", "422", "444"
    std::string  qualityMode      = "balanced";
    uint32_t     width            = 1920;   // Must be even
    uint32_t     height           = 1080;   // Must be even
    double       fps              = 60.0;
    uint32_t     fpsNum           = 0;      // Canonical rational FPS numerator (0 = derive from fps)
    uint32_t     fpsDen           = 1;      // Canonical rational FPS denominator
    int          qp               = 20;
    bool         lowVram          = false;
    bool         crashSafeMp4     = true;
    bool         faststartMp4     = false;
    std::string  presetOverride;
    std::string  rcOverride;
    int          bitrateKbps      = 0;
    int          maxrateKbps      = 0;
    std::string  multipassOverride;
    int          bframesOverride  = -1;
    int          spatialAq        = -1;
    int          temporalAq       = -1;
    bool         isHdr10Pq        = false;
    bool         realtimeTimeline = false;  // Microsecond Matroska input with an independent nominal frame rate.
    bool         preferAv1Auto    = false;
    simd::OutputPixFmt pixFmt     = simd::OutputPixFmt::NV12;
    uint32_t     adapterVendorId  = 0;      // 0x10DE=NVIDIA, 0x1002=AMD, 0x8086=Intel
    LUID         adapterLuid{};
};

struct EncoderCandidate {
    std::string              name;
    std::string              vendorTag;
    std::vector<std::string> args;
    bool                     qsvChildDevice = false;
    bool                     supports10BitDirect = false;
};

struct DecodedVideoInfo {
    int frames = -1;
    std::string colorSpace;
    std::string colorTrc;
    std::string colorPrim;
    double duration = 0;
};

class EncoderPipe {
public:
    EncoderPipe() = default;
    ~EncoderPipe();

    // Canonical trusted FFmpeg binary resolution (`Practical-Note`):
    // Locks onto host-trusted binary (UECAP_FFMPEG_PATH -> bundled bin -> PATH -> Program Files) and rejects untrusted RPC overrides.
    static std::wstring ResolveTrustedFfmpegExecutable(const std::wstring& hintPath = L"", const std::wstring& modRoot = L"");
    static std::wstring ResolveFfmpegExecutable(const std::wstring& hintPath = L"", const std::wstring& modRoot = L"") {
        return ResolveTrustedFfmpegExecutable(hintPath, modRoot);
    }

    static std::vector<std::string> ProbeAvailableEncoders(
        const std::wstring& ffmpegExe,
        uint32_t            preferredVendorId = 0,
        LUID                adapterLuid = {});

    // Spawns encoder at ACTUAL target dimensions/format/adapter AND verifies Frame 0 ingestion,
    // cascading automatically to the next candidate on failure without dropping Frame 0 (`Perf #2`)!
    bool StartAndWriteFirstFrame(
        const EncoderConfig& cfg,
        const std::wstring&  modRoot,
        const uint8_t*       firstFrameBytes,
        size_t               firstFrameSize,
        int64_t              firstPtsUs,
        std::string&         outSelectedEncoder,
        std::string&         outError,
        uint32_t             handshakeBudgetMs = 12000u);

    static void WarmupProbeCache(
        const EncoderConfig&     cfg,
        const std::wstring&      modRoot,
        uint32_t                 budgetMs = 4000u,
        const std::atomic<bool>* cancelled = nullptr);

    bool Start(const EncoderConfig& cfg, const std::wstring& modRoot, std::string& outSelectedEncoder, std::string& outError);
    bool WriteFrame(const uint8_t* bytes, size_t byteCount, int64_t ptsUs, std::string& outError, ULONGLONG deadline = 0);
    void ForceTerminateChild();
    void ResetCancellation() { m_cancelled.store(false, std::memory_order_release); }
    static bool EnsureParentDirs(const std::wstring& path);
    static DecodedVideoInfo ProbeDecodedVideo(const std::wstring& ffmpeg, const std::wstring& path,
                                              const std::atomic<bool>* cancel = nullptr);
    static bool IsKnownEncoderName(const std::string& encoderName);
    bool VerifyDecodedCount(const std::wstring& ffmpeg, const std::wstring& path, uint64_t expected,
                            std::string* outFailureReason = nullptr);
    bool Stop(uint32_t timeoutMs = 8000, ULONGLONG hardDeadlineMs = 0);

    bool IsRunning() const { return m_running.load(std::memory_order_acquire); }
    int  GetLastExitCode() const { return m_lastExitCode.load(std::memory_order_acquire); }
    uint64_t GetFramesWritten() const { return m_framesWritten.load(std::memory_order_relaxed); }
    uint64_t GetBytesWritten() const { return m_bytesWritten.load(std::memory_order_relaxed); }
    std::string GetActiveEncoder() const;
    std::string GetLastStderrTail() const;

private:
    static std::vector<EncoderCandidate> BuildCascade(const EncoderConfig& cfg);
    static int FindVendorAdapterOrdinal(LUID targetLuid, uint32_t vendorId);
    static bool MicroProbeCandidate(
        const std::wstring&     ffmpegExe,
        const EncoderCandidate& cand,
        simd::OutputPixFmt      pixFmt,
        uint32_t                width,
        uint32_t                height,
        LUID                    adapterLuid,
        std::string&            outProbeErr, const std::atomic<bool>* cancelled = nullptr, ULONGLONG deadline = 0);

    bool TrySpawnCandidate(
        const std::wstring&     ffExe,
        const EncoderConfig&    cfg,
        const EncoderCandidate& cand,
        ULONGLONG               handshakeDeadline,
        std::string&            outError);
    void TerminateCurrentChild();
    bool WritePipeAll(const void* data, size_t len, std::string& outError, ULONGLONG deadline);

    std::atomic<bool>     m_cancelled{false};
    simd::OutputPixFmt    m_inputFormat{};
    std::vector<uint16_t> m_planarInput;
    std::vector<uint8_t>  m_clusterPrefix;
    size_t                m_framePixels = 0;
    mutable SRWLOCK       m_procLock     = SRWLOCK_INIT;
    HANDLE                m_stdinWrite   = nullptr;
    HANDLE                m_writeOvEvt   = nullptr; // Reusable manual-reset OVERLAPPED event (`PERF-03`)
    HANDLE                m_stderrRead   = nullptr;
    HANDLE                m_procHandle   = nullptr;
    HANDLE                m_stderrThread = nullptr;
    bool                  m_timestampedInput = false;
    mutable SRWLOCK       m_stderrLock   = SRWLOCK_INIT;
    std::wstring          m_outputPath;
    std::string           m_stderrBuf;
    std::string           m_activeEncoder;
    std::atomic<uint64_t> m_framesWritten{ 0 };
    std::atomic<uint64_t> m_bytesWritten{ 0 };
    std::atomic<int>      m_lastExitCode{ 0 };
    std::atomic<bool>     m_running{ false };

    static DWORD WINAPI StderrReaderProc(LPVOID param);
};

} // namespace uecap

#pragma once

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <stdint.h>
#include <string>
#include <mutex>

namespace uecap {

struct AudioCaptureStats {
    bool         active            = false;
    bool         ok                = false;
    uint32_t     targetPid         = 0;
    uint64_t     startQpcUs        = 0;
    uint64_t     firstPacketQpcUs   = 0;
    uint64_t     firstDevicePosition = 0;
    uint64_t     firstNonZeroQpcUs = 0;
    uint64_t     endQpcUs          = 0;
    uint64_t     framesWritten     = 0;
    double       durationSec       = 0.0;
    double       peakLinear        = 0.0;
    double       peakDb            = -120.0;
    double       rmsDb             = -120.0;
    std::wstring outputPath;
    std::string  lastError;
};

// Pure WASAPI packet timestamp/devicePosition alignment state machine (48 kHz process-loopback).
// Handles QPC-only loopback (devicePosition==0), advancing devicePosition, stalling/regressing
// devicePosition, and DATA_DISCONTINUITY resets without falsely trimming valid PCM (`F-P2-14`).
struct WasapiPacketAlignResult {
    uint64_t packetUs       = 0;
    uint64_t targetFrame    = 0;
    uint32_t overlapFrames  = 0;
    uint32_t keptFrames     = 0;
    bool     isFirstPacket  = false;
    bool     firstHwClock   = false;
};

struct WasapiPacketAligner {
    uint64_t wavOriginUs       = 0;
    uint64_t firstPacketUs     = 0;
    uint64_t firstPosition     = 0;
    uint64_t anchorPosition    = 0;
    uint64_t anchorUs          = 0;
    uint64_t prevDevPos        = 0;
    uint64_t prevValidPktUs    = 0;
    bool     hasPrevDevPos     = false;
    bool     hasPrevValidPktUs = false;
    bool     hardwareClockSeen = false;
    bool     devicePosAdvances = false;

    explicit WasapiPacketAligner(uint64_t startQpcUs = 0) : wavOriginUs(startQpcUs) {}

    WasapiPacketAlignResult ProcessPacket(
        uint32_t numFrames,
        uint64_t devicePosition,
        uint64_t packetQpc100ns,
        bool     timestampError,
        bool     discont,
        uint64_t nowUs,
        uint64_t totalFrames)
    {
        WasapiPacketAlignResult out{};
        const bool validStamp   = (packetQpc100ns != 0) && !timestampError;
        const uint64_t pktDurUs = uint64_t(numFrames) * 1000000ULL / 48000ULL;
        const uint64_t rawValidUs = validStamp ? (packetQpc100ns / 10ULL) : 0ULL;

        if (discont) {
            // A discontinuity invalidates prior devicePosition continuity until it proves advancement again.
            devicePosAdvances = false;
        } else if (firstPacketUs && totalFrames > 0) {
            if (devicePosAdvances && hasPrevDevPos && devicePosition <= prevDevPos &&
                validStamp && hasPrevValidPktUs && rawValidUs > prevValidPktUs + (pktDurUs / 2ULL))
            {
                devicePosAdvances = false;
                anchorUs          = rawValidUs;
                anchorPosition    = devicePosition;
            } else if (!devicePosAdvances && hasPrevDevPos && devicePosition > prevDevPos &&
                       devicePosition > anchorPosition)
            {
                devicePosAdvances = true;
                if (validStamp) {
                    // Re-anchor cleanly at the recovery packet so any prior QPC-mode advance is preserved.
                    anchorUs       = rawValidUs;
                    anchorPosition = devicePosition;
                }
            }
        }

        const uint64_t packetUs = validStamp ? rawValidUs :
            (!firstPacketUs
             ? (nowUs > pktDurUs ? nowUs - pktDurUs : nowUs)
             : (devicePosAdvances && anchorUs && devicePosition > anchorPosition
                ? anchorUs + (devicePosition - anchorPosition) * 1000000ULL / 48000ULL
                : wavOriginUs + (totalFrames * 1000000ULL) / 48000ULL));

        if (!firstPacketUs) {
            wavOriginUs   = firstPacketUs = packetUs;
            firstPosition = devicePosition;
            out.isFirstPacket = true;
        }
        if (validStamp && !hardwareClockSeen) {
            const uint64_t elapsedFrames = (devicePosAdvances && devicePosition > firstPosition && !discont)
                ? (devicePosition - firstPosition)
                : totalFrames;
            const uint64_t elapsedUs = elapsedFrames * 1000000ULL / 48000ULL;
            if (packetUs >= elapsedUs) wavOriginUs = packetUs - elapsedUs;
            anchorUs          = packetUs;
            anchorPosition    = devicePosition;
            hardwareClockSeen = true;
            out.firstHwClock  = true;
        }
        if (!anchorUs || discont) {
            anchorUs       = packetUs;
            anchorPosition = devicePosition;
        }

        uint64_t target = totalFrames;
        if (devicePosAdvances && !discont && devicePosition >= anchorPosition && anchorUs >= wavOriginUs) {
            target = ((anchorUs - wavOriginUs) * 48000ULL + 500000ULL) / 1000000ULL + (devicePosition - anchorPosition);
        } else if (validStamp) {
            const uint64_t qpcTarget = packetUs > wavOriginUs
                ? ((packetUs - wavOriginUs) * 48000ULL + 500000ULL) / 1000000ULL
                : 0ULL;
            if (qpcTarget > totalFrames + 48ULL || totalFrames > qpcTarget + 96ULL) {
                target = qpcTarget;
            }
        }

        const uint64_t afterPad = (target > totalFrames) ? target : totalFrames;
        const uint32_t overlap = (afterPad > target)
            ? static_cast<uint32_t>(std::min<uint64_t>(numFrames, afterPad - target))
            : 0u;
        const uint32_t kept = numFrames - overlap;

        // While operating in QPC mode (!devicePosAdvances), keep anchor synced to the latest valid packet
        // so a future devicePosition resume never computes a stale anchor offset.
        if (!devicePosAdvances && validStamp) {
            anchorUs       = packetUs;
            anchorPosition = devicePosition;
        }
        prevDevPos    = devicePosition;
        hasPrevDevPos = true;
        if (validStamp) {
            prevValidPktUs    = packetUs;
            hasPrevValidPktUs = true;
        }

        out.packetUs      = packetUs;
        out.targetFrame   = target;
        out.overlapFrames = overlap;
        out.keptFrames    = kept;
        return out;
    }
};

// Zero-Static-Import Windows 10/11 WASAPI Process-Tree Loopback Recorder:
//   - Dynamically resolves `ActivateAudioInterfaceAsync` from `System32\Mmdevapi.dll` and COM init from `System32\ole32.dll`
//     so `ue_capture.dll` keeps zero static `MMDEVAPI.dll` / `OLE32.dll` import dependencies.
//   - Captures ONLY the target game process tree (`PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE`), never desktop bleed!
//   - Pads idle silent packet gaps against hardware QPC so WAV sample offset stays 100% locked to wall-clock QPC.
class ProcessAudioRecorder {
public:
    ProcessAudioRecorder() = default;
    ~ProcessAudioRecorder();

    bool Start(uint32_t targetPid, const std::wstring& outWavPath, double maxDurationSec, std::string& outErr);
    bool Stop(uint32_t timeoutMs = 8000);
    AudioCaptureStats GetStats() const;
    void OverrideFinalStats(bool ok, const std::string& lastError, const std::wstring& outputPath);

    bool IsActive() const { return m_active.load(std::memory_order_acquire); }
    static uint64_t QpcUs();

private:
    static DWORD WINAPI CaptureThreadProc(LPVOID param);
    void RunCaptureLoop();

    std::mutex            m_lifecycle;
    bool StopLocked(uint32_t timeoutMs);
    mutable SRWLOCK       m_lock        = SRWLOCK_INIT;
    HANDLE                m_thread      = nullptr;
    HANDLE                m_readyEvt    = nullptr;
    HANDLE                m_stopEvt     = nullptr;
    std::atomic<bool>     m_active{ false };
    std::atomic<bool>     m_threadWedged{ false };
    uint32_t              m_targetPid   = 0;
    std::wstring          m_outWavPath;
    double                m_maxSec      = 600.0;
    bool                  m_startOk     = false;
    std::string           m_startErr;
    AudioCaptureStats     m_stats{};
};

} // namespace uecap

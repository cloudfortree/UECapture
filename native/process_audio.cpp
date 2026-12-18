#include "qpc_clock.h"
#include "process_audio.h"
#include "encoder_pipe.h"
#include "minhook_lite.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmreg.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace uecap {

namespace {

using PFN_ActivateAudioInterfaceAsync = HRESULT(STDAPICALLTYPE*)(
    LPCWSTR, REFIID, PROPVARIANT*, IActivateAudioInterfaceCompletionHandler*, IActivateAudioInterfaceAsyncOperation**);
using PFN_CoInitializeEx   = HRESULT(STDAPICALLTYPE*)(LPVOID, DWORD);
using PFN_CoUninitialize   = void(STDAPICALLTYPE*)(void);

// Minimal free-threaded COM completion handler implementing `IActivateAudioInterfaceCompletionHandler` + `IAgileObject`
// directly without linking `ole32.lib` / WRL `FtmBase`!
class AgileActivateAudioHandler final : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    AgileActivateAudioHandler() {
        m_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    ~AgileActivateAudioHandler() {
        if (m_evt) CloseHandle(m_evt);
        if (m_client) m_client->Release();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *ppvObject = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IAgileObject)) {
            *ppvObject = static_cast<IAgileObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
    }

    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
        if (r == 0) delete this;
        return r;
    }

    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
        HRESULT hrActivate = E_FAIL;
        IUnknown* unk = nullptr;
        HRESULT hr = op ? op->GetActivateResult(&hrActivate, &unk) : E_POINTER;
        if (SUCCEEDED(hr) && SUCCEEDED(hrActivate) && unk) {
            unk->QueryInterface(__uuidof(IAudioClient), reinterpret_cast<void**>(&m_client));
        }
        if (unk) unk->Release();
        m_hr = SUCCEEDED(hr) ? hrActivate : hr;
        if (m_evt) SetEvent(m_evt);
        return S_OK;
    }

    HRESULT WaitAndTake(HANDLE stopEvt, IAudioClient** outClient, DWORD timeoutMs = 8000) {
        HANDLE handles[2] = { m_evt, stopEvt };
        const DWORD hCount = stopEvt ? 2u : 1u;
        DWORD w = WaitForMultipleObjects(hCount, handles, FALSE, timeoutMs);
        if (w != WAIT_OBJECT_0) {
            return (w == WAIT_OBJECT_0 + 1) ? E_ABORT : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        if (FAILED(m_hr) || !m_client) {
            return FAILED(m_hr) ? m_hr : E_FAIL;
        }
        *outClient = m_client;
        m_client = nullptr;
        return S_OK;
    }

private:
    volatile LONG m_refCount = 1;
    HANDLE        m_evt      = nullptr;
    HRESULT       m_hr       = E_FAIL;
    IAudioClient* m_client   = nullptr;
};

#pragma pack(push, 1)
struct WavFloatHeader {
    char     riff[4]         = { 'R', 'I', 'F', 'F' };
    uint32_t riffSize        = 0;
    char     wave[4]         = { 'W', 'A', 'V', 'E' };
    // Reserved 28-byte EBU Tech 3306 placeholder (`JUNK` under 4 GiB, promoted in-place to `ds64` + `RF64` above 4 GiB)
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
#pragma pack(pop)
static_assert(sizeof(WavFloatHeader) == 80, "WavFloatHeader must be 80 bytes for RIFF/RF64 layout");

std::string FormatAudioHr(const char* prefix, HRESULT hr) {
    char buf[128]{};
    std::snprintf(buf, sizeof(buf), "%s (0x%08X)", prefix, static_cast<unsigned>(hr));
    return buf;
}

bool VerifyAudioFileReady(const std::wstring& path) {
    for (int i = 0; i < 40; ++i) {
        HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            BOOL okSz = GetFileSizeEx(hf, &sz);
            CloseHandle(hf);
            if (okSz && sz.QuadPart >= static_cast<LONGLONG>(sizeof(WavFloatHeader))) {
                return true;
            }
        }
        Sleep(20);
    }
    return false;
}

} // namespace

uint64_t ProcessAudioRecorder::QpcUs() { return QpcMicroseconds(); }

ProcessAudioRecorder::~ProcessAudioRecorder() {
    Stop(5000);
}

bool ProcessAudioRecorder::Start(uint32_t targetPid, const std::wstring& outWavPath, double maxDurationSec, std::string& outErr) {
    std::lock_guard guard(m_lifecycle);
    if (!EncoderPipe::EnsureParentDirs(outWavPath)) { outErr = "Cannot create WAV directory"; return false; }
    if (m_threadWedged.load(std::memory_order_acquire)) {
        outErr = "Previous audio capture thread did not exit cleanly; refusing reuse.";
        return false;
    }
    if (!StopLocked(5000)) {
        outErr = "Previous audio capture thread failed to stop within timeout.";
        return false;
    }
    if (outWavPath.empty()) {
        outErr = "Audio output WAV path is empty.";
        return false;
    }

    m_targetPid  = (targetPid == 0) ? GetCurrentProcessId() : targetPid;
    m_outWavPath = outWavPath;
    // `maxDurationSec <= 0.0` runs unbounded until explicit `Stop()` (used by video-coupled sessions and manual capture).
    m_maxSec     = (maxDurationSec > 0.0) ? std::max(maxDurationSec, 0.5) : 0.0;
    m_startOk    = false;
    m_startErr.clear();

    {
        AcquireSRWLockExclusive(&m_lock);
        m_stats            = AudioCaptureStats{};
        m_stats.targetPid  = m_targetPid;
        m_stats.outputPath = m_outWavPath;
        ReleaseSRWLockExclusive(&m_lock);
    }

    m_readyEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_stopEvt  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_readyEvt || !m_stopEvt) {
        if (m_readyEvt) { CloseHandle(m_readyEvt); m_readyEvt = nullptr; }
        if (m_stopEvt)  { CloseHandle(m_stopEvt);  m_stopEvt  = nullptr; }
        outErr = "CreateEventW failed for ProcessAudioRecorder.";
        return false;
    }

    m_active.store(true, std::memory_order_release);
    m_thread = CreateThread(nullptr, 0, CaptureThreadProc, this, 0, nullptr);
    if (!m_thread) {
        m_active.store(false, std::memory_order_release);
        CloseHandle(m_readyEvt); m_readyEvt = nullptr;
        CloseHandle(m_stopEvt);  m_stopEvt  = nullptr;
        outErr = "CreateThread failed for ProcessAudioRecorder.";
        return false;
    }

    DWORD waitRes = WaitForSingleObject(m_readyEvt, 9000);
    if (waitRes != WAIT_OBJECT_0 || !m_startOk) {
        AcquireSRWLockShared(&m_lock);
        outErr = m_startErr.empty() ? "Timed out waiting for WASAPI Process Loopback activation." : m_startErr;
        ReleaseSRWLockShared(&m_lock);
        StopLocked(3000);
        return false;
    }
    return true;
}

bool ProcessAudioRecorder::Stop(uint32_t timeoutMs) {
    std::lock_guard guard(m_lifecycle);
    return StopLocked(timeoutMs);
}

bool ProcessAudioRecorder::StopLocked(uint32_t timeoutMs) {
    if (m_stopEvt) {
        SetEvent(m_stopEvt);
    }
    if (m_thread) {
        DWORD w = WaitForSingleObject(m_thread, timeoutMs);
        if (w != WAIT_OBJECT_0) {
            // Never close event handles or reuse object if background thread has not provably exited (`Safety #7`)!
            m_threadWedged.store(true, std::memory_order_release);
            return false;
        }
        CloseHandle(m_thread);
        m_thread = nullptr;
    }
    if (m_readyEvt) { CloseHandle(m_readyEvt); m_readyEvt = nullptr; }
    if (m_stopEvt)  { CloseHandle(m_stopEvt);  m_stopEvt  = nullptr; }
    m_active.store(false, std::memory_order_release);

    std::wstring wavCopy;
    bool wasOk = false;
    AcquireSRWLockShared(&m_lock);
    wavCopy = m_stats.outputPath;
    wasOk   = m_stats.ok && m_stats.framesWritten > 0;
    ReleaseSRWLockShared(&m_lock);

    if (wasOk && !wavCopy.empty()) {
        if (!VerifyAudioFileReady(wavCopy)) {
            AcquireSRWLockExclusive(&m_lock);
            m_stats.ok = false;
            if (m_stats.lastError.empty()) m_stats.lastError = "audio_wav_flush_barrier_failed";
            ReleaseSRWLockExclusive(&m_lock);
        }
    }
    return true;
}

AudioCaptureStats ProcessAudioRecorder::GetStats() const {
    AcquireSRWLockShared(&m_lock);
    AudioCaptureStats copy = m_stats;
    copy.active = m_active.load(std::memory_order_acquire);
    ReleaseSRWLockShared(&m_lock);
    return copy;
}

void ProcessAudioRecorder::OverrideFinalStats(bool ok, const std::string& lastError, const std::wstring& outputPath) {
    AcquireSRWLockExclusive(&m_lock);
    if (!m_active.load(std::memory_order_acquire) && !m_stats.active) {
        m_stats.ok         = ok;
        m_stats.lastError  = lastError;
        m_stats.outputPath = outputPath;
    }
    ReleaseSRWLockExclusive(&m_lock);
}

DWORD WINAPI ProcessAudioRecorder::CaptureThreadProc(LPVOID param) {
    auto* self = static_cast<ProcessAudioRecorder*>(param);
    self->RunCaptureLoop();
    return 0;
}

void ProcessAudioRecorder::RunCaptureLoop() {
    auto failStart = [&](const std::string& msg) {
        AcquireSRWLockExclusive(&m_lock);
        m_startErr        = msg;
        m_stats.ok        = false;
        m_stats.active    = false;
        m_stats.lastError = msg;
        ReleaseSRWLockExclusive(&m_lock);
        m_active.store(false, std::memory_order_release);
        if (m_readyEvt) SetEvent(m_readyEvt);
    };

    HMODULE hMmdev = hook::LoadSystem32Module(L"Mmdevapi.dll");
    HMODULE hOle32 = hook::LoadSystem32Module(L"ole32.dll");
    auto fnActivate = hMmdev ? reinterpret_cast<PFN_ActivateAudioInterfaceAsync>(GetProcAddress(hMmdev, "ActivateAudioInterfaceAsync")) : nullptr;
    auto fnCoInit   = hOle32 ? reinterpret_cast<PFN_CoInitializeEx>(GetProcAddress(hOle32, "CoInitializeEx")) : nullptr;
    auto fnCoUninit = hOle32 ? reinterpret_cast<PFN_CoUninitialize>(GetProcAddress(hOle32, "CoUninitialize")) : nullptr;

    if (!fnActivate || !fnCoInit || !fnCoUninit) {
        failStart("System32 Mmdevapi.dll!ActivateAudioInterfaceAsync unavailable on this OS build.");
        return;
    }

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    HRESULT hrCo = fnCoInit(nullptr, COINIT_MULTITHREADED);
    const bool needCoUninit = SUCCEEDED(hrCo);

    AUDIOCLIENT_ACTIVATION_PARAMS actParams{};
    actParams.ActivationType                            = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    actParams.ProcessLoopbackParams.TargetProcessId     = m_targetPid;
    actParams.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT pv{};
    pv.vt            = VT_BLOB;
    pv.blob.cbSize   = sizeof(actParams);
    pv.blob.pBlobData= reinterpret_cast<BYTE*>(&actParams);

    auto* handler = new AgileActivateAudioHandler();
    IActivateAudioInterfaceAsyncOperation* asyncOp = nullptr;
    HRESULT hr = fnActivate(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        __uuidof(IAudioClient),
        &pv,
        handler,
        &asyncOp);
    if (FAILED(hr)) {
        handler->Release();
        failStart(FormatAudioHr("ActivateAudioInterfaceAsync failed", hr));
        if (needCoUninit) fnCoUninit();
        return;
    }

    IAudioClient* client = nullptr;
    hr = handler->WaitAndTake(m_stopEvt, &client, 8000);
    if (asyncOp) asyncOp->Release();
    handler->Release();
    if (FAILED(hr) || !client) {
        failStart(FormatAudioHr("WASAPI Process Loopback activation failed", hr));
        if (needCoUninit) fnCoUninit();
        return;
    }

    WAVEFORMATEX wfx{};
    wfx.wFormatTag      = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = 48000;
    wfx.wBitsPerSample  = 32;
    wfx.nBlockAlign     = 8;
    wfx.nAvgBytesPerSec = 48000 * 8;
    wfx.cbSize          = 0;

    const DWORD streamFlags =
        AUDCLNT_STREAMFLAGS_LOOPBACK |
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, 200000 /* 20ms */, 0, &wfx, nullptr);
    if (FAILED(hr)) {
        client->Release();
        failStart(FormatAudioHr("IAudioClient::Initialize failed", hr));
        if (needCoUninit) fnCoUninit();
        return;
    }

    HANDLE hAudioEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!hAudioEvt || FAILED(client->SetEventHandle(hAudioEvt))) {
        if (hAudioEvt) CloseHandle(hAudioEvt);
        client->Release();
        failStart("IAudioClient::SetEventHandle failed");
        if (needCoUninit) fnCoUninit();
        return;
    }

    IAudioCaptureClient* cap = nullptr;
    hr = client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&cap));
    if (FAILED(hr) || !cap) {
        CloseHandle(hAudioEvt);
        client->Release();
        failStart(FormatAudioHr("GetService(IAudioCaptureClient) failed", hr));
        if (needCoUninit) fnCoUninit();
        return;
    }

    FILE* fp = _wfopen(m_outWavPath.c_str(), L"wb");
    if (!fp) {
        cap->Release();
        CloseHandle(hAudioEvt);
        client->Release();
        failStart("Failed to open output WAV file for writing");
        if (needCoUninit) fnCoUninit();
        return;
    }

    WavFloatHeader hdr{};
    bool writeOk = (std::fwrite(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr));
    HRESULT streamHr = S_OK;

    hr = client->Start();
    if (FAILED(hr)) {
        std::fclose(fp);
        cap->Release();
        CloseHandle(hAudioEvt);
        client->Release();
        failStart(FormatAudioHr("IAudioClient::Start failed", hr));
        if (needCoUninit) fnCoUninit();
        return;
    }

    const uint64_t startQpcUs = QpcUs();
    WasapiPacketAligner aligner(startQpcUs);
    uint64_t firstNonZeroUs   = 0;
    uint64_t totalFrames      = 0;
    double   peakAbs          = 0.0;
    double   sumSq            = 0.0;
    std::vector<float> zeroBuf(4800 * 2, 0.0f);
    auto padTo = [&](uint64_t target) {
        while (writeOk && target > totalFrames) {
            size_t count = static_cast<size_t>(std::min<uint64_t>(target - totalFrames, 4800));
            if (std::fwrite(zeroBuf.data(), sizeof(float) * 2, count, fp) != count) {
                writeOk = false;
                break;
            }
            totalFrames += count;
        }
    };
    const uint64_t maxDurUs   = (m_maxSec > 0.0) ? static_cast<uint64_t>(m_maxSec * 1000000.0) : UINT64_MAX;

    {
        AcquireSRWLockExclusive(&m_lock);
        m_stats.ok         = true;
        m_stats.active     = true;
        m_stats.startQpcUs = startQpcUs;
        ReleaseSRWLockExclusive(&m_lock);
    }

    m_startOk = true;
    SetEvent(m_readyEvt);

    HANDLE waitHandles[2] = { m_stopEvt, hAudioEvt };

    while (true) {
        DWORD w = WaitForMultipleObjects(2, waitHandles, FALSE, 10);
        const uint64_t nowUs = QpcUs();

        UINT32 pktFrames = 0;
        while (writeOk) {
            const HRESULT nextHr = cap->GetNextPacketSize(&pktFrames);
            if (FAILED(nextHr)) {
                streamHr = nextHr;
                break;
            }
            if (pktFrames == 0) break;
            BYTE*  pData     = nullptr;
            UINT32 numFrames = 0;
            DWORD  flags     = 0;
            UINT64 devicePosition = 0, packetQpc100ns = 0;
            const HRESULT getHr = cap->GetBuffer(&pData, &numFrames, &flags, &devicePosition, &packetQpc100ns);
            if (SUCCEEDED(getHr) && numFrames > 0) {
                const bool tsErr   = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) != 0;
                const bool discont = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
                const auto aligned = aligner.ProcessPacket(
                    numFrames, devicePosition, packetQpc100ns, tsErr, discont, nowUs, totalFrames);
                if (aligned.isFirstPacket) {
                    AcquireSRWLockExclusive(&m_lock);
                    m_stats.startQpcUs          = aligner.wavOriginUs;
                    m_stats.firstPacketQpcUs    = (!tsErr && packetQpc100ns) ? aligned.packetUs : 0;
                    m_stats.firstDevicePosition = aligner.firstPosition;
                    ReleaseSRWLockExclusive(&m_lock);
                }
                if (aligned.firstHwClock) {
                    AcquireSRWLockExclusive(&m_lock);
                    m_stats.startQpcUs       = aligner.wavOriginUs;
                    m_stats.firstPacketQpcUs = aligned.packetUs;
                    ReleaseSRWLockExclusive(&m_lock);
                }
                padTo(aligned.targetFrame);
                const UINT32 overlap = aligned.overlapFrames;
                const UINT32 kept    = aligned.keptFrames;
                if (pData) pData += static_cast<size_t>(overlap) * 8;
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !pData) {
                    UINT32 rem = kept;
                    while (writeOk && rem > 0) {
                        UINT32 chunk = (rem > 4800) ? 4800 : rem;
                        if (std::fwrite(zeroBuf.data(), sizeof(float) * 2, chunk, fp) != chunk) {
                            writeOk = false;
                            break;
                        }
                        rem -= chunk;
                    }
                } else {
                    const float* fSamples = reinterpret_cast<const float*>(pData);
                    const size_t totalSmp = static_cast<size_t>(kept) * 2;
                    for (size_t k = 0; k < totalSmp; ++k) {
                        const double v = std::fabs(static_cast<double>(fSamples[k]));
                        if (v > peakAbs) peakAbs = v;
                        if (firstNonZeroUs == 0 && v > 1e-5) {
                            firstNonZeroUs = aligned.packetUs + (overlap + k / 2) * 1000000 / 48000;
                        }
                        sumSq += v * v;
                    }
                    if (kept > 0 && std::fwrite(pData, sizeof(float) * 2, kept, fp) != kept) {
                        writeOk = false;
                    }
                }
                if (writeOk) totalFrames += kept;
                cap->ReleaseBuffer(numFrames);
            } else {
                if (FAILED(getHr)) streamHr = getHr;
                break;
            }
        }

        if (FAILED(streamHr) || !writeOk) {
            break;
        }

        if (w == WAIT_OBJECT_0 || WaitForSingleObject(m_stopEvt, 0) == WAIT_OBJECT_0) {
            break;
        }
        if (maxDurUs != UINT64_MAX && (nowUs - startQpcUs >= maxDurUs)) {
            break;
        }
    }

    const uint64_t endQpcUs      = QpcUs();
    if (SUCCEEDED(streamHr) && writeOk && endQpcUs > aligner.wavOriginUs) {
        padTo((endQpcUs - aligner.wavOriginUs) * 48000 / 1000000);
    }

    client->Stop();

    const uint64_t rawBytes64     = totalFrames * 8ULL;
    const uint64_t riffPayload64  = (sizeof(WavFloatHeader) - 8ULL) + rawBytes64;
    if (riffPayload64 <= 0xFFFFFFFFULL) {
        hdr.riffSize      = static_cast<uint32_t>(riffPayload64);
        hdr.dataSize      = static_cast<uint32_t>(rawBytes64);
    } else {
        // Promote header in-place to standard EBU Tech 3306 RF64 for >4 GiB (>3.1 hour) 48kHz stereo float32 captures.
        hdr.riff[0]         = 'R'; hdr.riff[1]         = 'F'; hdr.riff[2]         = '6'; hdr.riff[3]         = '4';
        hdr.riffSize        = 0xFFFFFFFFu;
        hdr.ds64OrJunkId[0] = 'd'; hdr.ds64OrJunkId[1] = 's'; hdr.ds64OrJunkId[2] = '6'; hdr.ds64OrJunkId[3] = '4';
        hdr.ds64OrJunkSize  = 28u;
        hdr.riffSize64      = riffPayload64;
        hdr.dataSize64      = rawBytes64;
        hdr.sampleCount64   = totalFrames;
        hdr.tableLength     = 0u;
        hdr.dataSize        = 0xFFFFFFFFu;
    }
    if (_fseeki64(fp, 0, SEEK_SET) != 0 ||
        std::fwrite(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr) ||
        std::fflush(fp) != 0 ||
        std::ferror(fp) != 0)
    {
        writeOk = false;
    }
    if (std::fclose(fp) != 0) {
        writeOk = false;
    }

    const double rms    = (totalFrames > 0) ? std::sqrt(sumSq / static_cast<double>(totalFrames * 2ULL)) : 0.0;
    const double peakDb = (peakAbs > 1e-9) ? (20.0 * std::log10(peakAbs)) : -120.0;
    const double rmsDb  = (rms > 1e-9)     ? (20.0 * std::log10(rms))     : -120.0;
    const double durSec = static_cast<double>(totalFrames) / 48000.0;
    const bool finalOk  = SUCCEEDED(streamHr) && writeOk;

    {
        AcquireSRWLockExclusive(&m_lock);
        m_stats.active            = false;
        m_stats.ok                = finalOk;
        if (!finalOk && m_stats.lastError.empty()) {
            m_stats.lastError = FAILED(streamHr)
                ? FormatAudioHr("WASAPI capture interrupted", streamHr)
                : "WAV file write/flush failed";
        }
        m_stats.endQpcUs          = endQpcUs;
        m_stats.firstNonZeroQpcUs = firstNonZeroUs;
        m_stats.framesWritten     = totalFrames;
        m_stats.durationSec       = durSec;
        m_stats.peakLinear        = peakAbs;
        m_stats.peakDb            = peakDb;
        m_stats.rmsDb             = rmsDb;
        ReleaseSRWLockExclusive(&m_lock);
    }

    m_active.store(false, std::memory_order_release);
    cap->Release();
    CloseHandle(hAudioEvt);
    client->Release();
    if (needCoUninit) fnCoUninit();
}

} // namespace uecap

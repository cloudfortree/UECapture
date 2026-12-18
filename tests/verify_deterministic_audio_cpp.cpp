#include "ue_capture_audio_abi.h"
#include "wav_master_writer.h"
#include "process_audio.h"

#include <audioclient.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mmreg.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr double kPi = 3.14159265358979323846;

volatile int g_synthWasapiSink = 0;

std::string CmdJson(HMODULE hMod, const std::string& req) {
    using PFN_Cmd = int(__cdecl*)(const char*, char*, int);
    auto fn = reinterpret_cast<PFN_Cmd>(GetProcAddress(hMod, "uecap_command_json"));
    if (!fn) return {};
    std::vector<char> buf(65536, '\0');
    fn(req.c_str(), buf.data(), static_cast<int>(buf.size()));
    return std::string(buf.data());
}

std::string EscapeJsonPath(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else out.push_back(c);
    }
    return out;
}

bool Contains(const std::string& s, const char* sub) {
    return s.find(sub) != std::string::npos;
}

std::string ReadTextFile(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

// Reads raw PCM samples from a standard 80-byte or 104-byte WAV produced by WavMasterWriter.
struct ParsedWav {
    uint32_t sampleRate    = 0;
    uint16_t channels      = 0;
    uint16_t bitsPerSample = 0;
    uint16_t audioFormat   = 0;
    uint32_t channelMask   = 0;
    bool     isRf64        = false;
    uint64_t dataBytes     = 0;
    std::vector<uint8_t> pcm;
};

bool ParseWavFile(const fs::path& p, ParsedWav& out, bool readPcm = true) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return false;
    uint8_t hdr[104]{};
    ifs.read(reinterpret_cast<char*>(hdr), 12);
    if (ifs.gcount() < 12) return false;
    out.isRf64 = (std::memcmp(hdr, "RF64", 4) == 0);
    if (!out.isRf64 && std::memcmp(hdr, "RIFF", 4) != 0) return false;
    if (std::memcmp(hdr + 8, "WAVE", 4) != 0) return false;

    uint64_t ds64DataSize = 0;
    while (ifs) {
        char cid[4]{};
        uint32_t csz = 0;
        ifs.read(cid, 4);
        ifs.read(reinterpret_cast<char*>(&csz), 4);
        if (ifs.gcount() < 4) break;
        if (std::memcmp(cid, "ds64", 4) == 0 && csz >= 24) {
            uint64_t riff64 = 0, data64 = 0, smp64 = 0;
            ifs.read(reinterpret_cast<char*>(&riff64), 8);
            ifs.read(reinterpret_cast<char*>(&data64), 8);
            ifs.read(reinterpret_cast<char*>(&smp64), 8);
            ds64DataSize = data64;
            if (csz > 24) ifs.seekg(csz - 24, std::ios::cur);
        } else if (std::memcmp(cid, "fmt ", 4) == 0 && csz >= 16) {
            std::vector<uint8_t> fb(csz);
            ifs.read(reinterpret_cast<char*>(fb.data()), csz);
            std::memcpy(&out.audioFormat, fb.data() + 0, 2);
            std::memcpy(&out.channels, fb.data() + 2, 2);
            std::memcpy(&out.sampleRate, fb.data() + 4, 4);
            std::memcpy(&out.bitsPerSample, fb.data() + 14, 2);
            if (out.audioFormat == WAVE_FORMAT_EXTENSIBLE && csz >= 40) {
                std::memcpy(&out.channelMask, fb.data() + 20, 4);
            }
        } else if (std::memcmp(cid, "data", 4) == 0) {
            out.dataBytes = (csz == 0xFFFFFFFFu && ds64DataSize > 0) ? ds64DataSize : static_cast<uint64_t>(csz);
            if (readPcm && out.dataBytes < 128ull * 1024ull * 1024ull) {
                out.pcm.resize(static_cast<size_t>(out.dataBytes));
                ifs.read(reinterpret_cast<char*>(out.pcm.data()), static_cast<std::streamsize>(out.dataBytes));
            }
            return true;
        } else {
            ifs.seekg(csz, std::ios::cur);
        }
    }
    return false;
}

// --- Realistic Synthetic WASAPI eRender COM Implementation (distinct noinline bodies -> 0 ICF folding!) ---

class SynthAudioClock final : public IAudioClock {
public:
    explicit SynthAudioClock(uint32_t sampleRate) : m_freq(sampleRate) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioClock)) {
            *ppv = static_cast<IAudioClock*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    __declspec(noinline) STDMETHODIMP_(ULONG) Release() override {
        g_synthWasapiSink += 3;
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    __declspec(noinline) STDMETHODIMP GetFrequency(UINT64* pu64Frequency) override {
        g_synthWasapiSink += 5;
        if (!pu64Frequency) return E_POINTER;
        *pu64Frequency = m_freq;
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetPosition(UINT64* pu64Position, UINT64* pu64QPCPosition) override {
        g_synthWasapiSink += 7;
        if (!pu64Position) return E_POINTER;
        *pu64Position = m_hwPos.load(std::memory_order_acquire);
        if (pu64QPCPosition) {
            LARGE_INTEGER c{};
            QueryPerformanceCounter(&c);
            *pu64QPCPosition = static_cast<UINT64>(c.QuadPart);
        }
        return S_OK;
    }
    STDMETHODIMP GetCharacteristics(DWORD* pdwCharacteristics) override {
        if (!pdwCharacteristics) return E_POINTER;
        *pdwCharacteristics = 0;
        return S_OK;
    }

    std::atomic<uint64_t> m_hwPos{ 0 };

private:
    volatile LONG m_ref  = 1;
    uint64_t      m_freq = 48000;
};

class SynthAudioRenderClient final : public IAudioRenderClient {
public:
    SynthAudioRenderClient(
        uint32_t maxFrames,
        uint16_t blockAlign,
        SynthAudioClock* clk,
        std::atomic<uint32_t>* hwPadding,
        uint32_t hwBufferFrames = 0,
        uint32_t periodFrames = 0)
        : m_buf(static_cast<size_t>(maxFrames) * blockAlign, 0u)
        , m_blockAlign(blockAlign)
        , m_clk(clk)
        , m_hwPadding(hwPadding)
        , m_hwBufferFrames(hwBufferFrames)
        , m_periodFrames(periodFrames)
    {
        if (m_clk) m_clk->AddRef();
    }
    ~SynthAudioRenderClient() {
        if (m_clk) m_clk->Release();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioRenderClient)) {
            *ppv = static_cast<IAudioRenderClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    __declspec(noinline) STDMETHODIMP_(ULONG) Release() override {
        g_synthWasapiSink += 11;
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    __declspec(noinline) STDMETHODIMP GetBuffer(UINT32 numFramesRequested, BYTE** ppData) override {
        g_synthWasapiSink += 13 + static_cast<int>(numFramesRequested & 0x7);
        if (!ppData) return E_POINTER;
        const size_t need = static_cast<size_t>(numFramesRequested) * m_blockAlign;
        if (need > m_buf.size()) return AUDCLNT_E_BUFFER_TOO_LARGE;
        const bool strict = m_strictHardwareContract.load(std::memory_order_acquire);
        if (numFramesRequested > 0) {
            if (m_bufferInFlight.exchange(true, std::memory_order_acq_rel)) {
                m_outOfOrderErrors.fetch_add(1, std::memory_order_acq_rel);
                if (strict) return AUDCLNT_E_OUT_OF_ORDER;
            }
            if (strict && m_hwPadding && m_hwBufferFrames > 0) {
                const uint32_t pad = std::min(m_hwBufferFrames, m_hwPadding->load(std::memory_order_acquire));
                if (pad + numFramesRequested > m_hwBufferFrames) {
                    m_bufferInFlight.store(false, std::memory_order_release);
                    m_bufferTooLargeErrors.fetch_add(1, std::memory_order_acq_rel);
                    return AUDCLNT_E_BUFFER_TOO_LARGE;
                }
            }
            if (strict && m_periodFrames > 0 && (numFramesRequested % m_periodFrames) != 0) {
                m_nonQuantumWrites.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        *ppData = m_buf.data();
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP ReleaseBuffer(UINT32 numFramesWritten, DWORD dwFlags) override {
        g_synthWasapiSink += 17 + static_cast<int>((numFramesWritten + dwFlags) & 0x7);
        m_hwTotalFrames.fetch_add(numFramesWritten, std::memory_order_acq_rel);
        if (m_hwPadding) m_hwPadding->fetch_add(numFramesWritten, std::memory_order_acq_rel);
        if (m_clk) m_clk->m_hwPos.fetch_add(numFramesWritten, std::memory_order_acq_rel);
        if ((dwFlags & AUDCLNT_BUFFERFLAGS_SILENT) != 0) {
            m_hwSilentFrames.fetch_add(numFramesWritten, std::memory_order_acq_rel);
        } else {
            const size_t bytes = static_cast<size_t>(numFramesWritten) * m_blockAlign;
            bool nz = false;
            for (size_t i = 0; i < bytes; ++i) {
                if (m_buf[i] != 0) { nz = true; break; }
            }
            if (nz) m_hwNonZeroFrames.fetch_add(numFramesWritten, std::memory_order_acq_rel);
        }
        m_bufferInFlight.store(false, std::memory_order_release);
        return S_OK;
    }

    std::atomic<uint64_t> m_hwTotalFrames{ 0 };
    std::atomic<uint64_t> m_hwSilentFrames{ 0 };
    std::atomic<uint64_t> m_hwNonZeroFrames{ 0 };
    std::atomic<bool>     m_strictHardwareContract{ false };
    std::atomic<bool>     m_bufferInFlight{ false };
    std::atomic<uint32_t> m_outOfOrderErrors{ 0 };
    std::atomic<uint32_t> m_bufferTooLargeErrors{ 0 };
    std::atomic<uint32_t> m_nonQuantumWrites{ 0 };

private:
    volatile LONG        m_ref        = 1;
    std::vector<uint8_t> m_buf;
    uint16_t               m_blockAlign     = 8;
    SynthAudioClock*       m_clk            = nullptr;
    std::atomic<uint32_t>* m_hwPadding      = nullptr;
    uint32_t               m_hwBufferFrames = 0;
    uint32_t               m_periodFrames   = 0;
};

class SynthAudioClient final : public IAudioClient3 {
public:
    SynthAudioClient() = default;
    ~SynthAudioClient() {
        StopHwTimer();
        if (m_rc) m_rc->Release();
        if (m_clk) m_clk->Release();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioClient) ||
            riid == __uuidof(IAudioClient2) || riid == __uuidof(IAudioClient3))
        {
            *ppv = static_cast<IAudioClient3*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    __declspec(noinline) STDMETHODIMP_(ULONG) Release() override {
        g_synthWasapiSink += 19;
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    __declspec(noinline) STDMETHODIMP Initialize(
        AUDCLNT_SHAREMODE shareMode, DWORD streamFlags, REFERENCE_TIME bufDur,
        REFERENCE_TIME periodicity, const WAVEFORMATEX* fmt, LPCGUID) override
    {
        g_synthWasapiSink += 23 + static_cast<int>(shareMode) + static_cast<int>(streamFlags & 0xF);
        (void)bufDur; (void)periodicity;
        if (!fmt) return E_POINTER;
        m_sampleRate = fmt->nSamplesPerSec;
        m_blockAlign = fmt->nBlockAlign;
        m_periodFrames = std::max<UINT32>(64u, m_sampleRate / 100u); // 10ms quantum
        m_bufferFrames = m_periodFrames * 2u;
        if (m_clk) m_clk->Release();
        if (m_rc) m_rc->Release();
        m_hwPadding.store(0, std::memory_order_release);
        m_clk = new SynthAudioClock(m_sampleRate);
        m_rc  = new SynthAudioRenderClient(m_bufferFrames * 4u, m_blockAlign, m_clk, &m_hwPadding, m_bufferFrames, m_periodFrames);
        m_initialized = true;
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetBufferSize(UINT32* p) override {
        g_synthWasapiSink += 29;
        if (!p) return E_POINTER;
        *p = m_bufferFrames;
        return S_OK;
    }
    STDMETHODIMP GetStreamLatency(REFERENCE_TIME* p) override {
        if (!p) return E_POINTER;
        *p = 100000;
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetCurrentPadding(UINT32* p) override {
        g_synthWasapiSink += 31;
        if (!p) return E_POINTER;
        *p = std::min(m_bufferFrames, m_hwPadding.load(std::memory_order_acquire));
        return S_OK;
    }
    STDMETHODIMP IsFormatSupported(AUDCLNT_SHAREMODE, const WAVEFORMATEX*, WAVEFORMATEX**) override { return S_OK; }
    STDMETHODIMP GetMixFormat(WAVEFORMATEX**) override { return E_NOTIMPL; }
    STDMETHODIMP GetDevicePeriod(REFERENCE_TIME*, REFERENCE_TIME*) override { return E_NOTIMPL; }
    __declspec(noinline) STDMETHODIMP Start() override {
        g_synthWasapiSink += 37;
        m_running.store(true, std::memory_order_release);
        StartHwTimer();
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP Stop() override {
        g_synthWasapiSink += 41;
        m_running.store(false, std::memory_order_release);
        StopHwTimer();
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP Reset() override {
        g_synthWasapiSink += 43;
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP SetEventHandle(HANDLE h) override {
        g_synthWasapiSink += 47 + (h ? 1 : 0);
        m_hwEvt = h;
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetService(REFIID riid, void** ppv) override {
        g_synthWasapiSink += 53;
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (!m_initialized) return AUDCLNT_E_NOT_INITIALIZED;
        if (riid == __uuidof(IAudioRenderClient) && m_rc) {
            m_rc->AddRef();
            *ppv = static_cast<IAudioRenderClient*>(m_rc);
            return S_OK;
        }
        if (riid == __uuidof(IAudioClock) && m_clk) {
            m_clk->AddRef();
            *ppv = static_cast<IAudioClock*>(m_clk);
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP IsOffloadCapable(AUDIO_STREAM_CATEGORY, BOOL* pb) override { if (pb) *pb = FALSE; return S_OK; }
    STDMETHODIMP SetClientProperties(const AudioClientProperties*) override { return S_OK; }
    STDMETHODIMP GetBufferSizeLimits(const WAVEFORMATEX*, BOOL, REFERENCE_TIME*, REFERENCE_TIME*) override { return E_NOTIMPL; }
    STDMETHODIMP GetSharedModeEnginePeriod(const WAVEFORMATEX*, UINT32*, UINT32*, UINT32*, UINT32*) override { return E_NOTIMPL; }
    STDMETHODIMP GetCurrentSharedModeEnginePeriod(WAVEFORMATEX**, UINT32*) override { return E_NOTIMPL; }
    __declspec(noinline) STDMETHODIMP InitializeSharedAudioStream(
        DWORD streamFlags, UINT32 periodInFrames, const WAVEFORMATEX* fmt, LPCGUID) override
    {
        g_synthWasapiSink += 59 + static_cast<int>(streamFlags & 0xF) + static_cast<int>(periodInFrames & 0xFF);
        if (!fmt) return E_POINTER;
        m_sampleRate = fmt->nSamplesPerSec;
        m_blockAlign = fmt->nBlockAlign;
        m_periodFrames = periodInFrames ? periodInFrames : std::max<UINT32>(64u, m_sampleRate / 100u);
        m_bufferFrames = m_periodFrames * 2u;
        if (m_clk) m_clk->Release();
        if (m_rc) m_rc->Release();
        m_hwPadding.store(0, std::memory_order_release);
        m_clk = new SynthAudioClock(m_sampleRate);
        m_rc  = new SynthAudioRenderClient(m_bufferFrames * 4u, m_blockAlign, m_clk, &m_hwPadding, m_bufferFrames, m_periodFrames);
        m_initialized = true;
        return S_OK;
    }

    SynthAudioRenderClient* RenderClient() const { return m_rc; }
    SynthAudioClock*        AudioClock() const { return m_clk; }
    UINT32                  PeriodFrames() const { return m_periodFrames; }

private:
    void StartHwTimer() {
        StopHwTimer();
        if (!m_hwEvt) return;
        m_timerStop.store(false, std::memory_order_release);
        m_timerThread = std::thread([this]() {
            while (!m_timerStop.load(std::memory_order_acquire)) {
                Sleep(10); // True 10ms wallclock hardware WASAPI timer!
                uint32_t cur = m_hwPadding.load(std::memory_order_acquire);
                while (cur > 0) {
                    const uint32_t next = (cur > m_periodFrames) ? (cur - m_periodFrames) : 0u;
                    if (m_hwPadding.compare_exchange_weak(cur, next, std::memory_order_acq_rel)) break;
                }
                if (!m_timerStop.load(std::memory_order_acquire) && m_hwEvt) {
                    SetEvent(m_hwEvt);
                }
            }
        });
    }
    void StopHwTimer() {
        m_timerStop.store(true, std::memory_order_release);
        if (m_timerThread.joinable()) m_timerThread.join();
    }

    volatile LONG           m_ref          = 1;
    bool                    m_initialized  = false;
    UINT32                  m_sampleRate   = 48000;
    uint16_t                m_blockAlign   = 8;
    UINT32                  m_periodFrames = 480;
    UINT32                  m_bufferFrames = 960;
    HANDLE                  m_hwEvt        = nullptr;
    std::atomic<bool>       m_running{ false };
    std::atomic<bool>       m_timerStop{ false };
    std::atomic<uint32_t>   m_hwPadding{ 0 };
    std::thread             m_timerThread;
    SynthAudioClock*        m_clk          = nullptr;
    SynthAudioRenderClient* m_rc           = nullptr;
};

// Event-driven synthetic game audio mixer thread that writes phase-continuous sine + unique impulse markers!
struct SynthMixerRunner {
    Microsoft::WRL::ComPtr<SynthAudioClient>   client;
    Microsoft::WRL::ComPtr<IAudioRenderClient> rc;
    Microsoft::WRL::ComPtr<IAudioClock>        clk;
    HANDLE                 appEvt        = nullptr;
    uint32_t               sampleRate    = 48000;
    uint16_t               channels      = 2;
    double                 toneHz        = 440.0;
    float                  toneAmp       = 0.12f;
    std::vector<uint64_t>  impulseSamples; // Sample indices relative to `sessionSampleOrigin` where +0.95 impulse lands
    std::atomic<uint64_t>  sampleCursor{ 0 };
    std::atomic<uint64_t>  sessionOrigin{ 0 };
    std::atomic<uint32_t>  eventWakeups{ 0 };
    std::atomic<bool>      stopReq{ false };
    std::atomic<bool>      suppressProduction{ false }; // Simulates game stopping RenderClient writes on SessionMute!
    bool                   cacheBufferSizeAtInit = false; // Simulates real XAudio2_9/Wwise caching GetBufferSize() once at init!
    bool                   requireDoubleBufferRoom = false; // Simulates XAudio2_9 only rendering when `bufSz - pad >= 2*period` (no mid-buffer holdoff)
    UINT32                 cachedInitBufFrames   = 0;
    std::atomic<uint64_t>  allowedAsyncRenderCeiling{ UINT64_MAX }; // Simulates GameThread-coupled async pipeline lag!
    std::atomic<uint32_t>  holdBeforeReleaseMs{ 0 }; // Amplifies hw <-> virtual GetBuffer..ReleaseBuffer overlap window!
    std::atomic<float>     dynamicToneAmp{ -1.0f };  // When >= 0.0f, dynamically overrides toneAmp on worker thread!
    std::atomic<bool>      armHoldOnceBeforeRelease{ false };
    HANDLE                 releaseHoldEnteredEvt  = nullptr;
    HANDLE                 releaseHoldContinueEvt = nullptr;
    std::atomic<uint32_t>  clientGetBufferErrors{ 0 }; // Counts any GetBuffer failure observed by the audio client thread!
    int                    onlyChannel   = -1;          // When >= 0, writes signal only into that channel (others 0.0f)
    std::thread            worker;

    void EnableStrictHardwareContract(bool enable) {
        if (client && client->RenderClient()) {
            client->RenderClient()->m_strictHardwareContract.store(enable, std::memory_order_release);
        }
    }

    ~SynthMixerRunner() { Stop(); }

    void Start(HMODULE hMod, uint32_t rate, uint16_t ch, uint32_t channelMask, double hz, float amp, bool isExt = false, bool callStart = true) {
        sampleRate = rate;
        channels   = ch;
        toneHz     = hz;
        toneAmp    = amp;
        appEvt     = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        client.Attach(new SynthAudioClient());
        using PFN_BindAc = void(__cdecl*)(void*);
        auto fnBindAc = reinterpret_cast<PFN_BindAc>(GetProcAddress(hMod, "uecap_bind_audio_client_for_test"));
        fnBindAc(static_cast<IAudioClient*>(client.Get()));

        WAVEFORMATEXTENSIBLE wf{};
        wf.Format.wFormatTag      = (ch > 2 || isExt) ? WAVE_FORMAT_EXTENSIBLE : WAVE_FORMAT_IEEE_FLOAT;
        wf.Format.nChannels       = ch;
        wf.Format.nSamplesPerSec  = rate;
        wf.Format.wBitsPerSample  = 32;
        wf.Format.nBlockAlign     = static_cast<WORD>(ch * 4);
        wf.Format.nAvgBytesPerSec = rate * wf.Format.nBlockAlign;
        wf.Format.cbSize          = (ch > 2 || isExt) ? 22 : 0;
        wf.Samples.wValidBitsPerSample = 32;
        wf.dwChannelMask          = channelMask;
        constexpr GUID kSubFloat  = { 0x00000003u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } };
        wf.SubFormat              = kSubFloat;

        client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 200000, 100000, &wf.Format, nullptr);
        client->GetBufferSize(&cachedInitBufFrames);
        client->SetEventHandle(appEvt);
        client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(rc.GetAddressOf()));
        client->GetService(__uuidof(IAudioClock), reinterpret_cast<void**>(clk.GetAddressOf()));
        if (callStart) {
            StartAfterInit();
        }
    }

    void StartAfterInit() {
        if (worker.joinable()) return;
        client->Start();

        stopReq.store(false, std::memory_order_release);
        worker = std::thread([this]() {
            const UINT32 period = client->PeriodFrames();
            while (!stopReq.load(std::memory_order_acquire)) {
                const DWORD waitRes = WaitForSingleObject(appEvt, 15);
                if (waitRes == WAIT_OBJECT_0) {
                    eventWakeups.fetch_add(1, std::memory_order_acq_rel);
                }
                if (stopReq.load(std::memory_order_acquire)) break;
                if (suppressProduction.load(std::memory_order_acquire)) continue;

                UINT32 bufSz = 0, pad = 0;
                auto queryAvail = [&]() -> bool {
                    if (cacheBufferSizeAtInit && cachedInitBufFrames > 0) {
                        bufSz = cachedInitBufFrames;
                        return SUCCEEDED(client->GetCurrentPadding(&pad));
                    }
                    return SUCCEEDED(client->GetBufferSize(&bufSz)) && SUCCEEDED(client->GetCurrentPadding(&pad));
                };
                if (!queryAvail()) continue;
                const UINT32 minAvail = requireDoubleBufferRoom ? (period * 2u) : period;
                while (!stopReq.load(std::memory_order_acquire) && bufSz > pad && (bufSz - pad) >= minAvail) {
                    const uint64_t curCheck = sampleCursor.load(std::memory_order_acquire);
                    const uint64_t ceilSmp  = allowedAsyncRenderCeiling.load(std::memory_order_acquire);
                    if (ceilSmp != UINT64_MAX && curCheck + period > ceilSmp) break;

                    BYTE* ptr = nullptr;
                    const HRESULT hrGet = rc->GetBuffer(period, &ptr);
                    if (FAILED(hrGet) || !ptr) {
                        clientGetBufferErrors.fetch_add(1, std::memory_order_acq_rel);
                        break;
                    }
                    const uint32_t holdMs = holdBeforeReleaseMs.load(std::memory_order_acquire);
                    if (holdMs > 0) {
                        Sleep(holdMs);
                    }
                    const float dynAmp = dynamicToneAmp.load(std::memory_order_acquire);
                    const float effAmp = (dynAmp >= 0.0f) ? dynAmp : toneAmp;
                    auto* flt = reinterpret_cast<float*>(ptr);
                    const uint64_t origin = sessionOrigin.load(std::memory_order_acquire);
                    uint64_t cur = sampleCursor.load(std::memory_order_relaxed);
                    for (UINT32 f = 0; f < period; ++f, ++cur) {
                        const double t = static_cast<double>(cur) / static_cast<double>(sampleRate);
                        float v = static_cast<float>(effAmp * std::sin(2.0 * kPi * toneHz * t));
                        if (cur >= origin) {
                            const uint64_t rel = cur - origin;
                            for (uint64_t imp : impulseSamples) {
                                if (rel >= imp && rel < imp + 16) {
                                    v = 0.95f;
                                    break;
                                }
                            }
                        }
                        for (uint16_t c = 0; c < channels; ++c) {
                            flt[static_cast<size_t>(f) * channels + c] =
                                (onlyChannel < 0 || static_cast<int>(c) == onlyChannel) ? v : 0.0f;
                        }
                    }
                    sampleCursor.store(cur, std::memory_order_release);
                    if (armHoldOnceBeforeRelease.exchange(false, std::memory_order_acq_rel)) {
                        if (releaseHoldEnteredEvt) SetEvent(releaseHoldEnteredEvt);
                        if (releaseHoldContinueEvt) WaitForSingleObject(releaseHoldContinueEvt, 5000);
                    }
                    rc->ReleaseBuffer(period, 0);
                    if (!queryAvail()) break;
                }
            }
        });
    }

    void StopWithoutRelease() {
        stopReq.store(true, std::memory_order_release);
        if (appEvt) SetEvent(appEvt);
        if (worker.joinable()) worker.join();
        if (client) client->Stop();
    }

    void ReleaseAfterStop() {
        rc.Reset();
        clk.Reset();
        client.Reset();
        if (appEvt) { CloseHandle(appEvt); appEvt = nullptr; }
    }

    void Stop() {
        StopWithoutRelease();
        ReleaseAfterStop();
    }
};

// Hidden D3D11 SwapChain generator (0 focus steal, 0 visible popup!)
struct HiddenD3D11Host {
    HWND hwnd = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Device>        dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    Microsoft::WRL::ComPtr<IDXGISwapChain1>     sc;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;

    ~HiddenD3D11Host() { Destroy(); }

    bool Init() {
        WNDCLASSEXW wc{ sizeof(WNDCLASSEXW) };
        wc.lpfnWndProc   = DefWindowProcW;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"UECapDetAudioTestHiddenWnd";
        RegisterClassExW(&wc);
        hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, -32000, -32000, 320, 180, nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd) return false;

        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        }
        if (FAILED(hr) || !dev) return false;

        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        Microsoft::WRL::ComPtr<IDXGIFactory2> fac2;
        if (FAILED(dev.As(&dxgiDev)) || FAILED(dxgiDev->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(fac2.GetAddressOf()))))
        {
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width       = 320;
        sd.Height      = 180;
        sd.Format      = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc  = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(fac2->CreateSwapChainForHwnd(dev.Get(), hwnd, &sd, nullptr, nullptr, &sc)) || !sc) {
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D11Texture2D> bb;
        sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(bb.GetAddressOf()));
        dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
        return true;
    }

    void PresentFrame(uint32_t frameNum) {
        float col[4] = {
            static_cast<float>((frameNum * 17) % 255) / 255.0f,
            static_cast<float>((frameNum * 31) % 255) / 255.0f,
            static_cast<float>((frameNum * 47) % 255) / 255.0f,
            1.0f
        };
        ctx->ClearRenderTargetView(rtv.Get(), col);
        sc->Present(0, 0);
    }

    HRESULT PresentRejectedFrame(uint32_t frameNum) {
        float col[4] = {
            static_cast<float>((frameNum * 19) % 255) / 255.0f,
            static_cast<float>((frameNum * 37) % 255) / 255.0f,
            static_cast<float>((frameNum * 53) % 255) / 255.0f,
            1.0f
        };
        ctx->ClearRenderTargetView(rtv.Get(), col);
        // Non-tearing flip-model swapchain deterministically rejects DXGI_PRESENT_ALLOW_TEARING inside origPresent!
        return sc->Present(0, DXGI_PRESENT_ALLOW_TEARING);
    }

    void Destroy() {
        rtv.Reset();
        sc.Reset();
        ctx.Reset();
        dev.Reset();
        if (hwnd) { DestroyWindow(hwnd); hwnd = nullptr; }
    }
};

// Finds peak sample index (>0.85f) inside float32 interleaved PCM within [startSample, endSample).
int64_t FindImpulseInWindow(const ParsedWav& w, uint64_t startSample, uint64_t endSample) {
    if (w.bitsPerSample != 32 || w.channels == 0) return -1;
    const uint64_t totalFrames = w.pcm.size() / (w.channels * 4u);
    const auto* flt = reinterpret_cast<const float*>(w.pcm.data());
    const uint64_t hi = std::min(endSample, totalFrames);
    for (uint64_t i = startSample; i < hi; ++i) {
        if (flt[i * w.channels] > 0.85f) return static_cast<int64_t>(i);
    }
    return -1;
}

// --- Case 1: Sparse >4 GiB RF64/ds64 + 7.1 24-in-32 WAVEFORMATEXTENSIBLE + Compressed Rejection ---
bool RunCase1_WavRf64AndFormatValidation(const fs::path& outDir) {
    std::printf("[Case 1] Testing WavMasterWriter native formats, 24-in-32 7.1 EXTENSIBLE & >4 GiB RF64 promotion...\n");
    std::string err;

    // 1a. Reject compressed format tag cleanly
    WAVEFORMATEX badWf{};
    badWf.wFormatTag      = WAVE_FORMAT_DOLBY_AC3_SPDIF;
    badWf.nChannels       = 2;
    badWf.nSamplesPerSec  = 48000;
    badWf.wBitsPerSample  = 16;
    badWf.nBlockAlign     = 4;
    uecap::AudioPcmFormat parsedBad{};
    if (uecap::AudioPcmFormat::FromWaveFormatEx(&badWf, parsedBad, err)) {
        std::fprintf(stderr, "[Case 1] FAIL: Compressed Dolby AC3 format was falsely accepted!\n");
        return false;
    }

    // 1b. Sparse >4 GiB RF64 promotion with REAL non-zero head (1024f) + >4.2 GiB sparse gap + tail (1024f) bit-exact readback!
    for (int variant = 0; variant < 2; ++variant) {
        uecap::AudioPcmFormat fmt{};
        fs::path wavPath = outDir / (variant == 0 ? L"case1_rf64_stereo_f32.wav" : L"case1_rf64_71_24in32.wav");
        if (variant == 0) {
            fmt.sampleRate = 48000; fmt.channels = 2; fmt.bitsPerSample = 32; fmt.validBitsPerSample = 32;
            fmt.blockAlign = 8; fmt.channelMask = 0x3u; fmt.isFloat = true; fmt.useExtensible = false;
        } else {
            fmt.sampleRate = 96000; fmt.channels = 8; fmt.bitsPerSample = 32; fmt.validBitsPerSample = 24;
            fmt.blockAlign = 32; fmt.channelMask = 0x63Fu; fmt.isFloat = false; fmt.useExtensible = true;
        }
        constexpr uint64_t kEdgeFrames = 1024u;
        const size_t edgeBytes = static_cast<size_t>(kEdgeFrames) * fmt.blockAlign;
        std::vector<uint8_t> headPcm(edgeBytes, 0u);
        std::vector<uint8_t> tailPcm(edgeBytes, 0u);
        if (variant == 0) {
            auto* hf = reinterpret_cast<float*>(headPcm.data());
            auto* tf = reinterpret_cast<float*>(tailPcm.data());
            for (size_t i = 0; i < static_cast<size_t>(kEdgeFrames) * fmt.channels; ++i) {
                hf[i] = static_cast<float>(0.25 + 0.0001 * static_cast<double>(i % 997));
                tf[i] = static_cast<float>(-0.75 + 0.0001 * static_cast<double>(i % 991));
            }
        } else {
            auto* hi = reinterpret_cast<int32_t*>(headPcm.data());
            auto* ti = reinterpret_cast<int32_t*>(tailPcm.data());
            for (size_t i = 0; i < static_cast<size_t>(kEdgeFrames) * fmt.channels; ++i) {
                hi[i] = static_cast<int32_t>(((static_cast<uint32_t>(i * 131u + 17u)) & 0xFFFFFFu) << 8);
                ti[i] = static_cast<int32_t>(((static_cast<uint32_t>(i * 257u + 99u)) & 0xFFFFFFu) << 8);
            }
        }

        uecap::WavMasterWriter w;
        if (!w.Open(wavPath.wstring(), fmt, err)) {
            std::fprintf(stderr, "[Case 1] Open failed (%d): %s\n", variant, err.c_str());
            return false;
        }
        if (!w.WriteFrames(headPcm.data(), static_cast<uint32_t>(kEdgeFrames), false, 0, err)) {
            std::fprintf(stderr, "[Case 1] Head WriteFrames failed (%d): %s\n", variant, err.c_str());
            w.AbortAndClose();
            fs::remove(wavPath);
            return false;
        }
        // Extend > 4.2 GiB (~4.297 GiB) using NTFS sparse region (nearly 0 physical disk usage!)
        const uint64_t sparseBytes = (4400ull * 1024ull * 1024ull / fmt.blockAlign) * fmt.blockAlign;
        if (!w.AdvanceSparseBytesForTest(sparseBytes, err)) {
            std::fprintf(stderr, "[Case 1] AdvanceSparseBytesForTest failed (%d): %s\n", variant, err.c_str());
            w.AbortAndClose();
            fs::remove(wavPath);
            return false;
        }
        if (!w.WriteFrames(tailPcm.data(), static_cast<uint32_t>(kEdgeFrames), false, 0, err)) {
            std::fprintf(stderr, "[Case 1] Tail WriteFrames (>4.2 GiB) failed (%d): %s\n", variant, err.c_str());
            w.AbortAndClose();
            fs::remove(wavPath);
            return false;
        }
        if (!w.Finalize(err)) {
            std::fprintf(stderr, "[Case 1] Finalize RF64 failed (%d): %s\n", variant, err.c_str());
            fs::remove(wavPath);
            return false;
        }
        const auto m = w.GetMetrics();
        const uint64_t expectedDataBytes = sparseBytes + static_cast<uint64_t>(edgeBytes) * 2ull;
        const uint64_t expectedTotalFrames = expectedDataBytes / fmt.blockAlign;
        ParsedWav pw{};
        const bool okParse = ParseWavFile(wavPath, pw, false);

        // Verify 64-bit random-access head & tail (>4.2 GiB) readback via WavTrackSliceReader!
        uecap::WavTrackSliceReader reader;
        bool readerOk = reader.Open(wavPath.wstring(), err) &&
                        reader.IsRf64() &&
                        reader.GetTotalFrames() == expectedTotalFrames &&
                        reader.GetFormat().channels == fmt.channels;
        std::vector<uint8_t> headBack, tailBack;
        uint32_t headRead = 0, tailRead = 0;
        if (readerOk) {
            readerOk = reader.ReadFramesAt(0, static_cast<uint32_t>(kEdgeFrames), headBack, headRead, err) &&
                       reader.ReadFramesAt(expectedTotalFrames - kEdgeFrames, static_cast<uint32_t>(kEdgeFrames), tailBack, tailRead, err) &&
                       headRead == kEdgeFrames &&
                       tailRead == kEdgeFrames &&
                       headBack == headPcm &&
                       tailBack == tailPcm;
        }
        reader.Close();

        fs::remove(wavPath);
        if (!okParse || !m.rf64Promoted || !pw.isRf64 || pw.dataBytes != expectedDataBytes || pw.channels != fmt.channels || !readerOk) {
            std::fprintf(stderr, "[Case 1] RF64 parse/readback mismatch (%d): promoted=%d isRf64=%d data=%llu vs %llu readerOk=%d err=%s\n",
                         variant, m.rf64Promoted ? 1 : 0, pw.isRf64 ? 1 : 0,
                         static_cast<unsigned long long>(pw.dataBytes), static_cast<unsigned long long>(expectedDataBytes),
                         readerOk ? 1 : 0, err.c_str());
            return false;
        }
        if (variant == 1 && pw.channelMask != 0x63Fu) {
            std::fprintf(stderr, "[Case 1] 7.1 channelMask mismatch: 0x%X\n", pw.channelMask);
            return false;
        }
    }

    // F-P3-03: Verify TruncateToFrames recomputes exact peakDb/rmsDb and firstNonZero over retained frames!
    {
        uecap::AudioPcmFormat tfmt{};
        tfmt.sampleRate         = 48000;
        tfmt.channels           = 2;
        tfmt.bitsPerSample      = 32;
        tfmt.validBitsPerSample = 32;
        tfmt.blockAlign         = 8;
        tfmt.channelMask        = 0x3u;
        tfmt.isFloat            = true;
        tfmt.useExtensible      = false;

        fs::path truncPath = outDir / L"case1_truncate_metrics.wav";
        std::string truncErr;
        uecap::WavMasterWriter w;
        std::vector<float> headQuiet(240u * 2u, 0.25f);
        std::vector<float> tailLoud(240u * 2u, 0.95f);
        if (!w.Open(truncPath.wstring(), tfmt, truncErr) ||
            !w.WriteFrames(headQuiet.data(), 240u, false, 123456ull, truncErr) ||
            !w.WriteFrames(tailLoud.data(), 240u, false, 234567ull, truncErr))
        {
            std::fprintf(stderr, "[Case 1-Trunc] Setup failed: %s\n", truncErr.c_str());
            return false;
        }
        const auto mBefore = w.GetMetrics();
        if (!w.TruncateToFrames(240u, truncErr) || !w.Finalize(truncErr)) {
            std::fprintf(stderr, "[Case 1-Trunc] Truncate/Finalize failed: %s\n", truncErr.c_str());
            return false;
        }
        const auto mAfter = w.GetMetrics();
        fs::remove(truncPath);
        if (mBefore.peakDb <= -1.0 ||
            mAfter.framesWritten != 240u ||
            mAfter.peakDb < -12.2 || mAfter.peakDb > -11.9 ||
            mAfter.rmsDb  < -12.2 || mAfter.rmsDb  > -11.9 ||
            mAfter.firstNonZeroFrame != 0u ||
            mAfter.firstNonZeroQpcUs != 123456ull)
        {
            std::fprintf(stderr,
                "[Case 1-Trunc] FAIL: stale metrics after TruncateToFrames! beforePeak=%.2f afterPeak=%.2f afterRms=%.2f fnz=%llu qpc=%llu\n",
                mBefore.peakDb, mAfter.peakDb, mAfter.rmsDb,
                static_cast<unsigned long long>(mAfter.firstNonZeroFrame),
                static_cast<unsigned long long>(mAfter.firstNonZeroQpcUs));
            return false;
        }

        // Also check silent head + loud truncated tail -> metrics reset cleanly to silence!
        fs::path truncSilPath = outDir / L"case1_truncate_silence.wav";
        uecap::WavMasterWriter ws;
        if (!ws.Open(truncSilPath.wstring(), tfmt, truncErr) ||
            !ws.WriteSilenceFrames(100u, 111111ull, truncErr) ||
            !ws.WriteFrames(tailLoud.data(), 100u, false, 222222ull, truncErr) ||
            !ws.TruncateToFrames(100u, truncErr) ||
            !ws.Finalize(truncErr))
        {
            std::fprintf(stderr, "[Case 1-TruncSil] Failed: %s\n", truncErr.c_str());
            return false;
        }
        const auto mSil = ws.GetMetrics();
        fs::remove(truncSilPath);
        if (mSil.framesWritten != 100u || mSil.peakDb > -119.0 || mSil.rmsDb > -119.0 ||
            mSil.firstNonZeroFrame != UINT64_MAX || mSil.firstNonZeroQpcUs != 0u)
        {
            std::fprintf(stderr,
                "[Case 1-TruncSil] FAIL: silent head retained stale tail metrics! peak=%.2f rms=%.2f fnz=%llu qpc=%llu\n",
                mSil.peakDb, mSil.rmsDb,
                static_cast<unsigned long long>(mSil.firstNonZeroFrame),
                static_cast<unsigned long long>(mSil.firstNonZeroQpcUs));
            return false;
        }
    }
    std::printf("[Case 1] PASSED.\n");
    return true;
}

// --- Case 5: Pure-C POD 4-Group Provider ABI (3-Stage Readiness, Explicit Step-Tag, Stale Rejection & Quarantine) ---
struct TestCAbiProviderCtx {
    HMODULE                hMod = nullptr;
    uint64_t               providerId = 0;
    uint64_t               activeSessionId = 0;
    uint64_t               streamHandle = 0;
    uint64_t               companionStreamHandle = 0;
    uint32_t               formatGen = 1;
    std::atomic<uint32_t>  readinessCalls{ 0 };
    std::atomic<uint32_t>  stepsSubmitted{ 0 };
    std::atomic<uint32_t>  inFlightAsync{ 0 };
    std::atomic<bool>      staleRejectedOk{ false };
    std::atomic<bool>      closedStreamRejectedOk{ false };
    std::atomic<bool>      wedgeInPrepare{ false };
    std::atomic<bool>      skipBind{ false };
    std::atomic<bool>      wrongBindSeq{ false };
    std::atomic<bool>      failFinalize{ false };
    std::atomic<bool>      emitMutedFlag{ false };
    std::atomic<bool>      emitDiscontinuityOnStep1{ false };
    std::atomic<bool>      emitZeroFrameDiscontinuityOnStep1{ false };
    std::atomic<bool>      reportSpeakerSuppressed{ true };
    std::atomic<bool>      testCloseMidSession{ false };
    std::atomic<bool>      openUntaggedCompanion{ false };
    std::atomic<bool>      lateUntaggedCompanion{ false };
    std::atomic<int>       stepBudgetSkewMode{ 0 }; // 1: 960/960/480, 2: 480/960/960
    std::atomic<bool>      slowReadiness2200Ms{ false };
    std::atomic<uint64_t>  slowReadinessStartMs{ 0 };
    std::atomic<bool>      preSkipStopTest{ false };
    std::atomic<uint64_t>  preSkipBusyStartMs{ 0 };
    std::atomic<bool>      finalizeCalledFlag{ false };
    std::atomic<uint32_t>  advanceAfterFinalizeCount{ 0 };
    std::atomic<uint64_t>  lastFinalizedStepsArg{ UINT64_MAX };
    HANDLE                 preSkipEnteredBusyEvt = nullptr;
    HANDLE                 wedgedEnteredEvt = nullptr;
    HANDLE                 wedgedReleaseEvt = nullptr;

    using PFN_Open   = int32_t(__cdecl*)(uint64_t, uint64_t, const uecap_audio_stream_format_t*, uint64_t*);
    using PFN_Close  = int32_t(__cdecl*)(uint64_t, uint64_t, uint64_t);
    using PFN_Bind   = int32_t(__cdecl*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    using PFN_Submit = int32_t(__cdecl*)(uint64_t, const uecap_audio_pcm_packet_t*);
    PFN_Open   fnOpen   = nullptr;
    PFN_Close  fnClose  = nullptr;
    PFN_Bind   fnBind   = nullptr;
    PFN_Submit fnSubmit = nullptr;

    void WaitAsyncSubmits() const {
        for (int i = 0; i < 400 && inFlightAsync.load(std::memory_order_acquire) > 0; ++i) {
            Sleep(5);
        }
    }
};

int32_t __cdecl TestProv_Prepare(void* ctxVoid, const uecap_audio_session_params_t* params, uecap_audio_session_plan_t* outPlan) {
    auto* ctx = static_cast<TestCAbiProviderCtx*>(ctxVoid);
    if (ctx->wedgeInPrepare.load(std::memory_order_acquire)) {
        if (ctx->wedgedEnteredEvt) SetEvent(ctx->wedgedEnteredEvt);
        if (ctx->wedgedReleaseEvt) WaitForSingleObject(ctx->wedgedReleaseEvt, 5000);
        outPlan->accepted = 0;
        return UECAP_AUDIO_OK;
    }
    ctx->activeSessionId = params->session_id;
    ctx->slowReadinessStartMs.store(0, std::memory_order_release);
    ctx->preSkipBusyStartMs.store(0, std::memory_order_release);
    ctx->finalizeCalledFlag.store(false, std::memory_order_release);
    ctx->advanceAfterFinalizeCount.store(0, std::memory_order_release);
    ctx->lastFinalizedStepsArg.store(UINT64_MAX, std::memory_order_release);
    outPlan->accepted           = 1;
    outPlan->format_proven      = 1;
    outPlan->speaker_suppressed = ctx->reportSpeakerSuppressed.load(std::memory_order_acquire) ? 1 : 0;
    outPlan->max_step_lookahead = ctx->lateUntaggedCompanion.load(std::memory_order_acquire) ? 1u : 4u;

    uecap_audio_stream_format_t sf{};
    sf.struct_size           = sizeof(sf);
    sf.sample_rate           = 48000;
    sf.channels              = 2;
    sf.bits_per_sample       = 32;
    sf.valid_bits_per_sample = 32;
    sf.block_align           = 8;
    sf.channel_mask          = 0x3u;
    sf.sample_encoding       = UECAP_AUDIO_ENCODING_IEEE_FLOAT;
    sf.is_upstream_bus       = 1;
    sf.format_generation     = ctx->formatGen;
    std::strcpy(sf.stream_role, "wwise_master_bus");
    if (ctx->fnOpen(ctx->providerId, params->session_id, &sf, &ctx->streamHandle) != UECAP_AUDIO_OK) {
        outPlan->accepted = 0;
        return UECAP_AUDIO_ERR_STATE_CONFLICT;
    }
    if (ctx->testCloseMidSession.load(std::memory_order_acquire) && ctx->fnClose) {
        // Close gen-1 stream, verify late submit on closed handle fails closed, then reopen gen-2 stream!
        const uint64_t closedHandle = ctx->streamHandle;
        (void)ctx->fnClose(ctx->providerId, params->session_id, closedHandle);
        float zbuf[16]{};
        uecap_audio_pcm_packet_t latePkt{};
        latePkt.struct_size       = sizeof(latePkt);
        latePkt.session_id        = params->session_id;
        latePkt.stream_handle     = closedHandle;
        latePkt.format_generation = ctx->formatGen;
        latePkt.frame_count       = 8u;
        latePkt.step_index        = 0;
        latePkt.byte_size         = sizeof(zbuf);
        latePkt.pcm_data          = zbuf;
        if (ctx->fnSubmit(ctx->providerId, &latePkt) == UECAP_AUDIO_ERR_STATE_CONFLICT) {
            ctx->closedStreamRejectedOk.store(true, std::memory_order_release);
        }
        sf.format_generation = ctx->formatGen + 1u;
        ctx->formatGen       = sf.format_generation;
        if (ctx->fnOpen(ctx->providerId, params->session_id, &sf, &ctx->streamHandle) != UECAP_AUDIO_OK) {
            outPlan->accepted = 0;
            return UECAP_AUDIO_ERR_STATE_CONFLICT;
        }
    }
    ctx->companionStreamHandle = 0;
    if (ctx->openUntaggedCompanion.load(std::memory_order_acquire) ||
        ctx->lateUntaggedCompanion.load(std::memory_order_acquire))
    {
        uecap_audio_stream_format_t auxSf = sf;
        std::strcpy(auxSf.stream_role, "wwise_untagged_aux");
        if (ctx->fnOpen(ctx->providerId, params->session_id, &auxSf, &ctx->companionStreamHandle) != UECAP_AUDIO_OK) {
            outPlan->accepted = 0;
            return UECAP_AUDIO_ERR_STATE_CONFLICT;
        }
    }
    return UECAP_AUDIO_OK;
}

int32_t __cdecl TestProv_Readiness(void* ctxVoid, uint64_t, uint64_t stepIdx, uint32_t* outFlags) {
    auto* ctx = static_cast<TestCAbiProviderCtx*>(ctxVoid);
    const uint32_t c = ctx->readinessCalls.fetch_add(1, std::memory_order_acq_rel);
    if (ctx->slowReadiness2200Ms.load(std::memory_order_acquire) && stepIdx == 2) {
        uint64_t t0 = ctx->slowReadinessStartMs.load(std::memory_order_acquire);
        if (t0 == 0) {
            t0 = GetTickCount64();
            ctx->slowReadinessStartMs.store(t0, std::memory_order_release);
        }
        if (GetTickCount64() - t0 < 2200ull) {
            *outFlags = UECAP_AUDIO_STEP_READY_BUSY_RETRY;
            return UECAP_AUDIO_OK;
        }
    }
    if (ctx->preSkipStopTest.load(std::memory_order_acquire) && stepIdx == 0) {
        uint64_t t0 = ctx->preSkipBusyStartMs.load(std::memory_order_acquire);
        if (t0 == 0) {
            t0 = GetTickCount64();
            ctx->preSkipBusyStartMs.store(t0, std::memory_order_release);
        }
        if (ctx->preSkipEnteredBusyEvt) SetEvent(ctx->preSkipEnteredBusyEvt);
        if (GetTickCount64() - t0 < 4000ull) {
            *outFlags = UECAP_AUDIO_STEP_READY_BUSY_RETRY;
            return UECAP_AUDIO_OK;
        }
    }
    if (stepIdx == 0 && c == 0) {
        // Prove Stage 2a BUSY_RETRY handling works without deadlocking!
        *outFlags = UECAP_AUDIO_STEP_READY_BUSY_RETRY;
        return UECAP_AUDIO_OK;
    }
    *outFlags = UECAP_AUDIO_STEP_READY_RESOURCES;
    return UECAP_AUDIO_OK;
}

int32_t __cdecl TestProv_Advance(void* ctxVoid, const uecap_audio_step_cmd_t* cmd) {
    auto* ctx = static_cast<TestCAbiProviderCtx*>(ctxVoid);
    if (ctx->finalizeCalledFlag.load(std::memory_order_acquire)) {
        ctx->advanceAfterFinalizeCount.fetch_add(1, std::memory_order_acq_rel);
    }
    // Stage 2b returns promptly while async audio worker produces PCM deliberately OUT OF ORDER
    // (even steps delayed so odd steps arrive first -> verifies host step_index reorder buffer!).
    const uint64_t sid       = cmd->session_id;
    const uint64_t step      = cmd->step_index;
    const uint64_t token     = cmd->frame_bind_token;
    const uint64_t srcSeq    = cmd->engine_tick_seq;
    const uint64_t handle    = ctx->streamHandle;
    const uint64_t auxHandle = ctx->companionStreamHandle;
    const uint32_t fgen      = ctx->formatGen;

    const int  skewMode = ctx->stepBudgetSkewMode.load(std::memory_order_acquire);
    const bool lateAux  = ctx->lateUntaggedCompanion.load(std::memory_order_acquire);

    if (lateAux && auxHandle != 0 && step == 0) {
        // Late-arriving UINT64_MAX continuous companion batch (120ms > 60ms step timeout!) to prove R3 P1 #2!
        ctx->inFlightAsync.fetch_add(1, std::memory_order_acq_rel);
        std::thread([ctx, sid, auxHandle, fgen]() {
            Sleep(120);
            std::vector<float> lateBuf(4000u * 2u, 0.04f);
            uecap_audio_pcm_packet_t auxPkt{};
            auxPkt.struct_size       = sizeof(auxPkt);
            auxPkt.session_id        = sid;
            auxPkt.stream_handle     = auxHandle;
            auxPkt.format_generation = fgen;
            auxPkt.frame_count       = 4000u;
            auxPkt.step_index        = UINT64_MAX;
            auxPkt.frame_bind_token  = 0;
            auxPkt.byte_size         = static_cast<uint32_t>(lateBuf.size() * sizeof(float));
            auxPkt.pcm_data          = lateBuf.data();
            (void)ctx->fnSubmit(ctx->providerId, &auxPkt);
            ctx->inFlightAsync.fetch_sub(1, std::memory_order_acq_rel);
        }).detach();
    }

    ctx->inFlightAsync.fetch_add(1, std::memory_order_acq_rel);
    std::thread([ctx, sid, step, token, srcSeq, handle, auxHandle, fgen, skewMode, lateAux]() {
        if (!lateAux && skewMode == 0 && (step % 2u) == 0u) {
            Sleep(10); // Deliberately arrive AFTER step+1 to exercise out-of-order reorder buffer!
        }
        if (!ctx->skipBind.load(std::memory_order_acquire)) {
            const uint64_t bindSeq = ctx->wrongBindSeq.load(std::memory_order_acquire) ? (srcSeq + 777u) : srcSeq;
            ctx->fnBind(ctx->providerId, sid, step, bindSeq, token);
        }
        const bool mutedMode = ctx->emitMutedFlag.load(std::memory_order_acquire);
        if (skewMode == 1 || skewMode == 2) {
            // R3 P1 #1: Uneven per-step sample counts (960/960/480 or 480/960/960) totaling exact 2400 frames!
            const uint32_t skewFrames = (skewMode == 1)
                ? ((step < 2) ? 960u : 480u)
                : ((step == 0) ? 480u : 960u);
            std::vector<float> sbuf(static_cast<size_t>(skewFrames) * 2u, 0.06f);
            uecap_audio_pcm_packet_t pkt{};
            pkt.struct_size       = sizeof(pkt);
            pkt.session_id        = sid;
            pkt.stream_handle     = handle;
            pkt.format_generation = fgen;
            pkt.frame_count       = skewFrames;
            pkt.step_index        = step;
            pkt.frame_bind_token  = token;
            pkt.byte_size         = static_cast<uint32_t>(sbuf.size() * sizeof(float));
            pkt.pcm_data          = sbuf.data();
            if (ctx->fnSubmit(ctx->providerId, &pkt) == UECAP_AUDIO_OK) {
                ctx->stepsSubmitted.fetch_add(1, std::memory_order_acq_rel);
            }
            ctx->inFlightAsync.fetch_sub(1, std::memory_order_acq_rel);
            return;
        }
        std::vector<float> buf(800u * 2u, mutedMode ? 0.0f : 0.05f);
        if (!mutedMode && (step == 0 || step == 10 || step == 19)) {
            for (size_t i = 0; i < 16; ++i) {
                buf[i * 2] = 0.96f;
                buf[i * 2 + 1] = 0.96f;
            }
            if (step == 10) {
                // Place second impulse inside the second 400-frame packet of step 10 to prove multi-packet accumulation!
                for (size_t i = 400; i < 416; ++i) {
                    buf[i * 2] = 0.96f;
                    buf[i * 2 + 1] = 0.96f;
                }
            }
        }
        // Test stale format_generation rejection once on step 0!
        if (step == 0 && !mutedMode) {
            uecap_audio_pcm_packet_t stale{};
            stale.struct_size       = sizeof(stale);
            stale.session_id        = sid;
            stale.stream_handle     = handle;
            stale.format_generation = fgen + 99u; // Stale!
            stale.frame_count       = 800u;
            stale.step_index        = step;
            stale.frame_bind_token  = token;
            stale.byte_size         = static_cast<uint32_t>(buf.size() * sizeof(float));
            stale.pcm_data          = buf.data();
            if (ctx->fnSubmit(ctx->providerId, &stale) == UECAP_AUDIO_ERR_STALE_GENERATION) {
                ctx->staleRejectedOk.store(true, std::memory_order_release);
            }
        }
        bool submitOk = false;
        if ((step % 2u) == 0u) {
            // Split even steps into TWO 400-frame packets with identical `step_index` (R2 P1 #1 multi-packet accumulation)!
            uecap_audio_pcm_packet_t pkt1{};
            pkt1.struct_size       = sizeof(pkt1);
            pkt1.session_id        = sid;
            pkt1.stream_handle     = handle;
            pkt1.format_generation = fgen;
            pkt1.frame_count       = 400u;
            pkt1.step_index        = step;
            pkt1.frame_bind_token  = token;
            pkt1.packet_flags      = mutedMode ? UECAP_AUDIO_PKT_FLAG_UPSTREAM_MUTED : 0u;
            pkt1.byte_size         = 400u * 2u * sizeof(float);
            pkt1.pcm_data          = buf.data();

            uecap_audio_pcm_packet_t pkt2 = pkt1;
            pkt2.pcm_data                 = buf.data() + 400u * 2u;

            submitOk = (ctx->fnSubmit(ctx->providerId, &pkt1) == UECAP_AUDIO_OK) &&
                       (ctx->fnSubmit(ctx->providerId, &pkt2) == UECAP_AUDIO_OK);
        } else {
            uecap_audio_pcm_packet_t pkt{};
            pkt.struct_size       = sizeof(pkt);
            pkt.session_id        = sid;
            pkt.stream_handle     = handle;
            pkt.format_generation = fgen;
            pkt.frame_count       = 800u;
            bool zeroOk = true;
            if (ctx->emitZeroFrameDiscontinuityOnStep1.load(std::memory_order_acquire) && step == 1u) {
                uecap_audio_pcm_packet_t zpkt{};
                zpkt.struct_size       = sizeof(zpkt);
                zpkt.session_id        = sid;
                zpkt.stream_handle     = handle;
                zpkt.format_generation = fgen;
                zpkt.frame_count       = 0u;
                zpkt.qpc_us            = 0;
                zpkt.step_index        = step;
                zpkt.frame_bind_token  = token;
                zpkt.packet_flags      = UECAP_AUDIO_PKT_FLAG_DISCONTINUITY;
                zpkt.byte_size         = 0u;
                zpkt.pcm_data          = nullptr;
                zeroOk = (ctx->fnSubmit(ctx->providerId, &zpkt) == UECAP_AUDIO_OK);
            }
            pkt.step_index        = step;
            pkt.frame_bind_token  = token;
            pkt.packet_flags      = (mutedMode ? UECAP_AUDIO_PKT_FLAG_UPSTREAM_MUTED : 0u) |
                                    ((ctx->emitDiscontinuityOnStep1.load(std::memory_order_acquire) && step == 1u)
                                        ? UECAP_AUDIO_PKT_FLAG_DISCONTINUITY : 0u);
            pkt.byte_size         = static_cast<uint32_t>(buf.size() * sizeof(float));
            pkt.pcm_data          = buf.data();
            submitOk = zeroOk && (ctx->fnSubmit(ctx->providerId, &pkt) == UECAP_AUDIO_OK);
        }
        if (auxHandle != 0 && !lateAux) {
            // Submit untagged (UINT64_MAX) continuous PCM on companion track to verify per-track Tier-1 disqualification!
            std::vector<float> auxBuf(800u * 2u, 0.03f);
            uecap_audio_pcm_packet_t auxPkt{};
            auxPkt.struct_size       = sizeof(auxPkt);
            auxPkt.session_id        = sid;
            auxPkt.stream_handle     = auxHandle;
            auxPkt.format_generation = fgen;
            auxPkt.frame_count       = 800u;
            auxPkt.step_index        = UINT64_MAX;
            auxPkt.frame_bind_token  = 0;
            auxPkt.byte_size         = static_cast<uint32_t>(auxBuf.size() * sizeof(float));
            auxPkt.pcm_data          = auxBuf.data();
            (void)ctx->fnSubmit(ctx->providerId, &auxPkt);
        }
        if (submitOk) {
            ctx->stepsSubmitted.fetch_add(1, std::memory_order_acq_rel);
        }
        ctx->inFlightAsync.fetch_sub(1, std::memory_order_acq_rel);
    }).detach();
    return UECAP_AUDIO_OK;
}

int32_t __cdecl TestProv_Finalize(void* ctxVoid, uint64_t, uint64_t totalSteps, uint32_t) {
    auto* ctx = static_cast<TestCAbiProviderCtx*>(ctxVoid);
    if (ctx) {
        ctx->lastFinalizedStepsArg.store(totalSteps, std::memory_order_release);
        ctx->finalizeCalledFlag.store(true, std::memory_order_release);
        ctx->WaitAsyncSubmits();
    }
    return (ctx && ctx->failFinalize.load(std::memory_order_acquire)) ? UECAP_AUDIO_ERR_STATE_CONFLICT : UECAP_AUDIO_OK;
}
void __cdecl TestProv_Cancel(void*, uint64_t, const char*) {}

bool RunHiddenCmdCapture(const std::wstring& exe, const std::wstring& cmdLine, DWORD& outExitCode, std::string& outStdout) {
    outExitCode = 1;
    outStdout.clear();
    SECURITY_ATTRIBUTES sa{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return false;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{ sizeof(STARTUPINFOW) };
    si.dwFlags    = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError  = hWrite;
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    const BOOL ok = CreateProcessW(
        exe.c_str(), mutableCmd.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hWrite);
    if (!ok) {
        CloseHandle(hRead);
        return false;
    }
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(hRead, buf, sizeof(buf), &got, nullptr) && got > 0) {
        outStdout.append(buf, got);
    }
    CloseHandle(hRead);
    WaitForSingleObject(pi.hProcess, 30000);
    GetExitCodeProcess(pi.hProcess, &outExitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

std::wstring ResolveTestFfprobeExe(const fs::path& modRoot) {
    std::vector<fs::path> candidates;
    wchar_t envBuf[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"UECAP_FFMPEG_PATH", envBuf, MAX_PATH) > 0) {
        fs::path envPath(envBuf);
        candidates.push_back(envPath.parent_path() / L"ffprobe.exe");
    }
    if (GetEnvironmentVariableW(L"ProgramFiles", envBuf, MAX_PATH) > 0) {
        candidates.push_back(fs::path(envBuf) / L"ffmpeg" / L"bin" / L"ffprobe.exe");
    }
    candidates.push_back(modRoot / L"ffprobe.exe");
    candidates.push_back(modRoot / L"bin" / L"ffprobe.exe");
    candidates.push_back(modRoot / L"dlls" / L"ffprobe.exe");
    for (const auto& c : candidates) {
        if (fs::exists(c)) return c.wstring();
    }
    wchar_t found[MAX_PATH]{};
    if (SearchPathW(nullptr, L"ffprobe.exe", nullptr, MAX_PATH, found, nullptr) > 0) {
        return std::wstring(found);
    }
    if (SearchPathW(nullptr, L"ffmpeg.exe", nullptr, MAX_PATH, found, nullptr) > 0) {
        fs::path sib = fs::path(found).parent_path() / L"ffprobe.exe";
        if (fs::exists(sib)) return sib.wstring();
    }
    return L"";
}

std::vector<uint8_t> BuildLowLevelTestWav16Stereo(uint32_t sampleRate, uint32_t totalFrames) {
    const uint32_t dataBytes = totalFrames * 4u;
    std::vector<uint8_t> wav(44u + dataBytes, 0u);
    auto wr32 = [&](size_t off, uint32_t v) { std::memcpy(wav.data() + off, &v, 4); };
    auto wr16 = [&](size_t off, uint16_t v) { std::memcpy(wav.data() + off, &v, 2); };
    std::memcpy(wav.data() + 0, "RIFF", 4);
    wr32(4, 36u + dataBytes);
    std::memcpy(wav.data() + 8, "WAVE", 4);
    std::memcpy(wav.data() + 12, "fmt ", 4);
    wr32(16, 16u);
    wr16(20, 1u); // PCM
    wr16(22, 2u); // stereo
    wr32(24, sampleRate);
    wr32(28, sampleRate * 4u);
    wr16(32, 4u);
    wr16(34, 16u);
    std::memcpy(wav.data() + 36, "data", 4);
    wr32(40, dataBytes);
    auto* dst = reinterpret_cast<int16_t*>(wav.data() + 44u);
    for (uint32_t i = 0; i < totalFrames; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(sampleRate);
        const int16_t s = static_cast<int16_t>(std::llround(220.0 * std::sin(2.0 * kPi * 440.0 * t)));
        dst[i * 2]     = s;
        dst[i * 2 + 1] = s;
    }
    return wav;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    fs::path dllPath = (argc >= 2) ? fs::path(argv[1]) : fs::path(L"Mods/UECapture/dlls/main.dll");
    fs::path outDir  = (argc >= 3) ? fs::path(argv[2]) : fs::path(L"build/det_audio_out");
    fs::create_directories(outDir);

    if (!RunCase1_WavRf64AndFormatValidation(outDir)) return 1;

    HMODULE hMod = LoadLibraryW(dllPath.c_str());
    if (!hMod) {
        std::fprintf(stderr, "Failed to load main.dll: %ls (err=%lu)\n", dllPath.c_str(), GetLastError());
        return 2;
    }

    using PFN_Init      = int(__cdecl*)(const wchar_t*);
    using PFN_Shutdown  = void(__cdecl*)(void);
    using PFN_Tick      = void(__cdecl*)(void);
    using PFN_SetLag    = void(__cdecl*)(int);
    using PFN_SetMute   = void(__cdecl*)(int);
    using PFN_SetExtAck = void(__cdecl*)(int);
    using PFN_RegProv   = int32_t(__cdecl*)(const uecap_audio_provider_desc_t*, uint64_t*);
    using PFN_UnregProv = int32_t(__cdecl*)(uint64_t, uint32_t);
    using PFN_QuarCnt   = uint32_t(__cdecl*)(void);

    auto fnInit       = reinterpret_cast<PFN_Init>(GetProcAddress(hMod, "uecap_initialize"));
    auto fnShutdown   = reinterpret_cast<PFN_Shutdown>(GetProcAddress(hMod, "uecap_shutdown"));
    auto fnTick       = reinterpret_cast<PFN_Tick>(GetProcAddress(hMod, "uecap_notify_game_tick"));
    auto fnSetLag     = reinterpret_cast<PFN_SetLag>(GetProcAddress(hMod, "uecap_set_one_frame_lag_verified_for_test"));
    auto fnSetMute    = reinterpret_cast<PFN_SetMute>(GetProcAddress(hMod, "uecap_set_observed_session_mute_for_test"));
    auto fnSetExtAck  = reinterpret_cast<PFN_SetExtAck>(GetProcAddress(hMod, "uecap_set_external_engine_ack_for_test"));
    auto fnSetGtBr    = reinterpret_cast<PFN_SetExtAck>(GetProcAddress(hMod, "uecap_set_gt_bridge_active_for_test"));
    auto fnRegProv    = reinterpret_cast<PFN_RegProv>(GetProcAddress(hMod, "uecap_audio_register_provider"));
    auto fnUnregProv  = reinterpret_cast<PFN_UnregProv>(GetProcAddress(hMod, "uecap_audio_unregister_provider"));
    auto fnQuarCnt    = reinterpret_cast<PFN_QuarCnt>(GetProcAddress(hMod, "uecap_get_quarantined_audio_provider_count_for_test"));

    if (!fnInit || !fnShutdown || !fnTick || !fnSetLag || !fnSetMute || !fnSetExtAck || !fnSetGtBr || !fnRegProv || !fnUnregProv || !fnQuarCnt) {
        std::fprintf(stderr, "Missing required exports in main.dll!\n");
        return 3;
    }

    fs::path modRoot = dllPath.parent_path().parent_path();
    if (!fnInit(modRoot.wstring().c_str())) {
        std::fprintf(stderr, "uecap_initialize failed!\n");
        return 4;
    }

    HiddenD3D11Host d3d;
    if (!d3d.Init()) {
        std::fprintf(stderr, "HiddenD3D11Host Init failed!\n");
        fnShutdown();
        return 5;
    }
    // Warm up SwapChain Present observation
    for (uint32_t i = 0; i < 4; ++i) {
        fnTick();
        d3d.PresentFrame(i);
        Sleep(10);
    }

    // A held evidence file allows reads but denies the atomic replacement during abort.
    auto checkAbortSidecar = [&](const wchar_t* name, const char* mode) {
        const fs::path video = outDir / name;
        const fs::path evidence = video.wstring() + L".audio.json";
        HANDLE held = CreateFileW(evidence.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (held == INVALID_HANDLE_VALUE) return false;
        std::string start = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(video.wstring()) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":200,"
            "\"encoder\":\"software\",\"zero_copy\":false,\"capture_audio\":true,\"audio_mode\":\"" +
            mode + "\",\"audio_delivery\":\"wav\"}");
        std::string fin = start;
        if (Contains(start, "\"ok\":true")) {
            for (unsigned i = 0; i < 4; ++i) { fnTick(); d3d.PresentFrame(1000 + i); Sleep(15); }
            fin = CmdJson(hMod, R"({"op":"wait","timeout_ms":10000})");
        }
        CloseHandle(held);
        const auto audio = fin.find("\"audio\":{");
        const bool ok = Contains(fin, "\"state\":\"failed\"") && Contains(fin, "\"deliverable_ready\":false") &&
                        Contains(fin, "game_tick_stalled_no_ticks") && audio != std::string::npos &&
                        fin.find("; sidecar_write_failed: MoveFileExW", audio) != std::string::npos;
        std::printf("[R6-07] %s abort with locked sidecar: %s\n", mode, ok ? "PASS" : fin.c_str());
        return ok;
    };

    // --- Case 2: 10->60 Slow Render, 180->60 Fast Step-Driven (Same-Process Session 2!), Speaker Suppression, Clock Recovery, audio_stop Guard ---
    {
        std::printf("[Case 2] Testing 10->60 slow render + 180->60 fast render (Session 1 & Session 2) + live speaker recovery...\n");
        SynthMixerRunner mixer;
        mixer.impulseSamples = { 0, 12000, 23200 }; // Frame 0, Frame 15, Frame 29 at 48kHz @ 60fps (800 smp/frame)
        mixer.Start(hMod, 48000, 2, 0x3u, 440.0, 0.12f);
        Sleep(40); // Let live pass-through establish

        fnSetLag(1); // Simulate GT verified r.OneFrameThreadLag=0 for Lockstep Tier 1 proof

        // Pre-flight guard checks before Session 1
        {
            std::string r1 = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath((outDir / L"bad_sr.mp4").wstring()) +
                "\",\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"super_realtime_mult\":3.0}");
            if (!Contains(r1, "deterministic_audio_conflicts_with_super_realtime_dilation")) {
                std::fprintf(stderr, "[Case 2] FAIL: super_realtime_mult conflict not rejected! resp=%s\n", r1.c_str());
                return 10;
            }
            std::string r2 = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath((outDir / L"bad_mux.mp4").wstring()) +
                "\",\"capture_audio\":true,\"audio_delivery\":\"mux\"}");
            if (!Contains(r2, "audio_codec_required_for_mux_delivery")) {
                std::fprintf(stderr, "[Case 2] FAIL: missing audio_codec for mux not rejected! resp=%s\n", r2.c_str());
                return 11;
            }
            std::string r3 = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath((outDir / L"bad_pcm_mp4.mp4").wstring()) +
                "\",\"capture_audio\":true,\"audio_delivery\":\"mux\",\"audio_codec\":\"pcm_s24le\"}");
            if (!Contains(r3, "mp4_container_does_not_support_raw_pcm")) {
                std::fprintf(stderr, "[Case 2] FAIL: raw PCM in MP4 not rejected! resp=%s\n", r3.c_str());
                return 12;
            }
            // P1 #12: sub-0.1% super_realtime_mult (1.0005) must still be rejected!
            std::string r4 = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath((outDir / L"bad_sr_tiny.mp4").wstring()) +
                "\",\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"super_realtime_mult\":1.0005}");
            if (!Contains(r4, "deterministic_audio_conflicts_with_super_realtime_dilation")) {
                std::fprintf(stderr, "[Case 2] FAIL: tiny super_realtime_mult=1.0005 not rejected! resp=%s\n", r4.c_str());
                return 12;
            }
            // P1 #8: same-path output_path / audio_wav_path collision rejected before starting!
            fs::path colPath = outDir / L"collide_same.mp4";
            std::string r5 = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(colPath.wstring()) +
                "\",\"audio_wav_path\":\"" + EscapeJsonPath(colPath.wstring()) +
                "\",\"capture_audio\":true,\"audio_mode\":\"deterministic\"}");
            if (!Contains(r5, "audio_output_path_conflicts_with_video_output_path")) {
                std::fprintf(stderr, "[Case 2] FAIL: output_path == audio_wav_path collision not rejected! resp=%s\n", r5.c_str());
                return 12;
            }
            // P1 #11: Tier 3 process_loopback enforces audio_max_tier and allow_unverified_audio_mux!
            std::string r6 = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath((outDir / L"bad_t3_tier.mp4").wstring()) +
                "\",\"capture_audio\":true,\"audio_mode\":\"realtime\",\"audio_max_tier\":\"tier1\"}");
            if (!Contains(r6, "audio_tier_exceeds_max_tier")) {
                std::fprintf(stderr, "[Case 2] FAIL: Tier 3 loopback with audio_max_tier=tier1 not rejected! resp=%s\n", r6.c_str());
                return 12;
            }
            std::string r7 = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath((outDir / L"bad_t3_mux.mp4").wstring()) +
                "\",\"capture_audio\":true,\"audio_mode\":\"realtime\",\"audio_delivery\":\"mux\",\"audio_codec\":\"aac\"}");
            if (!Contains(r7, "refused_mux_of_unverified_audio_tier")) {
                std::fprintf(stderr, "[Case 2] FAIL: Tier 3 loopback mux without allow_unverified_audio_mux not rejected! resp=%s\n", r7.c_str());
                return 12;
            }
            // R2 P1 #6: audio_codec == "copy" must be rejected at start!
            std::string r8 = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath((outDir / L"bad_copy_mux.mp4").wstring()) +
                "\",\"capture_audio\":true,\"audio_mode\":\"realtime\",\"audio_delivery\":\"mux\",\"audio_codec\":\"copy\",\"allow_unverified_audio_mux\":true}");
            if (!Contains(r8, "unsupported_audio_codec_copy_requires_explicit_encode_codec")) {
                std::fprintf(stderr, "[Case 2] FAIL: audio_codec=copy not rejected! resp=%s\n", r8.c_str());
                return 12;
            }
        }

        // Subcase 2A: 10 fps -> 60 fps slow render (30 frames @ ~35ms/frame vs 10ms hw timer)
        UINT64 preRecordClockPos = 0;
        mixer.clk->GetPosition(&preRecordClockPos, nullptr);
        fs::path vid2a = outDir / L"case2a_10to60.mp4";
        fs::path wav2a = outDir / L"case2a_10to60.mp4.master.wav";
        fs::path json2a = outDir / L"case2a_10to60.mp4.audio.json";

        std::string start2a = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2a.wstring()) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\",\"audio_delivery\":\"wav\"}");
        if (!Contains(start2a, "\"ok\":true")) {
            std::fprintf(stderr, "[Case 2A] Start failed: %s\n", start2a.c_str());
            return 13;
        }
        // Latch impulse origin & hardware speaker silence baseline AFTER `start` armed virtualization!
        mixer.sessionOrigin.store(mixer.sampleCursor.load(), std::memory_order_release);
        const uint64_t hwNzBefore = mixer.client->RenderClient()->m_hwNonZeroFrames.load();

        // Adversarial check: concurrent external `audio_stop` MUST be rejected with `video_session_owns_audio`!
        std::string hijackStop = CmdJson(hMod, "{\"op\":\"audio_stop\"}");
        if (!Contains(hijackStop, "video_session_owns_audio")) {
            std::fprintf(stderr, "[Case 2A] FAIL: external audio_stop was not blocked! resp=%s\n", hijackStop.c_str());
            return 14;
        }

        uint64_t prevClockPos = preRecordClockPos;
        for (uint32_t f = 0; f < 30; ++f) {
            Sleep(35); // Deliberately slower than 16.67ms (and multiple 10ms hw timer ticks!)
            fnTick();
            d3d.PresentFrame(f);
            UINT64 pos = 0;
            if (SUCCEEDED(mixer.clk->GetPosition(&pos, nullptr))) {
                if (pos < prevClockPos) {
                    std::fprintf(stderr, "[Case 2A] FAIL: IAudioClock moved backward during recording! %llu < %llu\n",
                                 static_cast<unsigned long long>(pos), static_cast<unsigned long long>(prevClockPos));
                    return 15;
                }
                if (f == 1 && preRecordClockPos > 0 && pos <= preRecordClockPos) {
                    std::fprintf(stderr, "[Case 2A] FAIL: IAudioClock stalled at pre-record pos %llu on Frame 1 (pos=%llu)!\n",
                                 static_cast<unsigned long long>(preRecordClockPos), static_cast<unsigned long long>(pos));
                    return 15;
                }
                prevClockPos = pos;
            }
        }
        // Snapshot hardware non-zero counter BEFORE stopping (while speaker suppression is active!)
        const uint64_t hwNzDuring = mixer.client->RenderClient()->m_hwNonZeroFrames.load() - hwNzBefore;
        // Exercise non-blocking async stop + wait!
        std::string asyncStopResp = CmdJson(hMod, "{\"op\":\"stop\",\"async\":true}");
        if (!Contains(asyncStopResp, "\"async_stop_dispatched\":true")) {
            std::fprintf(stderr, "[Case 2A] FAIL: async stop did not return immediately! resp=%s\n", asyncStopResp.c_str());
            return 16;
        }
        std::string final2a = CmdJson(hMod, "{\"op\":\"wait\",\"timeout_ms\":30000}");
        if (!Contains(final2a, "\"state\":\"completed\"") ||
            !Contains(final2a, "\"tier\":\"tier1_verified_deterministic\"") ||
            !Contains(final2a, "\"film_sync_verified\":true") ||
            !Contains(final2a, "\"audio_muxed\":false") ||
            !Contains(final2a, "\"deliverable_ready\":true"))
        {
            std::fprintf(stderr, "[Case 2A] FAIL: unexpected final status: %s\n", final2a.c_str());
            return 17;
        }
        if (hwNzDuring > 480) { // Allow at most 1 in-flight buffer that started right before BeginSession
            std::fprintf(stderr, "[Case 2A] FAIL: hardware speaker output leaked %llu non-zero frames during suppression!\n",
                         static_cast<unsigned long long>(hwNzDuring));
            return 18;
        }

        // Verify live speaker recovery & monotonic clock AFTER stop!
        Sleep(45);
        UINT64 postStopPos = 0;
        mixer.clk->GetPosition(&postStopPos, nullptr);
        const uint64_t hwNzAfterStop = mixer.client->RenderClient()->m_hwNonZeroFrames.load() - hwNzBefore - hwNzDuring;
        if (postStopPos < prevClockPos || hwNzAfterStop == 0) {
            std::fprintf(stderr, "[Case 2A] FAIL: live audio recovery failed! postPos=%llu prevPos=%llu hwAfter=%llu\n",
                         static_cast<unsigned long long>(postStopPos),
                         static_cast<unsigned long long>(prevClockPos),
                         static_cast<unsigned long long>(hwNzAfterStop));
            return 19;
        }

        ParsedWav pw2a{};
        if (!ParseWavFile(wav2a, pw2a) || pw2a.dataBytes != 24000ull * 8ull || !fs::exists(json2a)) {
            std::fprintf(stderr, "[Case 2A] FAIL: WAV byte count mismatch: %llu vs %llu\n",
                         static_cast<unsigned long long>(pw2a.dataBytes), 24000ull * 8ull);
            return 20;
        }
        const int64_t impHead = FindImpulseInWindow(pw2a, 0, 960);
        const int64_t impMid  = FindImpulseInWindow(pw2a, 11520, 12960);
        const int64_t impTail = FindImpulseInWindow(pw2a, 22720, 24000);
        if (impHead < 0 || impMid < 0 || impTail < 0) {
            std::fprintf(stderr, "[Case 2A] FAIL: head/mid/tail impulses misaligned! head=%lld mid=%lld tail=%lld\n",
                         static_cast<long long>(impHead), static_cast<long long>(impMid), static_cast<long long>(impTail));
            return 21;
        }

        // Subcase 2B: Same-process Session 2 (`180 -> 60` fast step-driven!) + Explicit ALAC MP4 Mux (`audio_delivery: "both"`)!
        fs::path vid2b = outDir / L"case2b_180to60_alac.mp4";
        fs::path wav2b = outDir / L"case2b_180to60_alac.mp4.master.wav";
        std::string start2b = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2b.wstring()) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
            "\"audio_delivery\":\"both\",\"audio_codec\":\"alac\"}");
        if (!Contains(start2b, "\"ok\":true")) {
            std::fprintf(stderr, "[Case 2B] Session 2 Start failed: %s\n", start2b.c_str());
            return 22;
        }
        mixer.sessionOrigin.store(mixer.sampleCursor.load(), std::memory_order_release);
        for (uint32_t f = 0; f < 30; ++f) {
            fnTick();
            d3d.PresentFrame(100 + f); // Zero sleep (~180+ fps fast step driving!)
        }
        std::string final2b = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":30000}");
        if (!Contains(final2b, "\"state\":\"completed\"") ||
            !Contains(final2b, "\"tier\":\"tier1_verified_deterministic\"") ||
            !Contains(final2b, "\"audio_muxed\":true") ||
            !fs::exists(wav2b))
        {
            std::fprintf(stderr, "[Case 2B] Session 2 ALAC both delivery failed: %s\n", final2b.c_str());
            return 23;
        }

        // Subcase 2B-mux (F-P3-04): Successful deterministic `audio_delivery == "mux"` MUST delete intermediate WAVs
        // AND clear output_path / track wav_path in BOTH status JSON and rewritten `.audio.json` sidecar!
        {
            fs::path vid2bm = outDir / L"case2b_mux_clean.mp4";
            fs::path wav2bm = outDir / L"case2b_mux_clean.mp4.master.wav";
            fs::path js2bm  = outDir / L"case2b_mux_clean.mp4.audio.json";
            std::string start2bm = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2bm.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_delivery\":\"mux\",\"audio_codec\":\"alac\"}");
            if (!Contains(start2bm, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 2B-mux] Start failed: %s\n", start2bm.c_str());
                return 23;
            }
            mixer.sessionOrigin.store(mixer.sampleCursor.load(), std::memory_order_release);
            for (uint32_t f = 0; f < 20; ++f) {
                fnTick();
                d3d.PresentFrame(140 + f);
            }
            std::string final2bm = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":30000}");
            const std::string side2bm = ReadTextFile(js2bm);
            if (!Contains(final2bm, "\"state\":\"completed\"") ||
                !Contains(final2bm, "\"audio_muxed\":true") ||
                !Contains(final2bm, "\"output_path\":\"\"") ||
                !Contains(final2bm, "\"wav_path\":\"\"") ||
                fs::exists(wav2bm) ||
                !fs::exists(js2bm) ||
                !Contains(side2bm, "\"ok\":true") ||
                !Contains(side2bm, "\"output_path\":\"\"") ||
                Contains(side2bm, ".wav"))
            {
                std::fprintf(stderr,
                    "[Case 2B-mux] FAIL: successful mux left stale WAV path in status or sidecar! wavExists=%d fin=%s side=%s\n",
                    fs::exists(wav2bm) ? 1 : 0, final2bm.c_str(), side2bm.c_str());
                return 23;
            }
        }

        // Subcase 2C: Honest Tier 2 capping when pacing is `every_present` (unproven step binding!)
        fs::path vid2c = outDir / L"case2c_tier1_refused.mp4";
        std::string start2c = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2c.wstring()) +
            "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
        if (Contains(start2c, "\"ok\":true")) {
            for (uint32_t f = 0; f < 10; ++f) d3d.PresentFrame(200 + f);
            std::string fin2c = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            if (!Contains(fin2c, "\"state\":\"failed\"") || !Contains(fin2c, "audio_tier_requirement_not_met")) {
                std::fprintf(stderr, "[Case 2C] FAIL: unproven every_present was not rejected by tier1! resp=%s\n", fin2c.c_str());
                return 24;
            }
        }

        // Subcase 2D: P1 #6 — 0-frame fail-closed vs real observed session mute with/without allow_session_mute!
        mixer.suppressProduction.store(true, std::memory_order_release);
        // 2D-1: allow_session_mute=true WITHOUT observed mute -> MUST NOT claim silent_due_to_session_mute; MUST fail with zero_audio_frames_captured!
        fnSetMute(0);
        {
            fs::path vid2d1 = outDir / L"case2d1_zero_unmuted.mp4";
            std::string start2d1 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2d1.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\",\"allow_session_mute\":true,"
                "\"audio_step_progress_timeout_ms\":40}");
            if (!Contains(start2d1, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 2D-1] Start failed: %s\n", start2d1.c_str());
                return 25;
            }
            for (uint32_t f = 0; f < 5; ++f) { fnTick(); d3d.PresentFrame(300 + f); }
            std::string fin2d1 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            if (!Contains(fin2d1, "\"state\":\"failed\"") ||
                !Contains(fin2d1, "\"silent_due_to_session_mute\":false") ||
                !Contains(fin2d1, "zero_audio_frames_captured"))
            {
                std::fprintf(stderr, "[Case 2D-1] FAIL: unmuted 0-frame session did not fail closed properly! resp=%s\n", fin2d1.c_str());
                return 25;
            }
        }
        // 2D-2: Observed mute + allow_session_mute=false -> silent_due_to_session_mute:true AND failed!
        fnSetMute(1);
        {
            fs::path vid2d2 = outDir / L"case2d2_session_mute_fail.mp4";
            std::string start2d2 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2d2.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\",\"allow_session_mute\":false,"
                "\"audio_step_progress_timeout_ms\":40}");
            if (!Contains(start2d2, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 2D-2] Start failed: %s\n", start2d2.c_str());
                return 25;
            }
            for (uint32_t f = 0; f < 5; ++f) { fnTick(); d3d.PresentFrame(310 + f); }
            std::string fin2d2 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            if (!Contains(fin2d2, "\"silent_due_to_session_mute\":true") || !Contains(fin2d2, "\"state\":\"failed\"")) {
                std::fprintf(stderr, "[Case 2D-2] FAIL: observed mute without allow_session_mute did not fail closed! resp=%s\n", fin2d2.c_str());
                return 25;
            }
        }
        // 2D-3: Observed mute + allow_session_mute=true + tier2 -> degraded silent WAV completes at Tier 2!
        {
            fs::path vid2d3 = outDir / L"case2d3_session_mute_degraded.mp4";
            fs::path wav2d3 = outDir / L"case2d3_session_mute_degraded.mp4.master.wav";
            std::string start2d3 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2d3.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\",\"allow_session_mute\":true,"
                "\"audio_step_progress_timeout_ms\":40}");
            if (!Contains(start2d3, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 2D-3] Start failed: %s\n", start2d3.c_str());
                return 25;
            }
            for (uint32_t f = 0; f < 6; ++f) { fnTick(); d3d.PresentFrame(320 + f); }
            std::string fin2d3 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            ParsedWav pw2d3{};
            if (!Contains(fin2d3, "\"state\":\"completed\"") ||
                !Contains(fin2d3, "\"silent_due_to_session_mute\":true") ||
                !Contains(fin2d3, "\"tier\":\"tier2_candidate_deterministic\"") ||
                !ParseWavFile(wav2d3, pw2d3) || pw2d3.dataBytes != 6ull * 800ull * 8ull)
            {
                std::fprintf(stderr, "[Case 2D-3] FAIL: allow_session_mute=true degraded Tier 2 silent WAV mismatch! bytes=%llu resp=%s\n",
                             static_cast<unsigned long long>(pw2d3.dataBytes), fin2d3.c_str());
                return 25;
            }
        }
        fnSetMute(0);
        mixer.suppressProduction.store(false, std::memory_order_release);

        // Subcase 2G: P1 #5 — `--no-suppress-speakers` (`audio_suppress_speakers: false`) monitors captured PCM to hardware!
        {
            fs::path vid2g = outDir / L"case2g_monitor_speakers.mp4";
            fs::path wav2g = outDir / L"case2g_monitor_speakers.mp4.master.wav";
            std::string start2g = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2g.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\",\"audio_suppress_speakers\":false}");
            if (!Contains(start2g, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 2G] Start failed: %s\n", start2g.c_str());
                return 25;
            }
            const uint64_t hwNzStart2g = mixer.client->RenderClient()->m_hwNonZeroFrames.load();
            for (uint32_t f = 0; f < 15; ++f) {
                Sleep(15); // Give 10ms hw timer opportunity to pull buffered monitor PCM
                fnTick();
                d3d.PresentFrame(350 + f);
            }
            const uint64_t hwNzDuring2g = mixer.client->RenderClient()->m_hwNonZeroFrames.load() - hwNzStart2g;
            std::string fin2g = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            ParsedWav pw2g{};
            if (!Contains(fin2g, "\"state\":\"completed\"") || hwNzDuring2g == 0 ||
                !ParseWavFile(wav2g, pw2g) || pw2g.dataBytes != 15ull * 800ull * 8ull)
            {
                std::fprintf(stderr, "[Case 2G] FAIL: audio_suppress_speakers=false did not play monitor audio! hwNz=%llu bytes=%llu fin=%s\n",
                             static_cast<unsigned long long>(hwNzDuring2g), static_cast<unsigned long long>(pw2g.dataBytes), fin2g.c_str());
                return 25;
            }
        }

        // Subcase 2E: Pre-roll (`skip_initial_frames: 5`) alignment check!
        fs::path vid2e = outDir / L"case2e_skip5.mp4";
        fs::path wav2e = outDir / L"case2e_skip5.mp4.master.wav";
        mixer.impulseSamples = { 4000 }; // Exact sample start of source frame 5 (5 * 800 = 4000)!
        std::string start2e = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2e.wstring()) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"skip_initial_frames\":5,\"encoder\":\"software\",\"zero_copy\":false,"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
        if (!Contains(start2e, "\"ok\":true")) {
            std::fprintf(stderr, "[Case 2E] Start failed: %s\n", start2e.c_str());
            return 26;
        }
        mixer.sessionOrigin.store(mixer.sampleCursor.load(), std::memory_order_release);
        for (uint32_t f = 0; f < 20; ++f) {
            fnTick();
            d3d.PresentFrame(400 + f);
        }
        std::string fin2e = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
        ParsedWav pw2e{};
        if (!Contains(fin2e, "\"state\":\"completed\"") || !ParseWavFile(wav2e, pw2e) ||
            pw2e.dataBytes != 15ull * 800ull * 8ull || FindImpulseInWindow(pw2e, 0, 960) < 0)
        {
            std::fprintf(stderr, "[Case 2E] FAIL: skip_initial_frames=5 pre-roll misalignment! bytes=%llu fin=%s\n",
                         static_cast<unsigned long long>(pw2e.dataBytes), fin2e.c_str());
            return 27;
        }

        // Subcase 2F: Mid-session device/stream Stop() switch detected honestly (refuses Tier 1)!
        fs::path vid2f = outDir / L"case2f_dev_switch.mp4";
        std::string start2f = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2f.wstring()) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
        if (Contains(start2f, "\"ok\":true")) {
            for (uint32_t f = 0; f < 10; ++f) {
                if (f == 5) mixer.client->Stop();
                fnTick();
                d3d.PresentFrame(500 + f);
            }
            std::string fin2f = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            if (!Contains(fin2f, "\"device_switch_detected\":true") || !Contains(fin2f, "\"state\":\"failed\"")) {
                std::fprintf(stderr, "[Case 2F] FAIL: mid-session stream stop/switch not caught! fin=%s\n", fin2f.c_str());
                return 28;
            }
        }

        mixer.Stop();

        // Subcase 2H: P1 #6 — Initialized-but-stopped stream MUST NOT be bound as active deterministic audio (fail closed!)
        {
            SynthMixerRunner idleOnly;
            idleOnly.Start(hMod, 48000, 2, 0x3u, 440.0, 0.2f, false, /*callStart=*/false);
            fs::path vid2h = outDir / L"case2h_stopped_only.mp4";
            std::string st2h = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2h.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
            idleOnly.Stop();
            if (Contains(st2h, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 2H] FAIL: stopped-only WASAPI stream was falsely accepted! resp=%s\n", st2h.c_str());
                return 29;
            }
        }

        // Subcase 2I (R2 P1 #3): Valid ultra-quiet Float32 PCM (5e-7f, below 1e-6f) without SILENT flag MUST be preserved bit-faithfully!
        {
            SynthMixerRunner quietMixer;
            quietMixer.Start(hMod, 48000, 2, 0x3u, 440.0, 5e-7f);
            Sleep(25);
            fs::path vid2i = outDir / L"case2i_quiet_f32.mp4";
            fs::path wav2i = outDir / L"case2i_quiet_f32.mp4.master.wav";
            std::string st2i = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2i.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
            if (!Contains(st2i, "\"ok\":true")) {
                quietMixer.Stop();
                std::fprintf(stderr, "[Case 2I] Start failed: %s\n", st2i.c_str());
                return 29;
            }
            for (uint32_t f = 0; f < 10; ++f) { fnTick(); d3d.PresentFrame(550 + f); }
            std::string fin2i = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            quietMixer.Stop();
            ParsedWav pw2i{};
            float maxAbs = 0.0f;
            if (ParseWavFile(wav2i, pw2i)) {
                const auto* flt = reinterpret_cast<const float*>(pw2i.pcm.data());
                const size_t nSmp = pw2i.pcm.size() / sizeof(float);
                for (size_t i = 0; i < nSmp; ++i) {
                    const float a = std::fabs(flt[i]);
                    if (a > maxAbs) maxAbs = a;
                }
            }
            if (!Contains(fin2i, "\"state\":\"completed\"") ||
                !Contains(fin2i, "\"silent_due_to_session_mute\":false") ||
                pw2i.dataBytes != 10ull * 800ull * 8ull ||
                maxAbs < 4e-7f)
            {
                std::fprintf(stderr, "[Case 2I] FAIL: quiet 5e-7f Float32 PCM was zeroed or corrupted! bytes=%llu maxAbs=%.9g fin=%s\n",
                             static_cast<unsigned long long>(pw2i.dataBytes), maxAbs, fin2i.c_str());
                return 29;
            }
        }

        // Subcase 2J (D-A1 / D-05 Part A): Real XAudio2_9 / Wwise client caching GetBufferSize() == 960 once at init
        // MUST NOT suffer 960-sample padding skew, 500ms/frame stalls, or audio_stream_tail_shortfall!
        {
            SynthMixerRunner xaudioMixer;
            xaudioMixer.cacheBufferSizeAtInit = true;
            xaudioMixer.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
            Sleep(25);
            fnSetLag(1);
            fs::path vid2j = outDir / L"case2j_xaudio_cached_buf.mp4";
            fs::path wav2j = outDir / L"case2j_xaudio_cached_buf.mp4.master.wav";
            std::string st2j = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2j.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
            if (!Contains(st2j, "\"ok\":true")) {
                xaudioMixer.Stop();
                std::fprintf(stderr, "[Case 2J] Start failed: %s\n", st2j.c_str());
                return 29;
            }
            const uint64_t t2j0 = GetTickCount64();
            for (uint32_t f = 0; f < 30; ++f) {
                fnTick();
                d3d.PresentFrame(560 + f);
            }
            const uint64_t elapsed2j = GetTickCount64() - t2j0;
            std::string fin2j = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            xaudioMixer.Stop();
            ParsedWav pw2j{};
            if (elapsed2j >= 3000ull ||
                !Contains(fin2j, "\"state\":\"completed\"") ||
                !Contains(fin2j, "\"tier\":\"tier1_verified_deterministic\"") ||
                !Contains(fin2j, "\"film_sync_verified\":true") ||
                !Contains(fin2j, "\"dropped_frames\":0") ||
                !ParseWavFile(wav2j, pw2j) || pw2j.dataBytes != 30ull * 800ull * 8ull)
            {
                std::fprintf(stderr, "[Case 2J] FAIL: cached GetBufferSize=960 stalled or dropped tail! elapsed=%llums bytes=%llu fin=%s\n",
                             static_cast<unsigned long long>(elapsed2j),
                             static_cast<unsigned long long>(pw2j.dataBytes), fin2j.c_str());
                return 29;
            }
        }

        // Subcase 2J2 (D-05 real XAudio2_9 double-buffer holdoff): Double-buffered mixer requiring
        // `bufSz - pad >= 2 * period` (0 padding whenever behind budget) MUST NOT suffer `-480` tail shortfall
        // or drop from Tier 1 (`virtual_wasapi_async_pipeline_lag`).
        {
            SynthMixerRunner xaudio29DoubleBuf;
            xaudio29DoubleBuf.cacheBufferSizeAtInit   = true;
            xaudio29DoubleBuf.requireDoubleBufferRoom = true;
            xaudio29DoubleBuf.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
            Sleep(25);
            fnSetLag(1);
            fs::path vid2j2 = outDir / L"case2j2_xaudio29_double_buf.mp4";
            fs::path wav2j2 = outDir / L"case2j2_xaudio29_double_buf.mp4.master.wav";
            std::string st2j2 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2j2.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
            if (!Contains(st2j2, "\"ok\":true")) {
                xaudio29DoubleBuf.Stop();
                std::fprintf(stderr, "[Case 2J2] Start failed: %s\n", st2j2.c_str());
                return 29;
            }
            const uint64_t t2j2 = GetTickCount64();
            for (uint32_t f = 0; f < 30; ++f) {
                fnTick();
                d3d.PresentFrame(6000 + f);
            }
            const uint64_t elapsed2j2 = GetTickCount64() - t2j2;
            std::string fin2j2 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            xaudio29DoubleBuf.Stop();
            ParsedWav pw2j2{};
            if (elapsed2j2 >= 3000ull ||
                !Contains(fin2j2, "\"state\":\"completed\"") ||
                !Contains(fin2j2, "\"tier\":\"tier1_verified_deterministic\"") ||
                !Contains(fin2j2, "\"film_sync_verified\":true") ||
                !Contains(fin2j2, "\"dropped_frames\":0") ||
                !ParseWavFile(wav2j2, pw2j2) || pw2j2.dataBytes != 30ull * 800ull * 8ull)
            {
                std::fprintf(stderr, "[Case 2J2] FAIL: XAudio2_9 double-buffer threshold dropped tail! elapsed=%llums bytes=%llu fin=%s\n",
                             static_cast<unsigned long long>(elapsed2j2),
                             static_cast<unsigned long long>(pw2j2.dataBytes), fin2j2.c_str());
                return 29;
            }
        }

        // Subcase 2K (D-A1 / D-05 Part B + D-A3): Simulated Wwise GameThread-coupled 3-quantum (1440-frame) async lag
        // (never emits lagging quanta while OnPresent blocks!) MUST:
        //  (1) adaptively avoid 500ms/frame stalls (<3s for 20 frames),
        //  (2) honestly refuse Tier 1 (`virtual_wasapi_async_pipeline_lag`) AND delete temp .master.wav on failed `mux` (D-A3),
        //  (3) recover trailing 3 quanta during FinalizeSession tail drain under Tier 2 while staying honestly Tier 2!
        {
            SynthMixerRunner wwiseAsync;
            wwiseAsync.cacheBufferSizeAtInit = true;
            wwiseAsync.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
            Sleep(25);
            fnSetLag(1);

            // Stage 1: Tier 1 + audio_delivery="mux" -> must fail Tier 1 honestly AND remove intermediate .master.wav!
            fs::path vid2k1 = outDir / L"case2k_wwise_async_mux_fail.mkv";
            fs::path wav2k1 = outDir / L"case2k_wwise_async_mux_fail.mkv.master.wav";
            fs::path js2k1  = outDir / L"case2k_wwise_async_mux_fail.mkv.audio.json";
            std::string st2k1 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2k1.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_delivery\":\"mux\",\"audio_codec\":\"pcm_f32le\"}");
            if (!Contains(st2k1, "\"ok\":true")) {
                wwiseAsync.Stop();
                std::fprintf(stderr, "[Case 2K-1] Start failed: %s\n", st2k1.c_str());
                return 29;
            }
            const uint64_t orig2k1 = wwiseAsync.sampleCursor.load(std::memory_order_acquire);
            wwiseAsync.sessionOrigin.store(orig2k1, std::memory_order_release);
            wwiseAsync.allowedAsyncRenderCeiling.store(orig2k1, std::memory_order_release);
            const uint64_t t2k1 = GetTickCount64();
            for (uint32_t f = 0; f < 20; ++f) {
                fnTick();
                d3d.PresentFrame(595 + f);
                // Advance async pipeline ceiling ONLY after OnPresent returns (fixed 3-quantum = 1440-sample lag!)
                const uint64_t granted = (static_cast<uint64_t>(f) + 1ull) * 800ull;
                if (granted > 1440ull) {
                    wwiseAsync.allowedAsyncRenderCeiling.store(orig2k1 + (granted - 1440ull), std::memory_order_release);
                    SetEvent(wwiseAsync.appEvt);
                }
            }
            const uint64_t elapsed2k1 = GetTickCount64() - t2k1;
            std::string fin2k1 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            if (elapsed2k1 >= 3000ull ||
                !Contains(fin2k1, "\"state\":\"failed\"") ||
                !Contains(fin2k1, "\"tier\":\"tier2_candidate_deterministic\"") ||
                !Contains(fin2k1, "\"film_sync_verified\":false") ||
                !Contains(fin2k1, "\"tier_reason\":\"virtual_wasapi_async_pipeline_lag\"") ||
                fs::exists(wav2k1) ||
                !fs::exists(js2k1))
            {
                wwiseAsync.Stop();
                std::fprintf(stderr,
                    "[Case 2K-1] FAIL: async lag stalled, misgraded, or leaked failed-mux .master.wav! elapsed=%llums wavExists=%d jsExists=%d fin=%s\n",
                    static_cast<unsigned long long>(elapsed2k1),
                    fs::exists(wav2k1) ? 1 : 0, fs::exists(js2k1) ? 1 : 0, fin2k1.c_str());
                return 29;
            }

            // Stage 2: Tier 2 + tail flush during FinalizeSession -> fast capture + full 20-frame WAV recovered + honest Tier 2!
            wwiseAsync.allowedAsyncRenderCeiling.store(UINT64_MAX, std::memory_order_release);
            Sleep(25);
            fs::path vid2k2 = outDir / L"case2k_wwise_async_t2_drain.mp4";
            fs::path wav2k2 = outDir / L"case2k_wwise_async_t2_drain.mp4.master.wav";
            std::string st2k2 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2k2.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\","
                "\"audio_delivery\":\"wav\"}");
            if (!Contains(st2k2, "\"ok\":true")) {
                wwiseAsync.Stop();
                std::fprintf(stderr, "[Case 2K-2] Start failed: %s\n", st2k2.c_str());
                return 29;
            }
            const uint64_t orig2k2 = wwiseAsync.sampleCursor.load(std::memory_order_acquire);
            wwiseAsync.sessionOrigin.store(orig2k2, std::memory_order_release);
            wwiseAsync.allowedAsyncRenderCeiling.store(orig2k2, std::memory_order_release);
            const uint64_t t2k2 = GetTickCount64();
            for (uint32_t f = 0; f < 20; ++f) {
                fnTick();
                d3d.PresentFrame(620 + f);
                const uint64_t granted = (static_cast<uint64_t>(f) + 1ull) * 800ull;
                if (granted > 1440ull) {
                    wwiseAsync.allowedAsyncRenderCeiling.store(orig2k2 + (granted - 1440ull), std::memory_order_release);
                    SetEvent(wwiseAsync.appEvt);
                }
            }
            const uint64_t elapsed2k2 = GetTickCount64() - t2k2;
            // Release trailing 3 quanta shortly after stop enters FinalizeSession tail drain!
            std::thread tailReleaseThread([&]() {
                Sleep(15);
                wwiseAsync.allowedAsyncRenderCeiling.store(UINT64_MAX, std::memory_order_release);
                SetEvent(wwiseAsync.appEvt);
            });
            std::string fin2k2 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            tailReleaseThread.join();
            wwiseAsync.Stop();
            ParsedWav pw2k2{};
            if (elapsed2k2 >= 3000ull ||
                !Contains(fin2k2, "\"state\":\"completed\"") ||
                !Contains(fin2k2, "\"tier\":\"tier2_candidate_deterministic\"") ||
                !Contains(fin2k2, "\"film_sync_verified\":false") ||
                !Contains(fin2k2, "\"tier_reason\":\"virtual_wasapi_async_pipeline_lag\"") ||
                !ParseWavFile(wav2k2, pw2k2) || pw2k2.dataBytes != 20ull * 800ull * 8ull)
            {
                std::fprintf(stderr,
                    "[Case 2K-2] FAIL: Wwise async Tier 2 tail drain or honesty failed! elapsed=%llums bytes=%llu fin=%s\n",
                    static_cast<unsigned long long>(elapsed2k2),
                    static_cast<unsigned long long>(pw2k2.dataBytes), fin2k2.c_str());
                return 29;
            }
        }

        // Subcase 2L (D-A2 / D-06 + R1 P1 #1): Startup handshake (start_step == 0, 0 frames committed) replacing an
        // idle 0-frame boot stream with the main render stream — INCLUDING delayed final COM Release() AFTER the main
        // stream has advanced several frames — MUST NOT falsely flag mid_session_device_or_stream_switch!
        {
            SynthMixerRunner idleBootStream, mainRenderStream;
            idleBootStream.suppressProduction.store(true, std::memory_order_release);
            idleBootStream.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f, false, /*callStart=*/true);
            mainRenderStream.cacheBufferSizeAtInit = true;
            mainRenderStream.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f, false, /*callStart=*/false);
            Sleep(20);
            fnSetLag(1);

            fs::path vid2l = outDir / L"case2l_handshake_stream_start.mp4";
            fs::path wav2l = outDir / L"case2l_handshake_stream_start.mp4.master.wav";
            std::string st2l = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2l.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
            if (!Contains(st2l, "\"ok\":true")) {
                idleBootStream.Stop();
                mainRenderStream.Stop();
                std::fprintf(stderr, "[Case 2L] Start failed: %s\n", st2l.c_str());
                return 29;
            }
            // Step 0 handshake: Stop() old 0-frame stream WITHOUT releasing its last COM reference yet, then Start main!
            idleBootStream.StopWithoutRelease();
            mainRenderStream.StartAfterInit();
            for (uint32_t f = 0; f < 15; ++f) {
                if (f == 5) {
                    // Delayed COM Release-to-0 AFTER main stream has already advanced & committed frames!
                    idleBootStream.ReleaseAfterStop();
                }
                fnTick();
                d3d.PresentFrame(645 + f);
            }
            std::string fin2l = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            idleBootStream.ReleaseAfterStop();
            mainRenderStream.Stop();
            ParsedWav pw2l{};
            if (!Contains(fin2l, "\"state\":\"completed\"") ||
                !Contains(fin2l, "\"tier\":\"tier1_verified_deterministic\"") ||
                !Contains(fin2l, "\"film_sync_verified\":true") ||
                !Contains(fin2l, "\"device_switch_detected\":false") ||
                !ParseWavFile(wav2l, pw2l) || pw2l.dataBytes != 15ull * 800ull * 8ull)
            {
                std::fprintf(stderr, "[Case 2L] FAIL: start_step==0 stream handoff + delayed Release falsely flagged device_switch! bytes=%llu fin=%s\n",
                             static_cast<unsigned long long>(pw2l.dataBytes), fin2l.c_str());
                return 29;
            }
        }

        // Subcase 2M (D-07): Strict hardware WASAPI contract (AUDCLNT_E_OUT_OF_ORDER + AUDCLNT_E_BUFFER_TOO_LARGE +
        // event-driven full-quantum check) under `--no-suppress-speakers` (`audio_suppress_speakers: false`) followed
        // IMMEDIATELY by default suppressed capture + repeated rapid hw <-> virtual transitions with amplified overlap!
        {
            SynthMixerRunner d07Mixer;
            d07Mixer.cacheBufferSizeAtInit = true;
            d07Mixer.holdBeforeReleaseMs.store(2, std::memory_order_release);
            d07Mixer.Start(hMod, 48000, 2, 0x3u, 440.0, 0.20f);
            d07Mixer.EnableStrictHardwareContract(true);
            Sleep(35);
            fnSetLag(1);

            fs::path vid2m1 = outDir / L"case2m_s1_nosuppress.mp4";
            fs::path wav2m1 = outDir / L"case2m_s1_nosuppress.mp4.master.wav";
            fs::path js2m1  = outDir / L"case2m_s1_nosuppress.mp4.audio.json";
            std::string st2m1 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2m1.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_suppress_speakers\":false}");
            if (!Contains(st2m1, "\"ok\":true")) {
                d07Mixer.Stop();
                std::fprintf(stderr, "[Case 2M-1] Start failed: %s\n", st2m1.c_str());
                return 29;
            }
            // Wait past any pre-start pass-through release, then sample live hardware monitor output STRICTLY DURING recording!
            Sleep(15);
            const uint64_t hwNonZeroAtS1Start = d07Mixer.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);
            for (uint32_t f = 0; f < 20; ++f) {
                fnTick();
                d3d.PresentFrame(665 + f);
                Sleep(4);
            }
            Sleep(25); // Allow 10ms HwEventRelayCallback to pump live monitor PCM while still virtualized
            const uint64_t hwNonZeroDuringS1 = d07Mixer.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);
            std::string fin2m1 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            const std::string side2m1 = ReadTextFile(js2m1);

            // IMMEDIATELY start Session 2 with default speaker suppression (the exact D-07 live repro sequence!)
            fs::path vid2m2 = outDir / L"case2m_s2_default_suppress.mp4";
            fs::path wav2m2 = outDir / L"case2m_s2_default_suppress.mp4.master.wav";
            fs::path js2m2  = outDir / L"case2m_s2_default_suppress.mp4.audio.json";
            std::string st2m2 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2m2.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_suppress_speakers\":true}");
            if (!Contains(st2m2, "\"ok\":true")) {
                d07Mixer.Stop();
                std::fprintf(stderr, "[Case 2M-2] Immediate follow-up start failed: %s\n", st2m2.c_str());
                return 29;
            }
            for (uint32_t f = 0; f < 20; ++f) {
                fnTick();
                d3d.PresentFrame(690 + f);
                Sleep(2);
            }
            std::string fin2m2 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            const std::string side2m2 = ReadTextFile(js2m2);

            // Stress 4 additional rapid back-to-back hw <-> virtual transitions alternating audio_suppress_speakers
            bool rapidCyclesOk = true;
            for (int r = 0; r < 4; ++r) {
                Sleep(3);
                const bool wantSup = (r % 2 != 0);
                fs::path vidR = outDir / (L"case2m_rapid_" + std::to_wstring(r) + L".mp4");
                fs::path jsR  = outDir / (L"case2m_rapid_" + std::to_wstring(r) + L".mp4.audio.json");
                std::string stR = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidR.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                    "\"audio_suppress_speakers\":" + std::string(wantSup ? "true" : "false") + "}");
                if (!Contains(stR, "\"ok\":true")) { rapidCyclesOk = false; break; }
                for (uint32_t f = 0; f < 6; ++f) {
                    fnTick();
                    d3d.PresentFrame(715 + r * 10 + f);
                }
                std::string finR = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                const std::string sideR = ReadTextFile(jsR);
                const char* expectSupStr = wantSup ? "\"speaker_suppression_active\":true" : "\"speaker_suppression_active\":false";
                if (!Contains(finR, "\"state\":\"completed\"") ||
                    !Contains(finR, "\"tier\":\"tier1_verified_deterministic\"") ||
                    !Contains(sideR, expectSupStr))
                {
                    rapidCyclesOk = false;
                    std::fprintf(stderr, "[Case 2M-rapid-%d] FAIL: wantSup=%d fin=%s side=%s\n", r, wantSup ? 1 : 0, finR.c_str(), sideR.c_str());
                    break;
                }
            }

            const uint32_t oooErrs       = d07Mixer.client->RenderClient()->m_outOfOrderErrors.load(std::memory_order_acquire);
            const uint32_t nonQuantumErr = d07Mixer.client->RenderClient()->m_nonQuantumWrites.load(std::memory_order_acquire);
            const uint32_t cliGetErrs    = d07Mixer.clientGetBufferErrors.load(std::memory_order_acquire);
            d07Mixer.Stop();

            ParsedWav pw2m1{}, pw2m2{};
            if (!Contains(fin2m1, "\"state\":\"completed\"") ||
                !Contains(fin2m1, "\"tier\":\"tier1_verified_deterministic\"") ||
                !Contains(side2m1, "\"speaker_suppression_active\":false") ||
                !ParseWavFile(wav2m1, pw2m1) || pw2m1.dataBytes != 20ull * 800ull * 8ull ||
                hwNonZeroDuringS1 <= hwNonZeroAtS1Start ||
                !Contains(fin2m2, "\"state\":\"completed\"") ||
                !Contains(fin2m2, "\"tier\":\"tier1_verified_deterministic\"") ||
                !Contains(side2m2, "\"speaker_suppression_active\":true") ||
                !ParseWavFile(wav2m2, pw2m2) || pw2m2.dataBytes != 20ull * 800ull * 8ull ||
                !rapidCyclesOk ||
                oooErrs != 0 || nonQuantumErr != 0 || cliGetErrs != 0)
            {
                std::fprintf(stderr,
                    "[Case 2M] FAIL (D-07): hwNZDuringS1=%llu->%llu bytes1=%llu bytes2=%llu rapid=%d ooo=%u nonQ=%u cliErr=%u fin1=%s fin2=%s\n",
                    static_cast<unsigned long long>(hwNonZeroAtS1Start),
                    static_cast<unsigned long long>(hwNonZeroDuringS1),
                    static_cast<unsigned long long>(pw2m1.dataBytes),
                    static_cast<unsigned long long>(pw2m2.dataBytes),
                    rapidCyclesOk ? 1 : 0, oooErrs, nonQuantumErr, cliGetErrs,
                    fin2m1.c_str(), fin2m2.c_str());
                return 29;
            }
        }

        // Subcase 2N (D-A3 + R1 P1 #2): Post-FinalizeSession mux refusal & remux failure in CaptureManager MUST
        // delete all intermediate WAVs, set sidecar ok=false, and clear output_path / track wav_path!
        {
            // 2N-1: every_present + tier2 + audio_delivery=mux + allow_unverified_audio_mux=false -> FinalizeSession succeeds, Worker refuses mux!
            SynthMixerRunner m2n1;
            m2n1.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
            Sleep(20);
            fs::path vid2n1 = outDir / L"case2n1_worker_refuse_t2_mux.mkv";
            fs::path wav2n1 = outDir / L"case2n1_worker_refuse_t2_mux.mkv.master.wav";
            fs::path js2n1  = outDir / L"case2n1_worker_refuse_t2_mux.mkv.audio.json";
            std::string st2n1 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2n1.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\","
                "\"audio_delivery\":\"mux\",\"audio_codec\":\"pcm_f32le\",\"allow_unverified_audio_mux\":false}");
            if (!Contains(st2n1, "\"ok\":true")) {
                m2n1.Stop();
                std::fprintf(stderr, "[Case 2N-1] Start failed: %s\n", st2n1.c_str());
                return 29;
            }
            for (uint32_t f = 0; f < 10; ++f) { d3d.PresentFrame(760 + f); }
            std::string fin2n1 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            m2n1.Stop();
            const std::string side2n1 = ReadTextFile(js2n1);
            if (!Contains(fin2n1, "\"state\":\"failed\"") ||
                !Contains(fin2n1, "refused_mux_of_unverified_audio_tier") ||
                fs::exists(wav2n1) ||
                !fs::exists(js2n1) ||
                !Contains(side2n1, "\"ok\":false") ||
                !Contains(side2n1, "\"output_path\":\"\"") ||
                !Contains(side2n1, "\"wav_path\":\"\""))
            {
                std::fprintf(stderr, "[Case 2N-1] FAIL: refused Tier-2 mux leaked WAV or stale sidecar! wavExists=%d fin=%s side=%s\n",
                             fs::exists(wav2n1) ? 1 : 0, fin2n1.c_str(), side2n1.c_str());
                return 29;
            }

            // 2N-2: Multi-track raw_master + audio_delivery=mux -> FinalizeSession succeeds with 2 tracks, Worker refuses single-track mux!
            SynthMixerRunner m2n2a, m2n2b;
            m2n2a.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
            m2n2b.Start(hMod, 48000, 2, 0x3u, 880.0, 0.15f);
            Sleep(20);
            fnSetLag(1);
            fs::path vid2n2 = outDir / L"case2n2_multitrack_mux_refuse.mkv";
            fs::path wav2n2 = outDir / L"case2n2_multitrack_mux_refuse.mkv.master.wav";
            fs::path tr2n2a = outDir / L"case2n2_multitrack_mux_refuse.mkv.master.track0.wav";
            fs::path tr2n2b = outDir / L"case2n2_multitrack_mux_refuse.mkv.master.track1.wav";
            fs::path js2n2  = outDir / L"case2n2_multitrack_mux_refuse.mkv.audio.json";
            std::string st2n2 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2n2.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_delivery\":\"mux\",\"audio_codec\":\"pcm_f32le\",\"audio_mix_policy\":\"raw_master\"}");
            if (!Contains(st2n2, "\"ok\":true")) {
                m2n2a.Stop(); m2n2b.Stop();
                std::fprintf(stderr, "[Case 2N-2] Start failed: %s\n", st2n2.c_str());
                return 29;
            }
            for (uint32_t f = 0; f < 10; ++f) { fnTick(); d3d.PresentFrame(775 + f); }
            std::string fin2n2 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            m2n2a.Stop(); m2n2b.Stop();
            const std::string side2n2 = ReadTextFile(js2n2);
            if (!Contains(fin2n2, "\"state\":\"failed\"") ||
                !Contains(fin2n2, "multi_track_audio_requires_explicit_mix_policy_for_single_track_mux") ||
                fs::exists(wav2n2) || fs::exists(tr2n2a) || fs::exists(tr2n2b) ||
                !fs::exists(js2n2) ||
                !Contains(side2n2, "\"ok\":false") ||
                !Contains(side2n2, "\"output_path\":\"\"") ||
                Contains(side2n2, ".wav"))
            {
                std::fprintf(stderr, "[Case 2N-2] FAIL: multi-track mux refusal leaked track WAVs! w=%d t0=%d t1=%d fin=%s side=%s\n",
                             fs::exists(wav2n2) ? 1 : 0, fs::exists(tr2n2a) ? 1 : 0, fs::exists(tr2n2b) ? 1 : 0,
                             fin2n2.c_str(), side2n2.c_str());
                return 29;
            }

            // 2N-3: Actual RemuxVideoWithAudioNative failure (supported start config `.mov` + `opus` where ffmpeg remux exits non-zero) -> WAV MUST be deleted!
            SynthMixerRunner m2n3;
            m2n3.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
            Sleep(20);
            fnSetLag(1);
            fs::path vid2n3 = outDir / L"case2n3_remux_ffmpeg_fail.mov";
            fs::path wav2n3 = outDir / L"case2n3_remux_ffmpeg_fail.mov.master.wav";
            fs::path js2n3  = outDir / L"case2n3_remux_ffmpeg_fail.mov.audio.json";
            auto startBadMux = [&](const fs::path& path) {
                return CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(path.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_delivery\":\"mux\",\"audio_codec\":\"opus\"}");
            };
            std::string st2n3 = startBadMux(vid2n3);
            if (!Contains(st2n3, "\"ok\":true")) {
                m2n3.Stop();
                std::fprintf(stderr, "[Case 2N-3] Start failed: %s\n", st2n3.c_str());
                return 29;
            }
            for (uint32_t f = 0; f < 10; ++f) { fnTick(); d3d.PresentFrame(790 + f); }
            std::string fin2n3 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            // Hold the first, successful evidence file during the real failing ffmpeg remux.
            const auto video = outDir / (L"r7_mux_" + std::to_wstring(GetTickCount64()) + L".mov");
            const auto evidence = video.wstring() + L".audio.json";
            const auto started = startBadMux(video);
            if (!Contains(started, "\"ok\":true")) { m2n3.Stop(); return 29; }
            for (uint32_t f = 0; f < 10; ++f) { fnTick(); d3d.PresentFrame(800 + f); }
            std::atomic<bool> finished{false};
            HANDLE held = INVALID_HANDLE_VALUE;
            std::thread reader([&] {
                while (!finished.load()) {
                    held = CreateFileW(evidence.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (held != INVALID_HANDLE_VALUE) break;
                    Sleep(1);
                }
            });
            const auto rewrite = CmdJson(hMod, R"({"op":"stop","timeout_ms":20000})");
            finished.store(true);
            reader.join();
            if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
            m2n3.Stop();
            if (held == INVALID_HANDLE_VALUE || !Contains(rewrite, "native_audio_remux_ffmpeg_failed") ||
                !Contains(rewrite, "; sidecar_write_failed: MoveFileExW") || !Contains(rewrite, "\"state\":\"failed\"")) {
                std::fprintf(stderr, "[P2-B] mux rewrite error lost: %s\n", rewrite.c_str());
                return 29;
            }
            std::printf("[P2-B] mux failure + locked sidecar rewrite PASS\n");
            const std::string side2n3 = ReadTextFile(js2n3);
            if (!Contains(fin2n3, "\"state\":\"failed\"") ||
                !Contains(fin2n3, "native_audio_remux_ffmpeg_failed") ||
                fs::exists(wav2n3) ||
                !fs::exists(js2n3) ||
                !Contains(side2n3, "\"ok\":false") ||
                !Contains(side2n3, "\"output_path\":\"\"") ||
                !Contains(side2n3, "\"wav_path\":\"\""))
            {
                std::fprintf(stderr, "[Case 2N-3] FAIL: failed native remux leaked .master.wav or stale sidecar! wavExists=%d fin=%s side=%s\n",
                             fs::exists(wav2n3) ? 1 : 0, fin2n3.c_str(), side2n3.c_str());
                return 29;
            }
        }

        // Subcase 2O (D-A3 + R1 P1 #3): Aborted `mux` session clears sidecar output_path & deletes .tmp;
        // explicit_mix target failure deletes all intermediate track WAVs without leaving partial output!
        {
            // 2O-1: Trigger real aborted path via game_tick_stalled_no_ticks (200ms) under audio_delivery=mux!
            SynthMixerRunner m2o1;
            m2o1.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
            Sleep(20);
            fnSetLag(1);
            fs::path vid2o1 = outDir / L"case2o1_aborted_mux.mkv";
            fs::path wav2o1 = outDir / L"case2o1_aborted_mux.mkv.master.wav";
            fs::path js2o1  = outDir / L"case2o1_aborted_mux.mkv.audio.json";
            std::string st2o1 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2o1.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":200,\"allow_present_fallback\":false,"
                "\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_delivery\":\"mux\",\"audio_codec\":\"pcm_f32le\"}");
            if (!Contains(st2o1, "\"ok\":true")) {
                m2o1.Stop();
                std::fprintf(stderr, "[Case 2O-1] Start failed: %s\n", st2o1.c_str());
                return 29;
            }
            for (uint32_t f = 0; f < 4; ++f) { fnTick(); d3d.PresentFrame(805 + f); }
            // Stop sending fnTick() so Worker hits game_tick_stalled_no_ticks (m_abortDrain = true)!
            std::string fin2o1 = CmdJson(hMod, "{\"op\":\"wait\",\"timeout_ms\":10000}");
            const bool evidenceOk = checkAbortSidecar(L"r6_abort_det.mp4", "deterministic");
            m2o1.Stop();
            if (!evidenceOk) return 29;
            const std::string side2o1 = ReadTextFile(js2o1);
            bool anyTmp2o1 = false;
            for (const auto& ent : fs::directory_iterator(outDir)) {
                const std::wstring fn = ent.path().filename().wstring();
                if (fn.find(L"case2o1_aborted_mux.mkv") == 0 && fn.find(L".tmp") != std::wstring::npos) {
                    anyTmp2o1 = true;
                }
            }
            if (!Contains(fin2o1, "\"state\":\"failed\"") ||
                fs::exists(wav2o1) || anyTmp2o1 ||
                !fs::exists(js2o1) ||
                !Contains(side2o1, "\"ok\":false") ||
                !Contains(side2o1, "\"output_path\":\"\""))
            {
                std::fprintf(stderr, "[Case 2O-1] FAIL: aborted mux leaked WAV/tmp or kept output_path! wav=%d tmp=%d fin=%s side=%s\n",
                             fs::exists(wav2o1) ? 1 : 0, anyTmp2o1 ? 1 : 0, fin2o1.c_str(), side2o1.c_str());
                return 29;
            }

            // 2O-2: Multi-track explicit_mix where target audio_wav_path collides with an existing directory ->
            // Write/Open fails cleanly and all intermediate track0/track1 WAVs are deleted under audio_delivery=mux!
            SynthMixerRunner m2o2a, m2o2b;
            m2o2a.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
            m2o2b.Start(hMod, 48000, 2, 0x3u, 880.0, 0.15f);
            Sleep(20);
            fnSetLag(1);
            fs::path vid2o2 = outDir / L"case2o2_mix_write_fail.mkv";
            fs::path badMixDir = outDir / L"case2o2_blocked_mix_target.wav";
            std::error_code ec2o2;
            fs::create_directories(badMixDir, ec2o2);
            fs::path tr2o2a = outDir / L"case2o2_blocked_mix_target.track0.wav";
            fs::path tr2o2b = outDir / L"case2o2_blocked_mix_target.track1.wav";
            fs::path js2o2  = outDir / L"case2o2_mix_write_fail.mkv.audio.json";
            std::string st2o2 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2o2.wstring()) +
                "\",\"audio_wav_path\":\"" + EscapeJsonPath(badMixDir.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_delivery\":\"mux\",\"audio_codec\":\"pcm_f32le\",\"audio_mix_policy\":\"explicit_mix\"}");
            if (!Contains(st2o2, "\"ok\":true")) {
                m2o2a.Stop(); m2o2b.Stop();
                fs::remove_all(badMixDir, ec2o2);
                std::fprintf(stderr, "[Case 2O-2] Start failed: %s\n", st2o2.c_str());
                return 29;
            }
            for (uint32_t f = 0; f < 10; ++f) { fnTick(); d3d.PresentFrame(815 + f); }
            std::string fin2o2 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            m2o2a.Stop(); m2o2b.Stop();
            const std::string side2o2 = ReadTextFile(js2o2);
            const bool t0Exists = fs::exists(tr2o2a);
            const bool t1Exists = fs::exists(tr2o2b);
            fs::remove_all(badMixDir, ec2o2);
            if (!Contains(fin2o2, "\"state\":\"failed\"") ||
                t0Exists || t1Exists ||
                !fs::exists(js2o2) ||
                !Contains(side2o2, "\"ok\":false") ||
                !Contains(side2o2, "\"output_path\":\"\""))
            {
                std::fprintf(stderr, "[Case 2O-2] FAIL: explicit_mix failure leaked track WAVs! t0=%d t1=%d fin=%s side=%s\n",
                             t0Exists ? 1 : 0, t1Exists ? 1 : 0, fin2o2.c_str(), side2o2.c_str());
                return 29;
            }

            // 2O-3 (R2 P1 #1): Ownership guard — failed mux cleanup MUST NOT delete pre-existing `.master.wav` files
            // that the current session never created (both 0-PCM failure AND multi-track raw_master refusal)!
            {
                // 2O-3a: Zero-PCM session failure must preserve pre-existing master WAV at default/configured path!
                SynthMixerRunner mZero;
                mZero.suppressProduction.store(true, std::memory_order_release);
                mZero.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
                Sleep(20);
                fnSetLag(1);
                fs::path vid2o3a = outDir / L"case2o3a_zero_pcm_sentinel.mkv";
                fs::path sen2o3a = outDir / L"case2o3a_zero_pcm_sentinel.mkv.master.wav";
                fs::path js2o3a  = outDir / L"case2o3a_zero_pcm_sentinel.mkv.audio.json";
                const std::string kSenA = "SENTINEL_PRIOR_MASTER_ZERO_PCM_DO_NOT_DELETE";
                {
                    std::ofstream ofs(sen2o3a, std::ios::binary | std::ios::trunc);
                    ofs.write(kSenA.data(), static_cast<std::streamsize>(kSenA.size()));
                }
                std::string st2o3a = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2o3a.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\","
                    "\"audio_delivery\":\"mux\",\"audio_codec\":\"pcm_f32le\"}");
                if (!Contains(st2o3a, "\"ok\":true")) {
                    mZero.Stop();
                    std::fprintf(stderr, "[Case 2O-3a] Start failed: %s\n", st2o3a.c_str());
                    return 29;
                }
                for (uint32_t f = 0; f < 5; ++f) { fnTick(); d3d.PresentFrame(830 + f); }
                std::string fin2o3a = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                mZero.Stop();
                const std::string side2o3a = ReadTextFile(js2o3a);
                const std::string readSenA = ReadTextFile(sen2o3a);
                if (!Contains(fin2o3a, "\"state\":\"failed\"") ||
                    !fs::exists(sen2o3a) || readSenA != kSenA ||
                    !Contains(side2o3a, "\"ok\":false") ||
                    !Contains(side2o3a, "\"output_path\":\"\""))
                {
                    std::fprintf(stderr, "[Case 2O-3a] FAIL: zero-PCM mux cleanup deleted pre-existing sentinel WAV! exists=%d content='%s' fin=%s\n",
                                 fs::exists(sen2o3a) ? 1 : 0, readSenA.c_str(), fin2o3a.c_str());
                    return 29;
                }

                // 2O-3b: Multi-track raw_master refusal deletes session track0/track1 WAVs ONLY and preserves pre-existing master WAV!
                SynthMixerRunner mSen1, mSen2;
                mSen1.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
                mSen2.Start(hMod, 48000, 2, 0x3u, 880.0, 0.15f);
                Sleep(20);
                fnSetLag(1);
                fs::path vid2o3b = outDir / L"case2o3b_multitrack_sentinel.mkv";
                fs::path sen2o3b = outDir / L"case2o3b_multitrack_sentinel.mkv.master.wav";
                fs::path tr2o3b0 = outDir / L"case2o3b_multitrack_sentinel.mkv.master.track0.wav";
                fs::path tr2o3b1 = outDir / L"case2o3b_multitrack_sentinel.mkv.master.track1.wav";
                fs::path js2o3b  = outDir / L"case2o3b_multitrack_sentinel.mkv.audio.json";
                const std::string kSenB = "SENTINEL_PRIOR_MASTER_MULTITRACK_DO_NOT_DELETE";
                {
                    std::ofstream ofs(sen2o3b, std::ios::binary | std::ios::trunc);
                    ofs.write(kSenB.data(), static_cast<std::streamsize>(kSenB.size()));
                }
                std::string st2o3b = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2o3b.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                    "\"audio_delivery\":\"mux\",\"audio_codec\":\"pcm_f32le\",\"audio_mix_policy\":\"raw_master\"}");
                if (!Contains(st2o3b, "\"ok\":true")) {
                    mSen1.Stop(); mSen2.Stop();
                    std::fprintf(stderr, "[Case 2O-3b] Start failed: %s\n", st2o3b.c_str());
                    return 29;
                }
                for (uint32_t f = 0; f < 10; ++f) { fnTick(); d3d.PresentFrame(840 + f); }
                std::string fin2o3b = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                mSen1.Stop(); mSen2.Stop();
                const std::string side2o3b = ReadTextFile(js2o3b);
                const std::string readSenB = ReadTextFile(sen2o3b);
                if (!Contains(fin2o3b, "\"state\":\"failed\"") ||
                    !Contains(fin2o3b, "multi_track_audio_requires_explicit_mix_policy_for_single_track_mux") ||
                    fs::exists(tr2o3b0) || fs::exists(tr2o3b1) ||
                    !fs::exists(sen2o3b) || readSenB != kSenB ||
                    !Contains(side2o3b, "\"ok\":false") ||
                    !Contains(side2o3b, "\"output_path\":\"\""))
                {
                    std::fprintf(stderr, "[Case 2O-3b] FAIL: multi-track refusal deleted pre-existing sentinel or leaked tracks! sen=%d t0=%d t1=%d fin=%s\n",
                                 fs::exists(sen2o3b) ? 1 : 0, fs::exists(tr2o3b0) ? 1 : 0, fs::exists(tr2o3b1) ? 1 : 0, fin2o3b.c_str());
                    return 29;
                }
            }
        }
        // Subcase 2P (E33 4K Production Fixes #1):
        //  (1) Frame-0 GT-ahead anchor (`Starting -> engine_ack`, GT advances 3 ticks before first Present): 0 false mismatch, Tier 1!
        //  (2) `presentRejected` rollback on Frame 0 & mid-session with same-tick retry: 0 mismatch, 0 drop, Tier 1!
        //  (3) `presentRejected` mid-session without retry (lossy opt-in): honest Tier 2 + `first_tick_mismatch.stage=="post_rollback"`!
        //  (4) Real mid-session multi-tick coalescing: honest Tier 2 + `first_tick_mismatch` (`frame_index:5, step_ordinal:5, tick_delta:2, stage:"mid_session"`)!
        {
            auto extractSessionId = [](const std::string& json) -> uint64_t {
                const size_t pos = json.find("\"session_id\":");
                if (pos == std::string::npos) return 0;
                return std::strtoull(json.c_str() + pos + 13, nullptr, 10);
            };

            SynthMixerRunner m2p;
            m2p.cacheBufferSizeAtInit   = true;
            m2p.requireDoubleBufferRoom = true;
            m2p.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
            Sleep(25);
            fnSetLag(1);
            fnSetExtAck(1);

            // 2P-1: Starting -> engine_ack -> 3 GT ticks elapse BEFORE Frame 0 Present -> 0 mismatch & Tier 1!
            {
                fs::path vid = outDir / L"case2p1_frame0_gt_ahead.mp4";
                fs::path wav = outDir / L"case2p1_frame0_gt_ahead.mp4.master.wav";
                fs::path js  = outDir / L"case2p1_frame0_gt_ahead.mp4.audio.json";
                std::string st = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"engine_capture_options\":{\"fixed_fps\":60},\"engine_ack_timeout_ms\":5000,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
                const uint64_t sid = extractSessionId(st);
                if (!Contains(st, "\"state\":\"starting\"") || sid == 0) {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-1] Expected starting state! st=%s\n", st.c_str());
                    return 29;
                }
                std::string ack = CmdJson(hMod, "{\"op\":\"engine_ack\",\"session_id\":" + std::to_string(sid) + ",\"applied\":true}");
                if (!Contains(ack, "\"ok\":true")) {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-1] engine_ack failed! ack=%s\n", ack.c_str());
                    return 29;
                }
                // Simulate 4K 100% GPU load: GT advances 3 ticks BEFORE the very first Present enters Recording!
                fnTick(); fnTick(); fnTick();
                d3d.PresentFrame(900);
                for (uint32_t f = 1; f < 15; ++f) {
                    fnTick();
                    d3d.PresentFrame(900 + f);
                }
                std::string fin = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                const std::string side = ReadTextFile(js);
                ParsedWav pw{};
                if (!Contains(fin, "\"state\":\"completed\"") ||
                    !Contains(fin, "\"tier\":\"tier1_verified_deterministic\"") ||
                    !Contains(fin, "\"tick_delta_mismatches\":0") ||
                    Contains(side, "first_tick_mismatch") ||
                    !ParseWavFile(wav, pw) || pw.dataBytes != 15ull * 800ull * 8ull)
                {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-1] FAIL: Frame-0 GT-ahead anchor falsely degraded! bytes=%llu fin=%s side=%s\n",
                                 static_cast<unsigned long long>(pw.dataBytes), fin.c_str(), side.c_str());
                    return 29;
                }
            }

            // 2P-2: presentRejected on Frame 0 (followed by +2 tick jump!) AND mid-session Frame 4 with same-tick retry -> Tier 1!
            {
                fs::path vid = outDir / L"case2p2_present_reject_retry.mp4";
                fs::path wav = outDir / L"case2p2_present_reject_retry.mp4.master.wav";
                std::string st = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
                if (!Contains(st, "\"ok\":true")) {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-2] Start failed: %s\n", st.c_str());
                    return 29;
                }
                // Frame 0 rejected inside origPresent, then immediately retried on same tick!
                fnTick();
                const HRESULT rej0 = d3d.PresentRejectedFrame(920);
                d3d.PresentFrame(920);
                for (uint32_t f = 1; f < 10; ++f) {
                    fnTick();
                    if (f == 4) {
                        const HRESULT rej4 = d3d.PresentRejectedFrame(920 + f);
                        if (!FAILED(rej4)) {
                            fnSetExtAck(0); m2p.Stop();
                            std::fprintf(stderr, "[Case 2P-2] Expected FAILED hr on PresentRejectedFrame(4), got 0x%08X\n",
                                         static_cast<unsigned>(rej4));
                            return 29;
                        }
                    }
                    d3d.PresentFrame(920 + f);
                }
                std::string fin = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                ParsedWav pw{};
                if (!FAILED(rej0) ||
                    !Contains(fin, "\"state\":\"completed\"") ||
                    !Contains(fin, "\"tier\":\"tier1_verified_deterministic\"") ||
                    !Contains(fin, "\"tick_delta_mismatches\":0") ||
                    !Contains(fin, "\"dropped_frames\":0") ||
                    !ParseWavFile(wav, pw) || pw.dataBytes != 10ull * 800ull * 8ull)
                {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-2] FAIL: presentRejected same-tick retry degraded or dropped! bytes=%llu fin=%s\n",
                                 static_cast<unsigned long long>(pw.dataBytes), fin.c_str());
                    return 29;
                }
            }

            // 2P-3: Unretried mid-session presentRejected followed by next tick (lossy opt-in) -> stage=="post_rollback", tick_delta==2!
            {
                fs::path vid = outDir / L"case2p3_post_rollback_diag.mp4";
                fs::path js  = outDir / L"case2p3_post_rollback_diag.mp4.audio.json";
                std::string st = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":5000,\"strict_no_drop\":false,\"allow_frame_drop\":true,\"fail_on_drop\":false,"
                    "\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
                if (!Contains(st, "\"ok\":true")) {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-3] Start failed: %s\n", st.c_str());
                    return 29;
                }
                // Pace frames (~50 fps) under allow_frame_drop=true so WARP async CPU staging copies finish between
                // Presents and do not incur spurious ring_skips unrelated to PresentRejectedFrame.
                for (uint32_t f = 0; f < 4; ++f) {
                    fnTick();
                    d3d.PresentFrame(940 + f);
                    Sleep(20);
                }
                // Reject Frame 4 WITHOUT retrying on the same tick; next Present runs on next tick (tick_delta=2, post_rollback)!
                fnTick();
                (void)d3d.PresentRejectedFrame(944);
                Sleep(20);
                for (uint32_t f = 5; f < 10; ++f) {
                    fnTick();
                    d3d.PresentFrame(940 + f);
                    Sleep(20);
                }
                std::string fin = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                const std::string side = ReadTextFile(js);
                if (!Contains(fin, "\"state\":\"completed\"") ||
                    !Contains(fin, "\"tier\":\"tier2_candidate_deterministic\"") ||
                    !Contains(fin, "\"tier_reason\":\"multi_tick_coalesced_per_frame\"") ||
                    !Contains(side, "\"tick_delta_mismatches\":1") ||
                    !Contains(side, "\"first_tick_mismatch\":{") ||
                    !Contains(side, "\"tick_delta\":2") ||
                    !Contains(side, "\"stage\":\"post_rollback\""))
                {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-3] FAIL: post_rollback mismatch diagnostics wrong! fin=%s side=%s\n",
                                 fin.c_str(), side.c_str());
                    return 29;
                }
            }

            // 2P-4: Real mid-session multi-tick coalescing (2 GT ticks before Frame 5) -> stage=="mid_session", frame_index==5, step_ordinal==5!
            {
                fs::path vid = outDir / L"case2p4_mid_session_coalesce.mp4";
                fs::path js  = outDir / L"case2p4_mid_session_coalesce.mp4.audio.json";
                std::string st = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
                if (!Contains(st, "\"ok\":true")) {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-4] Start failed: %s\n", st.c_str());
                    return 29;
                }
                for (uint32_t f = 0; f < 10; ++f) {
                    fnTick();
                    if (f == 5) fnTick(); // Real mid-session 2-tick coalesce!
                    d3d.PresentFrame(960 + f);
                }
                std::string fin = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                const std::string side = ReadTextFile(js);
                if (!Contains(fin, "\"state\":\"completed\"") ||
                    !Contains(fin, "\"tier\":\"tier2_candidate_deterministic\"") ||
                    !Contains(fin, "\"tier_reason\":\"multi_tick_coalesced_per_frame\"") ||
                    !Contains(side, "\"tick_delta_mismatches\":1") ||
                    !Contains(side, "\"first_tick_mismatch\":{") ||
                    !Contains(side, "\"frame_index\":5") ||
                    !Contains(side, "\"step_ordinal\":5") ||
                    !Contains(side, "\"tick_delta\":2") ||
                    !Contains(side, "\"stage\":\"mid_session\""))
                {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-4] FAIL: mid_session coalescing diagnostics missing or wrong! fin=%s side=%s\n",
                                 fin.c_str(), side.c_str());
                    return 29;
                }
            }

            // 2P-5 (Review P1 #1): `skip_initial_frames=2` followed by pre-first-delivered-frame rollback + tick advance
            //      MUST NOT falsely mark the first real delivered video frame as `post_rollback` / Tier 2!
            //      AND once Delivered Frame 0 has committed, a mid-session 2-tick coalesce MUST still report `mid_session`!
            {
                // 2P-5a: Pre-skip 2 frames, reject first real delivered frame + advance GT +1 tick -> Tier 1 & 0 mismatches!
                fs::path vid = outDir / L"case2p5a_skip_initial_warmup_anchor.mp4";
                fs::path wav = outDir / L"case2p5a_skip_initial_warmup_anchor.mp4.master.wav";
                fs::path js  = outDir / L"case2p5a_skip_initial_warmup_anchor.mp4.audio.json";
                std::string st = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":5000,\"skip_initial_frames\":2,"
                    "\"strict_no_drop\":false,\"allow_frame_drop\":true,\"fail_on_drop\":false,"
                    "\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
                if (!Contains(st, "\"ok\":true")) {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-5a] Start failed: %s\n", st.c_str());
                    return 29;
                }
                // Two pre-skipped presents (must NOT prematurely lock `m_hasCapturedTickAnchor`!)
                fnTick(); d3d.PresentFrame(970); Sleep(20);
                fnTick(); d3d.PresentFrame(971); Sleep(20);
                // First real delivered frame (`index == 2`) hits rollback (`presentRejected`, same anchor rollback as D3D12 warming),
                // then GT advances to next tick before Delivered Frame 0 commits -> still establishes Frame-0 anchor cleanly!
                fnTick(); (void)d3d.PresentRejectedFrame(972); Sleep(20);
                for (uint32_t f = 0; f < 10; ++f) {
                    fnTick();
                    d3d.PresentFrame(973 + f);
                    Sleep(20);
                }
                std::string fin = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                const std::string side = ReadTextFile(js);
                ParsedWav pw{};
                if (!Contains(fin, "\"state\":\"completed\"") ||
                    !Contains(fin, "\"tier\":\"tier1_verified_deterministic\"") ||
                    !Contains(side, "\"tick_delta_mismatches\":0") ||
                    Contains(side, "first_tick_mismatch") ||
                    !ParseWavFile(wav, pw) || pw.dataBytes != 10ull * 800ull * 8ull)
                {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-5a] FAIL: skip_initial + pre-first-delivered rollback degraded Tier 1! bytes=%llu fin=%s side=%s\n",
                                 static_cast<unsigned long long>(pw.dataBytes), fin.c_str(), side.c_str());
                    return 29;
                }

                // 2P-5b: With `skip_initial_frames=2`, after Delivered Frame 0 commits, mid-session 2-tick coalesce
                //        at Delivered Frame 3 (`index == 5`) MUST still report `tick_delta_mismatches:1` + `stage:mid_session`!
                fs::path vidB = outDir / L"case2p5b_skip_initial_mid_coalesce.mp4";
                fs::path jsB  = outDir / L"case2p5b_skip_initial_mid_coalesce.mp4.audio.json";
                std::string stB = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidB.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"skip_initial_frames\":2,"
                    "\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
                if (!Contains(stB, "\"ok\":true")) {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-5b] Start failed: %s\n", stB.c_str());
                    return 29;
                }
                fnTick(); d3d.PresentFrame(985);
                fnTick(); d3d.PresentFrame(986);
                for (uint32_t f = 0; f < 8; ++f) {
                    fnTick();
                    if (f == 3) fnTick(); // Mid-session 2-tick coalesce after Delivered Frame 0 committed!
                    d3d.PresentFrame(987 + f);
                }
                std::string finB = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                const std::string sideB = ReadTextFile(jsB);
                if (!Contains(finB, "\"state\":\"completed\"") ||
                    !Contains(finB, "\"tier\":\"tier2_candidate_deterministic\"") ||
                    !Contains(finB, "\"tier_reason\":\"multi_tick_coalesced_per_frame\"") ||
                    !Contains(sideB, "\"tick_delta_mismatches\":1") ||
                    !Contains(sideB, "\"first_tick_mismatch\":{") ||
                    !Contains(sideB, "\"tick_delta\":2") ||
                    !Contains(sideB, "\"stage\":\"mid_session\""))
                {
                    fnSetExtAck(0); m2p.Stop();
                    std::fprintf(stderr, "[Case 2P-5b] FAIL: post-skip_initial mid_session coalescing missed! fin=%s side=%s\n",
                                 finB.c_str(), sideB.c_str());
                    return 29;
                }
            }
            fnSetExtAck(0);
            m2p.Stop();
        }

        // Subcase 2Q (E33 Production Fix #2): Same-process retry / pre-Frame-0 residual audio isolation (0 tail shortfall):
        //  (1) `Starting` pass-through silent drain flushes loud pre-start / previous-session audio before `engine_ack`
        //      (0 HW speaker leak during `Starting`, 0 pre-Frame-0 residual in WAV, 0 lost real Frame-0 audio)!
        //  (2) Stale in-flight virtual `GetBuffer..ReleaseBuffer` from Session 1 landing after Session 2 starts is
        //      100% absorbed by `inFlightSessionId` isolation (0 residual audio in Session 2, 0 `-480` tail shortfall)!
        {
            auto extractSessionId = [](const std::string& json) -> uint64_t {
                const size_t pos = json.find("\"session_id\":");
                if (pos == std::string::npos) return 0;
                return std::strtoull(json.c_str() + pos + 13, nullptr, 10);
            };
            auto maxAbsInFrameRange = [](const ParsedWav& pw, size_t fStart, size_t fEnd) -> float {
                const auto* flt = reinterpret_cast<const float*>(pw.pcm.data());
                const size_t totalF = pw.pcm.size() / (pw.channels * sizeof(float));
                const size_t hi = std::min(totalF, fEnd);
                float mx = 0.0f;
                for (size_t f = fStart; f < hi; ++f) {
                    for (uint16_t c = 0; c < pw.channels; ++c) {
                        mx = std::max(mx, std::fabs(flt[f * pw.channels + c]));
                    }
                }
                return mx;
            };

            SynthMixerRunner m2q;
            m2q.cacheBufferSizeAtInit   = true;
            m2q.requireDoubleBufferRoom = true;
            m2q.dynamicToneAmp.store(0.25f, std::memory_order_release);
            m2q.Start(hMod, 48000, 2, 0x3u, 440.0, 0.25f);
            Sleep(25);
            fnSetLag(1);
            fnSetExtAck(1);

            // 2Q-1a: Session 1 loud take
            {
                fs::path vid1 = outDir / L"case2q1_s1_loud.mp4";
                std::string st1 = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid1.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
                if (!Contains(st1, "\"ok\":true")) {
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr, "[Case 2Q-1a] Start failed: %s\n", st1.c_str());
                    return 29;
                }
                for (uint32_t f = 0; f < 10; ++f) { fnTick(); d3d.PresentFrame(980 + f); }
                std::string fin1 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                if (!Contains(fin1, "\"state\":\"completed\"") || !Contains(fin1, "\"tier\":\"tier1_verified_deterministic\"")) {
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr, "[Case 2Q-1a] Session 1 failed: %s\n", fin1.c_str());
                    return 29;
                }
            }

            // 2Q-1b: Immediate Session 2 entering `Starting` while loud residual tone plays, draining silently during `Starting`,
            //        then silent for Frames 0..4 and real tone starting at Frame 5!
            {
                fs::path vid2 = outDir / L"case2q1_s2_starting_drain.mp4";
                fs::path wav2 = outDir / L"case2q1_s2_starting_drain.mp4.master.wav";
                std::string st2 = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid2.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"engine_capture_options\":{\"fixed_fps\":60},\"engine_ack_timeout_ms\":5000,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                    "\"audio_suppress_speakers\":true}");
                const uint64_t sid2 = extractSessionId(st2);
                if (!Contains(st2, "\"state\":\"starting\"") || sid2 == 0) {
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr, "[Case 2Q-1b] Expected starting state! st=%s\n", st2.c_str());
                    return 29;
                }
                // Let live pass-through drain loud pre-start audio during `Starting`, proving cursor advances while HW stays silent!
                Sleep(15);
                const uint64_t curBeforeDrain = m2q.sampleCursor.load(std::memory_order_acquire);
                const uint64_t hwNzStart      = m2q.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);
                Sleep(45);
                const uint64_t curAfterDrain  = m2q.sampleCursor.load(std::memory_order_acquire);
                const uint64_t hwNzDuringSt   = m2q.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire) - hwNzStart;

                // Silence game audio before Recording begins (simulating quiet start of new attack/retry)
                m2q.dynamicToneAmp.store(0.0f, std::memory_order_release);
                Sleep(25);

                std::string ack2 = CmdJson(hMod, "{\"op\":\"engine_ack\",\"session_id\":" + std::to_string(sid2) + ",\"applied\":true}");
                if (!Contains(ack2, "\"ok\":true")) {
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr, "[Case 2Q-1b] engine_ack failed: %s\n", ack2.c_str());
                    return 29;
                }
                for (uint32_t f = 0; f < 15; ++f) {
                    if (f == 5) {
                        m2q.dynamicToneAmp.store(0.25f, std::memory_order_release);
                    }
                    fnTick();
                    d3d.PresentFrame(995 + f);
                }
                std::string fin2 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                ParsedWav pw2{};
                const bool parsed2 = ParseWavFile(wav2, pw2);
                const float headPeak2 = parsed2 ? maxAbsInFrameRange(pw2, 0, 3600) : 1.0f;
                const float bodyPeak2 = parsed2 ? maxAbsInFrameRange(pw2, 4800, 12000) : 0.0f;
                if (curAfterDrain <= curBeforeDrain || hwNzDuringSt > 0 ||
                    !Contains(fin2, "\"state\":\"completed\"") ||
                    !Contains(fin2, "\"tier\":\"tier1_verified_deterministic\"") ||
                    !parsed2 || pw2.dataBytes != 15ull * 800ull * 8ull ||
                    headPeak2 > 1e-6f || bodyPeak2 < 0.15f)
                {
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr,
                        "[Case 2Q-1b] FAIL: Starting drain leaked speakers or residual audio! cur=%llu->%llu hwNz=%llu bytes=%llu head=%.6f body=%.4f fin=%s\n",
                        static_cast<unsigned long long>(curBeforeDrain),
                        static_cast<unsigned long long>(curAfterDrain),
                        static_cast<unsigned long long>(hwNzDuringSt),
                        static_cast<unsigned long long>(pw2.dataBytes),
                        headPeak2, bodyPeak2, fin2.c_str());
                    return 29;
                }
            }

            // 2Q-1c: Session 3 with real audio active AT Frame 0 -> MUST NOT lose Frame 0 audio (`first_nonzero_frame == 0`)!
            {
                m2q.dynamicToneAmp.store(0.25f, std::memory_order_release);
                fs::path vid3 = outDir / L"case2q1_s3_frame0_real_audio.mp4";
                fs::path wav3 = outDir / L"case2q1_s3_frame0_real_audio.mp4.master.wav";
                fs::path js3  = outDir / L"case2q1_s3_frame0_real_audio.mp4.audio.json";
                std::string st3 = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid3.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"engine_capture_options\":{\"fixed_fps\":60},\"engine_ack_timeout_ms\":5000,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
                const uint64_t sid3 = extractSessionId(st3);
                std::string ack3 = CmdJson(hMod, "{\"op\":\"engine_ack\",\"session_id\":" + std::to_string(sid3) + ",\"applied\":true}");
                if (!Contains(ack3, "\"ok\":true")) {
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr, "[Case 2Q-1c] engine_ack failed: %s\n", ack3.c_str());
                    return 29;
                }
                for (uint32_t f = 0; f < 10; ++f) { fnTick(); d3d.PresentFrame(1015 + f); }
                std::string fin3 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                const std::string side3 = ReadTextFile(js3);
                ParsedWav pw3{};
                const bool parsed3 = ParseWavFile(wav3, pw3);
                const float f0Peak = parsed3 ? maxAbsInFrameRange(pw3, 0, 480) : 0.0f;
                if (!Contains(fin3, "\"state\":\"completed\"") ||
                    !Contains(fin3, "\"tier\":\"tier1_verified_deterministic\"") ||
                    !parsed3 || pw3.dataBytes != 10ull * 800ull * 8ull ||
                    f0Peak < 0.15f)
                {
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr, "[Case 2Q-1c] FAIL: Real Frame-0 audio lost! bytes=%llu f0Peak=%.4f fin=%s side=%s\n",
                                 static_cast<unsigned long long>(pw3.dataBytes), f0Peak, fin3.c_str(), side3.c_str());
                    return 29;
                }
            }

            // 2Q-2: Stale in-flight virtual GetBuffer..ReleaseBuffer from Session A landing AFTER Session B starts ->
            //       100% absorbed by session-ID isolation; Session B has 0 residual head audio and exact 0 tail shortfall!
            {
                HANDLE hHeldEntered  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                HANDLE hHeldContinue = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                m2q.releaseHoldEnteredEvt  = hHeldEntered;
                m2q.releaseHoldContinueEvt = hHeldContinue;
                m2q.dynamicToneAmp.store(0.30f, std::memory_order_release);

                fs::path vidA = outDir / L"case2q2_sA_inflight_overlap.mp4";
                std::string stA = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidA.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\","
                    "\"audio_step_progress_timeout_ms\":100}");
                if (!Contains(stA, "\"ok\":true")) {
                    CloseHandle(hHeldEntered); CloseHandle(hHeldContinue);
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr, "[Case 2Q-2] Session A start failed: %s\n", stA.c_str());
                    return 29;
                }
                for (uint32_t f = 0; f < 4; ++f) { fnTick(); d3d.PresentFrame(1030 + f); }
                // Hold the loud Session A worker AFTER GetBuffer() & PCM fill, BEFORE ReleaseBuffer()!
                m2q.armHoldOnceBeforeRelease.store(true, std::memory_order_release);
                fnTick();
                d3d.PresentFrame(1034);
                const DWORD wrHeld = WaitForSingleObject(hHeldEntered, 2000);
                // Stop Session A while its loud virtual packet is STILL in-flight!
                (void)CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":10000}");

                // Switch game audio to silence BEFORE starting Session B!
                m2q.dynamicToneAmp.store(0.0f, std::memory_order_release);
                fs::path vidB = outDir / L"case2q2_sB_isolated.mp4";
                fs::path wavB = outDir / L"case2q2_sB_isolated.mp4.master.wav";
                std::string stB = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidB.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
                // Release Session A's loud in-flight ReleaseBuffer AFTER Session B's Frame 0 has ALREADY entered
                // `DriveReservedCandidateStep` (`totalCandidateSteps == 1`, active step budget > 0!), proving pure
                // `inFlightSessionId != curSid` session-ID isolation (NOT merely `totalCandidateSteps == 0`) blocks it!
                if (!Contains(stB, "\"ok\":true")) {
                    SetEvent(hHeldContinue);
                    m2q.releaseHoldEnteredEvt = nullptr; m2q.releaseHoldContinueEvt = nullptr;
                    CloseHandle(hHeldEntered); CloseHandle(hHeldContinue);
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr, "[Case 2Q-2] Session B start failed: %s\n", stB.c_str());
                    return 29;
                }
                std::thread releaseDuringBStep0([hHeldContinue]() {
                    Sleep(15);
                    SetEvent(hHeldContinue);
                });
                for (uint32_t f = 0; f < 10; ++f) {
                    if (f == 5) {
                        m2q.dynamicToneAmp.store(0.20f, std::memory_order_release);
                    }
                    fnTick();
                    d3d.PresentFrame(1040 + f);
                }
                if (releaseDuringBStep0.joinable()) releaseDuringBStep0.join();
                std::string finB = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                m2q.releaseHoldEnteredEvt = nullptr; m2q.releaseHoldContinueEvt = nullptr;
                CloseHandle(hHeldEntered); CloseHandle(hHeldContinue);

                ParsedWav pwB{};
                const bool parsedB = ParseWavFile(wavB, pwB);
                const float headPeakB = parsedB ? maxAbsInFrameRange(pwB, 0, 3200) : 1.0f;
                const float bodyPeakB = parsedB ? maxAbsInFrameRange(pwB, 4800, 8000) : 0.0f;
                if (wrHeld != WAIT_OBJECT_0 ||
                    !Contains(finB, "\"state\":\"completed\"") ||
                    !Contains(finB, "\"tier\":\"tier1_verified_deterministic\"") ||
                    !parsedB || pwB.dataBytes != 10ull * 800ull * 8ull ||
                    headPeakB > 1e-6f || bodyPeakB < 0.12f)
                {
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr,
                        "[Case 2Q-2] FAIL: Stale Session-A in-flight packet leaked into active-budget Session B or skewed tail! wr=%lu bytes=%llu head=%.6f body=%.4f fin=%s\n",
                        wrHeld, static_cast<unsigned long long>(pwB.dataBytes), headPeakB, bodyPeakB, finB.c_str());
                    return 29;
                }
            }

            // 2Q-3 (Review P1 #2): During `Starting` with `audio_suppress_speakers=true`:
            //      (a) Existing stream `Stop()` -> non-zero pre-fill `GetBuffer`/`ReleaseBuffer` BEFORE `Start()` -> `Start()`,
            //      (b) Newly created replacement stream `Initialize` -> `GetService(IAudioRenderClient)` -> non-zero pre-fill
            //          `GetBuffer`/`ReleaseBuffer` BEFORE `Start()` -> `Start()`,
            //      BOTH MUST deliver 0 non-zero hardware frames to speakers, complete cleanly, and restore speakers after stop!
            {
                m2q.dynamicToneAmp.store(0.25f, std::memory_order_release);
                fs::path vid3 = outDir / L"case2q3_starting_prefill_suppress.mp4";
                std::string st3 = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid3.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"engine_capture_options\":{\"fixed_fps\":60},\"engine_ack_timeout_ms\":5000,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                    "\"audio_suppress_speakers\":true}");
                const uint64_t sid3 = extractSessionId(st3);
                if (!Contains(st3, "\"state\":\"starting\"") || sid3 == 0) {
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr, "[Case 2Q-3] Expected starting state! st=%s\n", st3.c_str());
                    return 29;
                }
                Sleep(15);
                const uint64_t existingNzBefore = m2q.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);

                // (a) Pause existing worker briefly, Stop() existing stream, manually pre-fill non-zero PCM BEFORE Start(), then Start()!
                m2q.suppressProduction.store(true, std::memory_order_release);
                Sleep(20);
                m2q.client->Stop();
                BYTE* prePtr = nullptr;
                const HRESULT hrPre1 = m2q.rc->GetBuffer(480, &prePtr);
                if (SUCCEEDED(hrPre1) && prePtr) {
                    auto* flt = reinterpret_cast<float*>(prePtr);
                    for (uint32_t i = 0; i < 480u * 2u; ++i) flt[i] = 0.65f;
                    m2q.rc->ReleaseBuffer(480, 0);
                }
                m2q.client->Start();
                m2q.suppressProduction.store(false, std::memory_order_release);

                // (b) Create a brand-new replacement stream during `Starting`, pre-fill non-zero PCM BEFORE Start(), then Start()!
                SynthMixerRunner m2qRepl;
                m2qRepl.cacheBufferSizeAtInit   = true;
                m2qRepl.requireDoubleBufferRoom = true;
                m2qRepl.Start(hMod, 48000, 2, 0x3u, 660.0, 0.30f, false, /*callStart=*/false);
                BYTE* replPrePtr = nullptr;
                const HRESULT hrPre2 = m2qRepl.rc->GetBuffer(480, &replPrePtr);
                if (SUCCEEDED(hrPre2) && replPrePtr) {
                    auto* flt = reinterpret_cast<float*>(replPrePtr);
                    for (uint32_t i = 0; i < 480u * 2u; ++i) flt[i] = 0.70f;
                    m2qRepl.rc->ReleaseBuffer(480, 0);
                }
                m2qRepl.StartAfterInit();
                Sleep(25);

                const uint64_t existingNzDuring = m2q.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire) - existingNzBefore;
                const uint64_t replNzDuring     = m2qRepl.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);

                std::string ack3 = CmdJson(hMod, "{\"op\":\"engine_ack\",\"session_id\":" + std::to_string(sid3) + ",\"applied\":true}");
                for (uint32_t f = 0; f < 8; ++f) { fnTick(); d3d.PresentFrame(1060 + f); }
                std::string fin3 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");

                // Verify live hardware speaker recovery on BOTH streams after stop!
                const uint64_t exNzPost0   = m2q.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);
                const uint64_t replNzPost0 = m2qRepl.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);
                Sleep(45);
                const uint64_t exNzPostDelta   = m2q.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire) - exNzPost0;
                const uint64_t replNzPostDelta = m2qRepl.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire) - replNzPost0;
                m2qRepl.Stop();

                if (FAILED(hrPre1) || FAILED(hrPre2) ||
                    existingNzDuring != 0 || replNzDuring != 0 ||
                    !Contains(ack3, "\"ok\":true") ||
                    !Contains(fin3, "\"state\":\"completed\"") ||
                    !Contains(fin3, "\"tier\":\"tier1_verified_deterministic\"") ||
                    exNzPostDelta == 0 || replNzPostDelta == 0)
                {
                    fnSetExtAck(0); m2q.Stop();
                    std::fprintf(stderr,
                        "[Case 2Q-3] FAIL: Starting pre-fill leaked to speakers or speakers failed to recover! hr=(0x%08X,0x%08X) leak=(%llu,%llu) post=(%llu,%llu) ack=%s fin=%s\n",
                        static_cast<unsigned>(hrPre1), static_cast<unsigned>(hrPre2),
                        static_cast<unsigned long long>(existingNzDuring),
                        static_cast<unsigned long long>(replNzDuring),
                        static_cast<unsigned long long>(exNzPostDelta),
                        static_cast<unsigned long long>(replNzPostDelta),
                        ack3.c_str(), fin3.c_str());
                    return 29;
                }
            }

            fnSetExtAck(0);
            m2q.Stop();
        }

        // Subcase 2R (UE 5.4 GT<->RHI Catch-Up Gate):
        //  (a) Independent GT thread + RHI Present thread with 5-45ms lag across 220 frames ->
        //      gt_rhi_sync_waits > 0, gt_rhi_sync_wait_timeouts == 0, tick_delta_mismatches == 0, 0 drops, Tier 1, 0 tail shortfall!
        //  (b) Cross-thread real Present-less Tick -> bounded timeout (< 400ms, no hang),
        //      gt_rhi_sync_wait_timeouts == 1, honest Tier 2 with stage=="mid_session" & tick_delta==2!
        //  (c) Concurrent `stop` while GT thread is blocked in `NotifyGameTick()` -> wakes GT in < 30ms with 0 timeouts!
        {
            auto extractU64Key = [](const std::string& json, const char* key) -> uint64_t {
                const std::string pat = std::string("\"") + key + "\":";
                const size_t pos = json.find(pat);
                if (pos == std::string::npos) return 0;
                return std::strtoull(json.c_str() + pos + pat.size(), nullptr, 10);
            };
            auto qpcUsNow = []() -> uint64_t {
                LARGE_INTEGER freq{}, cnt{};
                QueryPerformanceFrequency(&freq);
                QueryPerformanceCounter(&cnt);
                return static_cast<uint64_t>((cnt.QuadPart * 1000000LL) / (freq.QuadPart ? freq.QuadPart : 1LL));
            };

            struct ScopedGtBridgeReset {
                PFN_SetExtAck fn = nullptr;
                ~ScopedGtBridgeReset() { if (fn) fn(0); }
            } gtBrGuard{ fnSetGtBr };

            SynthMixerRunner m2r;
            m2r.cacheBufferSizeAtInit   = true;
            m2r.requireDoubleBufferRoom = true;
            m2r.Start(hMod, 48000, 2, 0x3u, 440.0, 0.15f);
            Sleep(25);
            fnSetLag(1);
            fnSetGtBr(1);

            // 2R-1 (a): 220-frame cross-thread RHI lag (5-45 ms delays) -> 0 coalescing, Tier 1, exact WAV parity!
            {
                constexpr uint32_t kTotalFrames = 220u;
                fs::path vid = outDir / L"case2r1_gt_rhi_lag_220f.mp4";
                fs::path wav = outDir / L"case2r1_gt_rhi_lag_220f.mp4.master.wav";
                fs::path js  = outDir / L"case2r1_gt_rhi_lag_220f.mp4.audio.json";
                std::string st = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"strict_no_drop\":true,"
                    "\"encoder\":\"software\",\"zero_copy\":false,\"source_color_space\":\"sdr\","
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
                if (!Contains(st, "\"state\":\"recording\"")) {
                    m2r.Stop();
                    std::fprintf(stderr, "[Case 2R-1] Start failed: %s\n", st.c_str());
                    return 29;
                }

                std::mutex qMu;
                std::condition_variable qCv;
                uint32_t gtQueued = 0;
                uint32_t rhiDone  = 0;

                std::thread gtThread([&]() {
                    for (uint32_t f = 0; f < kTotalFrames; ++f) {
                        fnTick();
                        {
                            std::lock_guard lk(qMu);
                            gtQueued = f + 1;
                        }
                        qCv.notify_all();
                        if (f == 0) {
                            // Anchor Frame 0 cleanly before exercising mid-session GT->RHI overlap!
                            std::unique_lock lk(qMu);
                            qCv.wait(lk, [&]() { return rhiDone >= 1u; });
                        }
                    }
                });

                for (uint32_t f = 0; f < kTotalFrames; ++f) {
                    {
                        std::unique_lock lk(qMu);
                        qCv.wait(lk, [&]() { return gtQueued > f; });
                    }
                    if (f >= 1u) {
                        if (f % 10u == 0u)      Sleep(45);
                        else if (f % 5u == 2u)  Sleep(15);
                        else if (f % 3u == 1u)  Sleep(5);
                    }
                    d3d.PresentFrame(1100 + f);
                    {
                        std::lock_guard lk(qMu);
                        rhiDone = f + 1;
                    }
                    qCv.notify_all();
                }
                gtThread.join();

                std::string fin = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":30000}");
                const std::string side = ReadTextFile(js);
                ParsedWav pw{};
                const uint64_t waitsStatus   = extractU64Key(fin, "gt_rhi_sync_waits");
                const uint64_t maxUsStatus   = extractU64Key(fin, "gt_rhi_sync_wait_max_us");
                const uint64_t toStatus      = extractU64Key(fin, "gt_rhi_sync_wait_timeouts");
                const uint64_t waitsSidecar  = extractU64Key(side, "gt_rhi_sync_waits");
                const uint64_t toSidecar     = extractU64Key(side, "gt_rhi_sync_wait_timeouts");

                if (!Contains(fin, "\"state\":\"completed\"") ||
                    !Contains(fin, "\"encoded_frames\":220") ||
                    !Contains(fin, "\"dropped_frames\":0") ||
                    !Contains(fin, "\"tier\":\"tier1_verified_deterministic\"") ||
                    !Contains(side, "\"tick_delta_mismatches\":0") ||
                    Contains(side, "first_tick_mismatch") ||
                    waitsStatus == 0 || waitsSidecar == 0 || waitsStatus != waitsSidecar ||
                    maxUsStatus < 4000ull ||
                    toStatus != 0 || toSidecar != 0 ||
                    !ParseWavFile(wav, pw) || pw.dataBytes != static_cast<uint64_t>(kTotalFrames) * 800ull * 8ull)
                {
                    m2r.Stop();
                    std::fprintf(stderr,
                        "[Case 2R-1] FAIL: cross-thread RHI lag gate failed! waits=(%llu,%llu) maxUs=%llu to=(%llu,%llu) bytes=%llu fin=%s side=%s\n",
                        static_cast<unsigned long long>(waitsStatus), static_cast<unsigned long long>(waitsSidecar),
                        static_cast<unsigned long long>(maxUsStatus),
                        static_cast<unsigned long long>(toStatus), static_cast<unsigned long long>(toSidecar),
                        static_cast<unsigned long long>(pw.dataBytes), fin.c_str(), side.c_str());
                    return 29;
                }
            }

            // 2R-2 (b): Cross-thread real Present-less Tick -> bounded timeout (< 400ms), timeouts==1, honest Tier 2 mid_session tick_delta==2!
            {
                fs::path vid = outDir / L"case2r2_presentless_tick_timeout.mp4";
                fs::path js  = outDir / L"case2r2_presentless_tick_timeout.mp4.audio.json";
                std::string st = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":600,"
                    "\"encoder\":\"software\",\"zero_copy\":false,\"source_color_space\":\"sdr\","
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
                if (!Contains(st, "\"state\":\"recording\"")) {
                    m2r.Stop();
                    std::fprintf(stderr, "[Case 2R-2] Start failed: %s\n", st.c_str());
                    return 29;
                }

                std::mutex qMu;
                std::condition_variable qCv;
                int stage = 0; // even: GT ticks, odd: RHI presents
                uint64_t presentlessWaitUs = 0;

                std::thread gtThread([&]() {
                    for (uint32_t f = 0; f < 8; ++f) {
                        {
                            std::unique_lock lk(qMu);
                            qCv.wait(lk, [&]() { return stage == static_cast<int>(f * 2); });
                        }
                        fnTick();
                        if (f == 4) {
                            // Genuine Present-less Tick: no Present issued for previous tick; next tick MUST hit bounded timeout (< 400ms)!
                            const uint64_t t0 = qpcUsNow();
                            fnTick();
                            presentlessWaitUs = qpcUsNow() - t0;
                        }
                        {
                            std::lock_guard lk(qMu);
                            stage = static_cast<int>(f * 2 + 1);
                        }
                        qCv.notify_all();
                    }
                });

                for (uint32_t f = 0; f < 8; ++f) {
                    {
                        std::unique_lock lk(qMu);
                        qCv.wait(lk, [&]() { return stage == static_cast<int>(f * 2 + 1); });
                    }
                    d3d.PresentFrame(1400 + f);
                    {
                        std::lock_guard lk(qMu);
                        stage = static_cast<int>(f * 2 + 2);
                    }
                    qCv.notify_all();
                }
                gtThread.join();

                std::string fin = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                const std::string side = ReadTextFile(js);
                const double waitMs = static_cast<double>(presentlessWaitUs) / 1000.0;
                const uint64_t toStatus  = extractU64Key(fin, "gt_rhi_sync_wait_timeouts");
                const uint64_t toSidecar = extractU64Key(side, "gt_rhi_sync_wait_timeouts");
                if (waitMs < 240.0 || waitMs >= 400.0 ||
                    !Contains(fin, "\"state\":\"completed\"") ||
                    !Contains(fin, "\"tier\":\"tier2_candidate_deterministic\"") ||
                    !Contains(fin, "\"tier_reason\":\"multi_tick_coalesced_per_frame\"") ||
                    toStatus != 1 || toSidecar != 1 ||
                    !Contains(side, "\"tick_delta_mismatches\":1") ||
                    !Contains(side, "\"first_tick_mismatch\":{") ||
                    !Contains(side, "\"frame_index\":4") ||
                    !Contains(side, "\"tick_delta\":2") ||
                    !Contains(side, "\"stage\":\"mid_session\""))
                {
                    m2r.Stop();
                    std::fprintf(stderr,
                        "[Case 2R-2] FAIL: real Present-less Tick detection/timeout wrong! waitMs=%.2f to=(%llu,%llu) fin=%s side=%s\n",
                        waitMs, static_cast<unsigned long long>(toStatus), static_cast<unsigned long long>(toSidecar),
                        fin.c_str(), side.c_str());
                    return 29;
                }
            }

            // 2R-3 (c): Concurrent `stop` wakes GT thread blocked in `NotifyGameTick()` in < 30 ms with 0 timeouts!
            {
                fs::path vid = outDir / L"case2r3_concurrent_stop_wake.mp4";
                std::string st = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":1500,"
                    "\"encoder\":\"software\",\"zero_copy\":false,\"source_color_space\":\"sdr\","
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
                if (!Contains(st, "\"state\":\"recording\"")) {
                    m2r.Stop();
                    std::fprintf(stderr, "[Case 2R-3] Start failed: %s\n", st.c_str());
                    return 29;
                }

                std::mutex qMu;
                std::condition_variable qCv;
                int stage = 0;
                std::atomic<bool> gtEnteredBlockedTick{ false };
                std::atomic<bool> gtExitedBlockedTick{ false };
                std::atomic<uint64_t> gtExitQpcUs{ 0 };

                std::thread gtThread([&]() {
                    for (int f = 0; f < 3; ++f) {
                        {
                            std::unique_lock lk(qMu);
                            qCv.wait(lk, [&]() { return stage == f * 2; });
                        }
                        fnTick();
                        {
                            std::lock_guard lk(qMu);
                            stage = f * 2 + 1;
                        }
                        qCv.notify_all();
                    }
                    {
                        std::unique_lock lk(qMu);
                        qCv.wait(lk, [&]() { return stage == 6; });
                    }
                    // Advance one unhandled tick, then enter blocked NotifyGameTick (350ms budget) with NO Present!
                    fnTick();
                    gtEnteredBlockedTick.store(true, std::memory_order_release);
                    fnTick();
                    gtExitQpcUs.store(qpcUsNow(), std::memory_order_release);
                    gtExitedBlockedTick.store(true, std::memory_order_release);
                });

                for (int f = 0; f < 3; ++f) {
                    {
                        std::unique_lock lk(qMu);
                        qCv.wait(lk, [&]() { return stage == f * 2 + 1; });
                    }
                    d3d.PresentFrame(1450 + f);
                    {
                        std::lock_guard lk(qMu);
                        stage = f * 2 + 2;
                    }
                    qCv.notify_all();
                }

                const uint64_t waitEnterStart = GetTickCount64();
                while (!gtEnteredBlockedTick.load(std::memory_order_acquire) && GetTickCount64() - waitEnterStart < 1000ull) {
                    Sleep(1);
                }
                Sleep(20); // Confirm GT is genuinely blocked inside NotifyGameTick (350ms budget)!
                const bool wasBlockedBeforeStop = !gtExitedBlockedTick.load(std::memory_order_acquire);
                const uint64_t stopStartUs = qpcUsNow();
                std::string fin = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":15000}");
                gtThread.join();

                const uint64_t exitUs = gtExitQpcUs.load(std::memory_order_acquire);
                const double wakeMs = (exitUs >= stopStartUs) ? (static_cast<double>(exitUs - stopStartUs) / 1000.0) : 0.0;
                const uint64_t toStatus = extractU64Key(fin, "gt_rhi_sync_wait_timeouts");
                if (!wasBlockedBeforeStop || wakeMs >= 30.0 || toStatus != 0 || !Contains(fin, "\"state\":\"completed\"")) {
                    m2r.Stop();
                    std::fprintf(stderr,
                        "[Case 2R-3] FAIL: concurrent stop did not wake blocked GT in <30ms! blocked=%d wakeMs=%.2f to=%llu fin=%s\n",
                        wasBlockedBeforeStop ? 1 : 0, wakeMs, static_cast<unsigned long long>(toStatus), fin.c_str());
                    return 29;
                }
            }

            m2r.Stop();
        }
        std::printf("[Case 2] PASSED.\n");
    }

    // --- Case 3: Multichannel 7.1 `raw_master` + Heterogeneous `48 kHz + 96 kHz` Native Split & Explicit Anti-Aliased Mix ---
    {
        std::printf("[Case 3] Testing 7.1 raw_master + heterogeneous 48kHz & 96kHz split tracks + anti-aliased explicit_mix...\n");
        SynthMixerRunner mix71;
        mix71.Start(hMod, 48000, 8, 0x63Fu, 330.0, 0.25f, true);
        Sleep(20);

        fs::path vid71 = outDir / L"case3_71_master.mp4";
        fs::path wav71 = outDir / L"case3_71_master.mp4.master.wav";
        std::string st71 = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid71.wstring()) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
        if (!Contains(st71, "\"ok\":true")) return 30;
        for (uint32_t f = 0; f < 15; ++f) { fnTick(); d3d.PresentFrame(600 + f); }
        std::string fin71 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
        ParsedWav pw71{};
        if (!Contains(fin71, "\"state\":\"completed\"") || !ParseWavFile(wav71, pw71) ||
            pw71.channels != 8 || pw71.channelMask != 0x63Fu || pw71.sampleRate != 48000)
        {
            std::fprintf(stderr, "[Case 3A] FAIL: 7.1 raw_master corrupted! ch=%u mask=0x%X rate=%u fin=%s\n",
                         pw71.channels, pw71.channelMask, pw71.sampleRate, fin71.c_str());
            mix71.Stop();
            return 31;
        }
        mix71.Stop();

        // Heterogeneous 48kHz (1000 Hz tone) + 96kHz (35000 Hz super-Nyquist tone -> MUST be attenuated when downsampled to 48kHz!)
        SynthMixerRunner m48, m96;
        m48.Start(hMod, 48000, 2, 0x3u, 1000.0, 0.0f); // Pure silence on 48k track so we isolate 96k->48k anti-aliasing attenuation!
        m96.Start(hMod, 96000, 2, 0x3u, 35000.0, 0.80f);
        Sleep(25);

        fs::path vidHet = outDir / L"case3_het_split.mp4";
        std::string stHet = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidHet.wstring()) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
            "\"audio_mix_policy\":\"explicit_mix\",\"audio_mix_sample_rate\":48000,\"audio_mix_channels\":2}");
        if (!Contains(stHet, "\"ok\":true")) { m48.Stop(); m96.Stop(); return 32; }
        for (uint32_t f = 0; f < 20; ++f) { fnTick(); d3d.PresentFrame(700 + f); }
        std::string finHet = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
        m48.Stop();
        m96.Stop();

        fs::path tr0 = outDir / L"case3_het_split.mp4.master.track0.wav";
        fs::path tr1 = outDir / L"case3_het_split.mp4.master.track1.wav";
        fs::path mixOut = outDir / L"case3_het_split.mp4.master.wav";
        ParsedWav pw0{}, pw1{}, pwMix{};
        if (!Contains(finHet, "\"state\":\"completed\"") || !Contains(finHet, "\"explicit_mix_generated\":true") ||
            !ParseWavFile(tr0, pw0) || !ParseWavFile(tr1, pw1) || !ParseWavFile(mixOut, pwMix))
        {
            std::fprintf(stderr, "[Case 3B] FAIL: heterogeneous multi-track / explicit_mix failed! fin=%s\n", finHet.c_str());
            return 33;
        }
        // Compute peak of 35 kHz tone after anti-aliased 96->48kHz FIR downsampling (skip edge transient 64 samples):
        double mixPeak = 0.0;
        const auto* mf = reinterpret_cast<const float*>(pwMix.pcm.data());
        const size_t mixFrames = pwMix.pcm.size() / 8u;
        for (size_t i = 64; i + 64 < mixFrames; ++i) {
            mixPeak = std::max(mixPeak, std::fabs(static_cast<double>(mf[i * 2])));
        }
        if (mixPeak > 0.01) { // > 38 dB attenuation from 0.80 amplitude!
            std::fprintf(stderr, "[Case 3B] FAIL: 35 kHz super-Nyquist tone aliased into 48kHz mix! peak=%.5f\n", mixPeak);
            return 34;
        }

        // Case 3D (Astra F-P1-04): Reject unsupported explicit_mix channel layouts (3, 5, 7, 9) and verify
        // isolated FL/FR preservation into 5.1 (6ch, mask 0x3F) with zero 0.5/0.5 fold collapse.
        for (int badCh : { 3, 5, 7, 9 }) {
            fs::path vidBad = outDir / (L"case3d_badch_" + std::to_wstring(badCh) + L".mp4");
            std::string rBad = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidBad.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\","
                "\"audio_mix_policy\":\"explicit_mix\",\"audio_mix_sample_rate\":48000,\"audio_mix_channels\":" +
                std::to_string(badCh) + "}");
            if (Contains(rBad, "\"ok\":true") || !Contains(rBad, "unsupported_audio_mix_channels")) {
                std::fprintf(stderr, "[Case 3D] FAIL: audio_mix_channels=%d was not rejected: %s\n", badCh, rBad.c_str());
                return 38;
            }
        }
        {
            SynthMixerRunner mFl, mFr;
            mFl.onlyChannel = 0; // FL only (positive tone)
            mFr.onlyChannel = 1; // FR only (opposite-polarity-friendly separate channel)
            mFl.Start(hMod, 48000, 2, 0x3u, 500.0, 0.4f);
            mFr.Start(hMod, 48000, 2, 0x3u, 500.0, -0.4f); // inverted vs FL; 0.5/0.5 fold would cancel!
            Sleep(25);
            fs::path vid51 = outDir / L"case3d_iso_51.mp4";
            fs::path mix51 = outDir / L"case3d_iso_51.mp4.master.wav";
            std::string st51 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid51.wstring()) +
                "\",\"fps\":23.977,\"pacing\":\"game_tick\",\"max_frames\":10,\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\","
                "\"audio_mix_policy\":\"explicit_mix\",\"audio_mix_sample_rate\":48000,\"audio_mix_channels\":6}");
            if (!Contains(st51, "\"ok\":true")) { mFl.Stop(); mFr.Stop(); return 38; }
            for (uint32_t f = 0; f < 10; ++f) { fnTick(); d3d.PresentFrame(740 + f); }
            std::string fin51 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            mFl.Stop();
            mFr.Stop();
            ParsedWav pw51{};
            if (!Contains(fin51, "\"state\":\"completed\"") || !Contains(fin51, "\"explicit_mix_generated\":true") ||
                !Contains(fin51, "\"target_video_fps_num\":24000") || !Contains(fin51, "\"target_video_fps_den\":1001") ||
                !Contains(fin51, "\"fps_num\":24000") || !Contains(fin51, "\"fps_den\":1001") ||
                !ParseWavFile(mix51, pw51) || pw51.channels != 6 || pw51.channelMask != 0x3Fu)
            {
                std::fprintf(stderr, "[Case 3D] FAIL: 5.1 mix or 23.977 rational FPS parity failed! ch=%u mask=0x%X fin=%s\n",
                             pw51.channels, pw51.channelMask, fin51.c_str());
                return 38;
            }
            const auto* s51 = reinterpret_cast<const float*>(pw51.pcm.data());
            const size_t n51 = pw51.pcm.size() / (6u * sizeof(float));
            double peakFl = 0.0, peakFr = 0.0, peakFc = 0.0;
            for (size_t i = 0; i < n51; ++i) {
                peakFl = std::max(peakFl, std::fabs(static_cast<double>(s51[i * 6 + 0])));
                peakFr = std::max(peakFr, std::fabs(static_cast<double>(s51[i * 6 + 1])));
                peakFc = std::max(peakFc, std::fabs(static_cast<double>(s51[i * 6 + 2])));
            }
            if (peakFl < 0.15 || peakFr < 0.15 || peakFc > 0.001) {
                std::fprintf(stderr, "[Case 3D] FAIL: FL/FR collapsed or leaked to FC! FL=%.4f FR=%.4f FC=%.4f\n", peakFl, peakFr, peakFc);
                return 38;
            }
            std::printf("[Case 3D] PASSED (rejected 3/5/7/9ch, inverted FL/FR preserved in 5.1 0x3F FL=%.3f FR=%.3f FC=%.4f, 23.977->24000/1001 parity).\n",
                        peakFl, peakFr, peakFc);
        }

        // Case 3E (Astra F-P2-14): WASAPI packet alignment across discontinuity, stall, regression, and recovery.
        {
            uecap::WasapiPacketAligner al(1000000ULL);
            uint64_t tot = 0;
            auto stepPkt = [&](uint64_t devPos, uint64_t relMs, bool discont, uint32_t wantKept, uint64_t wantTotAfter, const char* tag) -> bool {
                const uint64_t qpc100ns = (1000000ULL + relMs * 1000ULL) * 10ULL;
                const auto r = al.ProcessPacket(480u, devPos, qpc100ns, false, discont, 1000000ULL + (relMs + 10ULL) * 1000ULL, tot);
                if (r.targetFrame > tot) tot = r.targetFrame;
                tot += r.keptFrames;
                if (r.keptFrames != wantKept || tot != wantTotAfter) {
                    std::fprintf(stderr, "[Case 3E] FAIL %s: kept=%u (want %u) tot=%llu (want %llu) target=%llu overlap=%u\n",
                                 tag, r.keptFrames, wantKept, static_cast<unsigned long long>(tot),
                                 static_cast<unsigned long long>(wantTotAfter),
                                 static_cast<unsigned long long>(r.targetFrame), r.overlapFrames);
                    return false;
                }
                return true;
            };
            bool ok3e = true;
            ok3e &= stepPkt(0,    0,  false, 480u,  480u, "p1_init");
            ok3e &= stepPkt(480,  10, false, 480u,  960u, "p2_advances");
            ok3e &= stepPkt(480,  20, true,  480u, 1440u, "p3_discont");
            ok3e &= stepPkt(480,  30, false, 480u, 1920u, "p4_flat_after_discont");
            ok3e &= stepPkt(960,  40, false, 480u, 2400u, "p5_recover_advance");
            ok3e &= stepPkt(1440, 50, false, 480u, 2880u, "p6_steady_advance");
            ok3e &= stepPkt(1440, 60, false, 480u, 3360u, "p7_stall_again");
            ok3e &= stepPkt(100,  70, false, 480u, 3840u, "p8_regress");
            ok3e &= stepPkt(580,  80, false, 480u, 4320u, "p9_recover_post_regress");
            ok3e &= stepPkt(580, 180, false, 480u, 9120u, "p10_100ms_silence_gap_pad");
            if (!ok3e) return 39;
            std::printf("[Case 3E] PASSED (WASAPI aligner preserves PCM across discontinuity->flat->recover->stall->regress->gap).\n");
        }

        // Case 3C: P1 #7 — 4.0 Quad speaker-mask fold (BL ch2 -> L only, R stays ~0) + mid-session dynamic Start() offset + max_frames=15 duration!
        {
            SynthMixerRunner mQuad, mMid;
            mQuad.onlyChannel    = 2; // Back-Left (bit 0x10 in Quad mask 0x33 = FL|FR|BL|BR)
            mQuad.impulseSamples = { 0 };
            mQuad.Start(hMod, 48000, 4, 0x33u, 440.0, 0.0f, /*isExt=*/true, /*callStart=*/true);
            mMid.onlyChannel     = 1; // Right channel only so we distinguish mMid cleanly from mQuad BL->L!
            mMid.impulseSamples  = { 0 };
            mMid.Start(hMod, 48000, 2, 0x3u, 440.0, 0.0f, /*isExt=*/false, /*callStart=*/false);
            Sleep(25);

            fs::path vid3c = outDir / L"case3c_quad_mid_mix.mp4";
            fs::path mix3c = outDir / L"case3c_quad_mid_mix.mp4.master.wav";
            std::string st3c = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid3c.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"max_frames\":15,\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\","
                "\"audio_mix_policy\":\"explicit_mix\",\"audio_mix_sample_rate\":48000,\"audio_mix_channels\":2}");
            if (!Contains(st3c, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 3C] Start failed: %s\n", st3c.c_str());
                mQuad.Stop(); mMid.Stop();
                return 35;
            }
            mQuad.sessionOrigin.store(mQuad.sampleCursor.load(), std::memory_order_release);
            for (uint32_t f = 0; f < 22; ++f) {
                if (f == 5) {
                    mMid.sessionOrigin.store(mMid.sampleCursor.load(), std::memory_order_release);
                    mMid.StartAfterInit();
                }
                fnTick();
                d3d.PresentFrame(750 + f);
                Sleep(5);
            }
            std::string fin3c = CmdJson(hMod, "{\"op\":\"wait\",\"timeout_ms\":20000}");
            mQuad.Stop();
            mMid.Stop();

            ParsedWav pw3c{};
            if (!Contains(fin3c, "\"state\":\"completed\"") || !Contains(fin3c, "\"explicit_mix_generated\":true") ||
                !ParseWavFile(mix3c, pw3c) || pw3c.dataBytes != 15ull * 800ull * 8ull)
            {
                std::fprintf(stderr, "[Case 3C] FAIL: Quad + mid-session explicit_mix failed! bytes=%llu fin=%s\n",
                             static_cast<unsigned long long>(pw3c.dataBytes), fin3c.c_str());
                return 36;
            }
            const auto* f3c = reinterpret_cast<const float*>(pw3c.pcm.data());
            const size_t n3c = pw3c.pcm.size() / 8u;
            double headPeakL = 0.0, headPeakR = 0.0, midPeakR = 0.0;
            for (size_t i = 0; i < std::min<size_t>(960u, n3c); ++i) {
                headPeakL = std::max(headPeakL, std::fabs(static_cast<double>(f3c[i * 2])));
                headPeakR = std::max(headPeakR, std::fabs(static_cast<double>(f3c[i * 2 + 1])));
            }
            for (size_t i = 3600u; i < std::min<size_t>(5200u, n3c); ++i) {
                midPeakR = std::max(midPeakR, std::fabs(static_cast<double>(f3c[i * 2 + 1])));
            }
            if (headPeakL < 0.40 || headPeakR > 0.05 || midPeakR < 0.40) {
                std::fprintf(stderr, "[Case 3C] FAIL: Quad BL->L fold or mid-session offset wrong! headL=%.3f headR=%.3f midR=%.3f\n",
                             headPeakL, headPeakR, midPeakR);
                return 37;
            }
        }
        std::printf("[Case 3] PASSED (35kHz->48kHz anti-alias residual peak=%.6f).\n", mixPeak);
    }

    // --- Case 4: Pure-C POD 4-Group Provider ABI (Level-1 Tier-1 Proof + Stale Gen Rejection + Unload Quarantine) ---
    {
        std::printf("[Case 4] Testing Pure-C POD 4-Group Provider ABI, 3-stage readiness, explicit step-tag & quarantine...\n");
        TestCAbiProviderCtx pctx{};
        pctx.hMod     = hMod;
        pctx.fnOpen   = reinterpret_cast<TestCAbiProviderCtx::PFN_Open>(GetProcAddress(hMod, "uecap_audio_open_stream"));
        pctx.fnClose  = reinterpret_cast<TestCAbiProviderCtx::PFN_Close>(GetProcAddress(hMod, "uecap_audio_close_stream"));
        pctx.fnBind   = reinterpret_cast<TestCAbiProviderCtx::PFN_Bind>(GetProcAddress(hMod, "uecap_audio_bind_step_frame"));
        pctx.fnSubmit = reinterpret_cast<TestCAbiProviderCtx::PFN_Submit>(GetProcAddress(hMod, "uecap_audio_submit_pcm"));

        // Verify ABI version mismatch rejection
        uecap_audio_provider_desc_t badDesc{};
        badDesc.struct_size = sizeof(badDesc);
        badDesc.abi_version = 0x00020000u;
        uint64_t badId = 0;
        if (fnRegProv(&badDesc, &badId) != UECAP_AUDIO_ERR_ABI_MISMATCH) {
            std::fprintf(stderr, "[Case 4] FAIL: ABI version mismatch not rejected!\n");
            return 40;
        }

        uecap_audio_provider_desc_t desc{};
        desc.struct_size                       = sizeof(desc);
        desc.abi_version                       = UECAP_AUDIO_ABI_VERSION;
        desc.capability_flags                  = UECAP_AUDIO_CAP_DETERMINISTIC_STEP |
                                                 UECAP_AUDIO_CAP_EXPLICIT_STEP_TAG |
                                                 UECAP_AUDIO_CAP_SPEAKER_SUPPRESS;
        desc.priority                          = 100;
        desc.provider_name_utf8                = "test_wwise_sqex_provider";
        desc.user_ctx                          = &pctx;
        desc.callbacks.struct_size             = sizeof(desc.callbacks);
        desc.callbacks.on_session_prepare      = &TestProv_Prepare;
        desc.callbacks.on_query_step_readiness = &TestProv_Readiness;
        desc.callbacks.on_advance_step         = &TestProv_Advance;
        desc.callbacks.on_session_finalize     = &TestProv_Finalize;
        desc.callbacks.on_session_cancel       = &TestProv_Cancel;

        if (fnRegProv(&desc, &pctx.providerId) != UECAP_AUDIO_OK || pctx.providerId == 0) {
            std::fprintf(stderr, "[Case 4] FAIL: RegisterProvider failed!\n");
            return 41;
        }

        // Even with `pacing: "every_present"` (Level 1 without GT lag=0 proof) AND deliberately out-of-order async submit,
        // C-ABI explicit step-tag achieves Tier 1 with exact impulse positions!
        fnSetLag(0);
        fs::path vid4 = outDir / L"case4_cabi_provider.mp4";
        fs::path wav4 = outDir / L"case4_cabi_provider.mp4.master.wav";
        std::string st4 = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4.wstring()) +
            "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
        if (!Contains(st4, "\"ok\":true")) {
            std::fprintf(stderr, "[Case 4] Start with C-ABI provider failed: %s\n", st4.c_str());
            return 42;
        }
        for (uint32_t f = 0; f < 20; ++f) {
            d3d.PresentFrame(800 + f);
        }
        std::string fin4 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
        ParsedWav pw4{};
        const int64_t p4Head  = ParseWavFile(wav4, pw4) ? FindImpulseInWindow(pw4, 0, 800) : -1;
        const int64_t p4Mid1  = (p4Head >= 0) ? FindImpulseInWindow(pw4, 8000, 8100) : -1;
        const int64_t p4Mid2  = (p4Head >= 0) ? FindImpulseInWindow(pw4, 8390, 8500) : -1;
        const int64_t p4Tail  = (p4Head >= 0) ? FindImpulseInWindow(pw4, 15200, 16000) : -1;
        if (!Contains(fin4, "\"state\":\"completed\"") ||
            !Contains(fin4, "\"backend\":\"c_abi_provider\"") ||
            !Contains(fin4, "\"tier\":\"tier1_verified_deterministic\"") ||
            !Contains(fin4, "\"step_binding_mode\":\"c_abi_explicit_step_tag\"") ||
            !Contains(fin4, "\"film_sync_verified\":true") ||
            !pctx.staleRejectedOk.load() ||
            pctx.readinessCalls.load() < 21 ||
            pw4.dataBytes != 20ull * 800ull * 8ull ||
            p4Head < 0 || p4Mid1 < 0 || p4Mid2 < 0 || p4Tail < 0)
        {
            std::fprintf(stderr, "[Case 4] FAIL: C-ABI provider session failed! staleOk=%d readyCalls=%u bytes=%llu imp=(%lld,%lld,%lld,%lld) fin=%s\n",
                         pctx.staleRejectedOk.load() ? 1 : 0,
                         pctx.readinessCalls.load(), static_cast<unsigned long long>(pw4.dataBytes),
                         static_cast<long long>(p4Head), static_cast<long long>(p4Mid1),
                         static_cast<long long>(p4Mid2), static_cast<long long>(p4Tail),
                         fin4.c_str());
            return 43;
        }

        // Case 4G (Astra F-P2-15): Provider speaker_suppressed=0 & UECAP_AUDIO_PKT_FLAG_DISCONTINUITY
        // must surface in evidence (requested=true, active=false, discontinuity_count>=1) and disqualify Tier 1.
        {
            pctx.reportSpeakerSuppressed.store(false, std::memory_order_release);
            pctx.emitDiscontinuityOnStep1.store(true, std::memory_order_release);
            fs::path vid4g = outDir / L"case4g_discont_nosup.mp4";
            std::string st4g = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4g.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\","
                "\"audio_suppress_speakers\":true}");
            std::string fin4g;
            if (Contains(st4g, "\"ok\":true")) {
                for (uint32_t f = 0; f < 4; ++f) d3d.PresentFrame(815 + f);
                fin4g = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            }
            pctx.reportSpeakerSuppressed.store(true, std::memory_order_release);
            pctx.emitDiscontinuityOnStep1.store(false, std::memory_order_release);
            if (!Contains(st4g, "\"ok\":true") ||
                !Contains(fin4g, "\"speaker_suppression_requested\":true") ||
                !Contains(fin4g, "\"speaker_suppression_active\":false") ||
                !Contains(fin4g, "\"discontinuity_count\":1") ||
                !Contains(fin4g, "\"step_index\":1,\"sample_frame\":800") ||
                !Contains(fin4g, "\"first_discontinuity_step\":1,\"first_discontinuity_sample\":800") ||
                !Contains(fin4g, "provider_packet_discontinuity") ||
                Contains(fin4g, "\"tier\":\"tier1_verified_deterministic\""))
            {
                std::fprintf(stderr, "[Case 4G] FAIL: discontinuity/speaker_suppressed evidence mismatch! fin=%s\n", fin4g.c_str());
                return 43;
            }
            std::printf("[Case 4G] PASSED (speaker_suppression_active=false, discontinuity_count=1, OOO step1 sample_frame=800, Tier 1 disqualified).\n");
        }
        // Case 4G-zero (F-P2-15 R3): Out-of-order zero-frame DISCONTINUITY marker on step 1 arriving BEFORE step 0's 800 frames
        // MUST report reordered sample_frame=800 (NOT receive-time 0)!
        {
            pctx.emitZeroFrameDiscontinuityOnStep1.store(true, std::memory_order_release);
            fs::path vid4gz = outDir / L"case4g_zero_discont_ooo.mp4";
            std::string st4gz = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4gz.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
            std::string fin4gz;
            if (Contains(st4gz, "\"ok\":true")) {
                for (uint32_t f = 0; f < 4; ++f) d3d.PresentFrame(821 + f);
                fin4gz = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            }
            pctx.emitZeroFrameDiscontinuityOnStep1.store(false, std::memory_order_release);
            if (!Contains(st4gz, "\"ok\":true") ||
                !Contains(fin4gz, "\"discontinuity_count\":1") ||
                !Contains(fin4gz, "\"step_index\":1,\"sample_frame\":800") ||
                !Contains(fin4gz, "\"first_discontinuity_step\":1,\"first_discontinuity_sample\":800"))
            {
                std::fprintf(stderr, "[Case 4G-zero] FAIL: OOO zero-frame discontinuity did not anchor at sample_frame=800! fin=%s\n", fin4gz.c_str());
                return 43;
            }
            std::printf("[Case 4G-zero] PASSED (OOO zero-frame discontinuity on step1 anchored at sample_frame=800).\n");
        }

        // Case 4F (R2 P1 #2): CloseProviderStream rejects subsequent submit on closed gen-1 handle AND prunes closed 0-frame track from `.audio.json`!
        pctx.testCloseMidSession.store(true, std::memory_order_release);
        pctx.closedStreamRejectedOk.store(false, std::memory_order_release);
        {
            fs::path vid4f = outDir / L"case4f_close_stream.mp4";
            fs::path wav4f = outDir / L"case4f_close_stream.mp4.master.wav";
            fs::path js4f  = outDir / L"case4f_close_stream.mp4.audio.json";
            std::string st4f = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4f.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
            std::string fin4f;
            if (Contains(st4f, "\"ok\":true")) {
                for (uint32_t f = 0; f < 5; ++f) d3d.PresentFrame(820 + f);
                fin4f = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            }
            ParsedWav pw4f{};
            const std::string sidecar4f = fs::exists(js4f) ? ReadTextFile(js4f) : std::string();
            if (!pctx.closedStreamRejectedOk.load(std::memory_order_acquire) ||
                !Contains(fin4f, "\"state\":\"completed\"") ||
                !ParseWavFile(wav4f, pw4f) || pw4f.dataBytes != 5ull * 800ull * 8ull ||
                sidecar4f.empty() || Contains(sidecar4f, "\"frames_written\":0") || Contains(sidecar4f, ".track0.wav"))
            {
                std::fprintf(stderr, "[Case 4F] FAIL: closed-stream reject or 0-frame sidecar prune failed! rej=%d bytes=%llu fin=%s sidecar=%s\n",
                             pctx.closedStreamRejectedOk.load() ? 1 : 0,
                             static_cast<unsigned long long>(pw4f.dataBytes), fin4f.c_str(), sidecar4f.c_str());
                return 43;
            }
        }
        pctx.testCloseMidSession.store(false, std::memory_order_release);

        // Case 4G (R2 P1 #1): Multi-stream per-track Tier-1 proof — untagged (UINT64_MAX) companion track MUST disqualify Tier 1!
        pctx.openUntaggedCompanion.store(true, std::memory_order_release);
        {
            fs::path vid4g1 = outDir / L"case4g_untagged_companion_t1.mp4";
            std::string st4g1 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4g1.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
            if (!Contains(st4g1, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 4G-1] Start failed: %s\n", st4g1.c_str());
                return 43;
            }
            for (uint32_t f = 0; f < 5; ++f) d3d.PresentFrame(825 + f);
            const auto tierEvidence = vid4g1.wstring() + L".audio.json";
            HANDLE tierLock = CreateFileW(tierEvidence.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (tierLock == INVALID_HANDLE_VALUE) return 43;
            std::string fin4g1 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            CloseHandle(tierLock);
            if (!Contains(fin4g1, "; sidecar_write_failed: MoveFileExW") || !Contains(fin4g1, "\"state\":\"failed\"") || !Contains(fin4g1, "audio_tier_requirement_not_met")) {
                std::fprintf(stderr, "[Case 4G-1] FAIL: untagged companion track was falsely allowed at Tier 1! fin=%s\n", fin4g1.c_str());
                return 43;
            }

            std::printf("[P2-B] tier failure + locked sidecar PASS\n");
            // Under audio_max_tier=tier2, the same multi-stream session honestly completes at Tier 2 with both track WAVs on disk!
            fs::path vid4g2 = outDir / L"case4g_untagged_companion_t2.mp4";
            std::string st4g2 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4g2.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
            if (!Contains(st4g2, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 4G-2] Start failed: %s\n", st4g2.c_str());
                return 43;
            }
            for (uint32_t f = 0; f < 5; ++f) d3d.PresentFrame(828 + f);
            std::string fin4g2 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            if (!Contains(fin4g2, "\"state\":\"completed\"") ||
                !Contains(fin4g2, "\"tier\":\"tier2_candidate_deterministic\"") ||
                !fs::exists(outDir / L"case4g_untagged_companion_t2.mp4.master.track0.wav") ||
                !fs::exists(outDir / L"case4g_untagged_companion_t2.mp4.master.track1.wav"))
            {
                std::fprintf(stderr, "[Case 4G-2] FAIL: untagged companion Tier 2 fallback failed! fin=%s\n", fin4g2.c_str());
                return 43;
            }
        }
        pctx.openUntaggedCompanion.store(false, std::memory_order_release);

        // Case 4H (R3 P1 #1): Per-step rational sample budget verification (960/960/480 & 480/960/960 totaling exact 2400f)!
        {
            for (int mode = 1; mode <= 2; ++mode) {
                pctx.stepBudgetSkewMode.store(mode, std::memory_order_release);
                fs::path vid4h = outDir / (mode == 1 ? L"case4h_skew960_t1.mp4" : L"case4h_skew480_t1.mp4");
                std::string st4h = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4h.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
                if (!Contains(st4h, "\"ok\":true")) {
                    std::fprintf(stderr, "[Case 4H-%d] Start failed: %s\n", mode, st4h.c_str());
                    return 43;
                }
                for (uint32_t f = 0; f < 3; ++f) d3d.PresentFrame(831 + static_cast<uint32_t>(mode) * 10 + f);
                std::string fin4h = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                if (!Contains(fin4h, "\"state\":\"failed\"") ||
                    !Contains(fin4h, "audio_tier_requirement_not_met") ||
                    !Contains(fin4h, "provider_step_sample_budget_mismatch") ||
                    !Contains(fin4h, "\"film_sync_verified\":false"))
                {
                    std::fprintf(stderr, "[Case 4H-%d] FAIL: uneven per-step sample counts falsely passed Tier 1! fin=%s\n",
                                 mode, fin4h.c_str());
                    return 43;
                }
            }
            // Mode 1 (960/960/480) under tier2 must degrade cleanly without Stage 2c false timeout!
            pctx.stepBudgetSkewMode.store(1, std::memory_order_release);
            fs::path vid4h2 = outDir / L"case4h_skew960_t2.mp4";
            fs::path wav4h2 = outDir / L"case4h_skew960_t2.mp4.master.wav";
            std::string st4h2 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4h2.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
            if (!Contains(st4h2, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 4H-T2] Start failed: %s\n", st4h2.c_str());
                return 43;
            }
            for (uint32_t f = 0; f < 3; ++f) d3d.PresentFrame(865 + f);
            std::string fin4h2 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            ParsedWav pw4h2{};
            if (!Contains(fin4h2, "\"state\":\"completed\"") ||
                !Contains(fin4h2, "\"tier\":\"tier2_candidate_deterministic\"") ||
                !Contains(fin4h2, "\"film_sync_verified\":false") ||
                !ParseWavFile(wav4h2, pw4h2) || pw4h2.dataBytes != 2400ull * 8ull)
            {
                std::fprintf(stderr, "[Case 4H-T2] FAIL: skewed chunk Tier 2 degradation failed! bytes=%llu fin=%s\n",
                             static_cast<unsigned long long>(pw4h2.dataBytes), fin4h2.c_str());
                return 43;
            }
            pctx.stepBudgetSkewMode.store(0, std::memory_order_release);
        }

        // Case 4I (R3 P1 #2): Tagged primary + late-arriving UINT64_MAX companion (120ms > 60ms timeout, lookahead=1) succeeds at Tier 2!
        pctx.lateUntaggedCompanion.store(true, std::memory_order_release);
        {
            fs::path vid4i = outDir / L"case4i_late_untagged_t2.mp4";
            std::string st4i = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4i.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\","
                "\"audio_step_progress_timeout_ms\":60}");
            if (!Contains(st4i, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 4I] Start failed: %s\n", st4i.c_str());
                return 43;
            }
            for (uint32_t f = 0; f < 5; ++f) d3d.PresentFrame(870 + f);
            std::string fin4i = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            ParsedWav pw4i0{}, pw4i1{};
            if (!Contains(fin4i, "\"state\":\"completed\"") ||
                !Contains(fin4i, "\"tier\":\"tier2_candidate_deterministic\"") ||
                !ParseWavFile(outDir / L"case4i_late_untagged_t2.mp4.master.track0.wav", pw4i0) ||
                !ParseWavFile(outDir / L"case4i_late_untagged_t2.mp4.master.track1.wav", pw4i1) ||
                pw4i0.dataBytes != 4000ull * 8ull || pw4i1.dataBytes != 4000ull * 8ull)
            {
                std::fprintf(stderr, "[Case 4I] FAIL: late-arriving UINT64_MAX companion stalled Stage 2c! b0=%llu b1=%llu fin=%s\n",
                             static_cast<unsigned long long>(pw4i0.dataBytes),
                             static_cast<unsigned long long>(pw4i1.dataBytes), fin4i.c_str());
                return 43;
            }
        }
        pctx.lateUntaggedCompanion.store(false, std::memory_order_release);

        // Case 4J (R3 P1 #3): Provider BUSY_RETRY spanning 2.2s (> old 2.0s AwaitFrameCommitted & > 1.5s game_tick stall)
        // within `audio_step_progress_timeout_ms: 5000` completes strict recording with 0 dropped frames!
        pctx.slowReadiness2200Ms.store(true, std::memory_order_release);
        fnSetLag(1);
        {
            fs::path vid4j = outDir / L"case4j_slow_readiness_5s.mp4";
            fs::path wav4j = outDir / L"case4j_slow_readiness_5s.mp4.master.wav";
            std::string st4j = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4j.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"strict_no_drop\":true,"
                "\"encoder\":\"auto\",\"zero_copy\":true,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_step_progress_timeout_ms\":5000}");
            if (!Contains(st4j, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 4J] Start failed: %s\n", st4j.c_str());
                return 43;
            }
            for (uint32_t f = 0; f < 5; ++f) {
                fnTick();
                d3d.PresentFrame(880 + f);
            }
            std::string fin4j = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            ParsedWav pw4j{};
            if (!Contains(fin4j, "\"state\":\"completed\"") ||
                !Contains(fin4j, "\"tier\":\"tier1_verified_deterministic\"") ||
                !Contains(fin4j, "\"encoded_frames\":5") ||
                !Contains(fin4j, "\"dropped_frames\":0") ||
                !ParseWavFile(wav4j, pw4j) || pw4j.dataBytes != 5ull * 800ull * 8ull)
            {
                std::fprintf(stderr, "[Case 4J] FAIL: 2.2s BUSY_RETRY inside 5s timeout dropped frames or aborted! bytes=%llu fin=%s\n",
                             static_cast<unsigned long long>(pw4j.dataBytes), fin4j.c_str());
                return 43;
            }
        }
        pctx.slowReadiness2200Ms.store(false, std::memory_order_release);
        fnSetLag(0);

        // Case 4K (R4 P1): Normal stop during pre-skip (skip_initial_frames=1) BUSY_RETRY MUST interrupt & drain
        // the in-flight step BEFORE on_session_finalize (totalSteps=0, zero post-finalize on_advance_step),
        // AND must not poison game_tick stall detection or subsequent same-process Tier-1 recording!
        {
            pctx.preSkipEnteredBusyEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            struct ScopedPreSkipCleanup {
                TestCAbiProviderCtx* ctx = nullptr;
                PFN_SetLag           setLag = nullptr;
                ~ScopedPreSkipCleanup() {
                    if (ctx) {
                        ctx->preSkipStopTest.store(false, std::memory_order_release);
                        if (ctx->preSkipEnteredBusyEvt) {
                            CloseHandle(ctx->preSkipEnteredBusyEvt);
                            ctx->preSkipEnteredBusyEvt = nullptr;
                        }
                    }
                    if (setLag) setLag(0);
                }
            } preSkipCleanup{ &pctx, fnSetLag };

            pctx.preSkipStopTest.store(true, std::memory_order_release);
            fnSetLag(1);

            // Stage 1: Start Session A with skip_initial_frames=1 and stop while pre-skip step 0 is in 4s BUSY_RETRY.
            fs::path vid4k1 = outDir / L"case4k_preskip_stop.mp4";
            std::string st4k1 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4k1.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"skip_initial_frames\":1,"
                "\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_step_progress_timeout_ms\":5000}");
            if (!Contains(st4k1, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 4K-1] Start failed: %s\n", st4k1.c_str());
                return 43;
            }
            std::thread preSkipPresentThread([&]() {
                fnTick();
                d3d.PresentFrame(890);
            });
            const DWORD wrBusy = WaitForSingleObject(pctx.preSkipEnteredBusyEvt, 2000);
            const uint64_t tStop0 = GetTickCount64();
            std::string fin4k1 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":10000}");
            preSkipPresentThread.join();
            const uint64_t stopElapsedMs = GetTickCount64() - tStop0;
            if (wrBusy != WAIT_OBJECT_0 ||
                stopElapsedMs >= 1500ull ||
                !pctx.finalizeCalledFlag.load(std::memory_order_acquire) ||
                pctx.lastFinalizedStepsArg.load(std::memory_order_acquire) != 0ull ||
                pctx.advanceAfterFinalizeCount.load(std::memory_order_acquire) != 0u)
            {
                std::fprintf(stderr,
                    "[Case 4K-1] FAIL: pre-skip stop did not interrupt/drain cleanly! wr=%lu elapsed=%llums finCalled=%d finSteps=%llu advAfterFin=%u fin=%s\n",
                    wrBusy,
                    static_cast<unsigned long long>(stopElapsedMs),
                    pctx.finalizeCalledFlag.load() ? 1 : 0,
                    static_cast<unsigned long long>(pctx.lastFinalizedStepsArg.load()),
                    pctx.advanceAfterFinalizeCount.load(),
                    fin4k1.c_str());
                return 43;
            }

            // Stage 2: Next same-process session B1 with 400ms game_tick_timeout_ms & 5000ms audio step timeout
            // must detect real tick stall within <1800ms (proving HasInFlightStepWait is NOT stuck true / underflowed)!
            pctx.preSkipStopTest.store(false, std::memory_order_release);
            fnTick();
            fs::path vid4k2 = outDir / L"case4k_next_stall_check.mp4";
            std::string st4k2 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4k2.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"allow_present_fallback\":false,"
                "\"game_tick_timeout_ms\":400,\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_step_progress_timeout_ms\":5000}");
            if (!Contains(st4k2, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 4K-2] Start failed: %s\n", st4k2.c_str());
                return 43;
            }
            const uint64_t tStall0 = GetTickCount64();
            std::string stPoll;
            bool stalledFast = false;
            while (GetTickCount64() - tStall0 < 1800ull) {
                Sleep(25);
                stPoll = CmdJson(hMod, "{\"op\":\"status\"}");
                if (Contains(stPoll, "\"state\":\"failed\"")) {
                    stalledFast = Contains(stPoll, "game_tick_stalled_no_ticks");
                    break;
                }
            }
            std::string fin4k2 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":5000}");
            if (!stalledFast || !Contains(fin4k2, "game_tick_stalled_no_ticks")) {
                std::fprintf(stderr,
                    "[Case 4K-2] FAIL: next session game_tick stall detection poisoned or too slow! elapsed=%llums poll=%s fin=%s\n",
                    static_cast<unsigned long long>(GetTickCount64() - tStall0), stPoll.c_str(), fin4k2.c_str());
                return 43;
            }

            // Stage 3: Same-process clean 5-frame Tier-1 game_tick recording immediately afterwards!
            fs::path vid4k3 = outDir / L"case4k_next_clean_t1.mp4";
            fs::path wav4k3 = outDir / L"case4k_next_clean_t1.mp4.master.wav";
            std::string st4k3 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4k3.wstring()) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"strict_no_drop\":true,"
                "\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
                "\"audio_step_progress_timeout_ms\":5000}");
            if (!Contains(st4k3, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 4K-3] Start failed: %s\n", st4k3.c_str());
                return 43;
            }
            for (uint32_t f = 0; f < 5; ++f) {
                fnTick();
                d3d.PresentFrame(892 + f);
            }
            std::string fin4k3 = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
            ParsedWav pw4k3{};
            if (!Contains(fin4k3, "\"state\":\"completed\"") ||
                !Contains(fin4k3, "\"tier\":\"tier1_verified_deterministic\"") ||
                !Contains(fin4k3, "\"encoded_frames\":5") ||
                !Contains(fin4k3, "\"dropped_frames\":0") ||
                !ParseWavFile(wav4k3, pw4k3) || pw4k3.dataBytes != 5ull * 800ull * 8ull)
            {
                std::fprintf(stderr, "[Case 4K-3] FAIL: same-process clean Tier-1 retry failed! bytes=%llu fin=%s\n",
                             static_cast<unsigned long long>(pw4k3.dataBytes), fin4k3.c_str());
                return 43;
            }
        }

        // Case 4B (P1 #1): Missing bind_step_frame MUST be refused by Tier 1!
        pctx.skipBind.store(true, std::memory_order_release);
        {
            fs::path vid4b = outDir / L"case4b_nobind.mp4";
            std::string st4b = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4b.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
            if (Contains(st4b, "\"ok\":true")) {
                for (uint32_t f = 0; f < 5; ++f) d3d.PresentFrame(830 + f);
                std::string fin4b = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                if (!Contains(fin4b, "\"state\":\"failed\"") || !Contains(fin4b, "audio_tier_requirement_not_met")) {
                    std::fprintf(stderr, "[Case 4B] FAIL: missing bind_step_frame not rejected by tier1! fin=%s\n", fin4b.c_str());
                    return 43;
                }
            }
        }
        pctx.skipBind.store(false, std::memory_order_release);

        // Case 4C (P1 #1): Wrong source_frame_seq in bind_step_frame MUST be refused by Tier 1!
        pctx.wrongBindSeq.store(true, std::memory_order_release);
        {
            fs::path vid4c = outDir / L"case4c_wrongseq.mp4";
            std::string st4c = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4c.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
            if (Contains(st4c, "\"ok\":true")) {
                for (uint32_t f = 0; f < 5; ++f) d3d.PresentFrame(840 + f);
                std::string fin4c = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                if (!Contains(fin4c, "\"state\":\"failed\"") || !Contains(fin4c, "audio_tier_requirement_not_met")) {
                    std::fprintf(stderr, "[Case 4C] FAIL: wrong bind source_seq not rejected by tier1! fin=%s\n", fin4c.c_str());
                    return 43;
                }
            }
        }
        pctx.wrongBindSeq.store(false, std::memory_order_release);

        // Case 4D (P1 #3(b)): Non-OK return from on_session_finalize MUST fail the session!
        pctx.failFinalize.store(true, std::memory_order_release);
        {
            fs::path vid4d = outDir / L"case4d_fail_fin.mp4";
            std::string st4d = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4d.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
            if (Contains(st4d, "\"ok\":true")) {
                for (uint32_t f = 0; f < 5; ++f) d3d.PresentFrame(850 + f);
                std::string fin4d = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                if (!Contains(fin4d, "\"state\":\"failed\"")) {
                    std::fprintf(stderr, "[Case 4D] FAIL: provider finalize error did not fail session! fin=%s\n", fin4d.c_str());
                    return 43;
                }
            }
        }
        pctx.failFinalize.store(false, std::memory_order_release);

        // Case 4E (P1 #6): Provider UPSTREAM_MUTED packet flag triggers silent_due_to_session_mute!
        pctx.emitMutedFlag.store(true, std::memory_order_release);
        {
            fs::path vid4e = outDir / L"case4e_prov_muted.mp4";
            std::string st4e = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid4e.wstring()) +
                "\",\"fps\":60,\"pacing\":\"every_present\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\",\"allow_session_mute\":false}");
            if (Contains(st4e, "\"ok\":true")) {
                for (uint32_t f = 0; f < 5; ++f) d3d.PresentFrame(860 + f);
                std::string fin4e = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":20000}");
                if (!Contains(fin4e, "\"state\":\"failed\"") || !Contains(fin4e, "\"silent_due_to_session_mute\":true")) {
                    std::fprintf(stderr, "[Case 4E] FAIL: provider UPSTREAM_MUTED not detected! fin=%s\n", fin4e.c_str());
                    return 43;
                }
            }
        }
        pctx.emitMutedFlag.store(false, std::memory_order_release);
        pctx.WaitAsyncSubmits();

        if (fnUnregProv(pctx.providerId, 1000) != UECAP_AUDIO_OK) {
            std::fprintf(stderr, "[Case 4] FAIL: Clean UnregisterProvider failed!\n");
            return 44;
        }

        // Quarantine test: wedged provider callback on UnregisterProvider times out safely and increments quarantined count!
        pctx.wedgeInPrepare.store(true, std::memory_order_release);
        pctx.wedgedEnteredEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        pctx.wedgedReleaseEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        uint64_t wedgedId = 0;
        fnRegProv(&desc, &wedgedId);
        std::thread startThread([&]() {
            (void)CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath((outDir / L"case4_wedged.mp4").wstring()) +
                                "\",\"capture_audio\":true,\"audio_mode\":\"deterministic\"}");
        });
        WaitForSingleObject(pctx.wedgedEnteredEvt, 3000);
        const int32_t unregRc = fnUnregProv(wedgedId, 50);
        const uint32_t quarCount = fnQuarCnt();
        SetEvent(pctx.wedgedReleaseEvt);
        startThread.join();
        CloseHandle(pctx.wedgedEnteredEvt);
        CloseHandle(pctx.wedgedReleaseEvt);
        if (unregRc != UECAP_AUDIO_ERR_TIMEOUT || quarCount < 1) {
            std::fprintf(stderr, "[Case 4] FAIL: Wedged provider quarantine failed! rc=%d quar=%u\n", unregRc, quarCount);
            return 45;
        }
        std::printf("[Case 4] PASSED.\n");
    }

    // --- Case 5A (R2 P1 #6): Positive end-to-end Native Tier-3 QPC-Aligned Audio Mux + Video PTS/Duration Exact Parity ---
    {
        std::printf("[Case 5A] Testing native Tier-3 QPC-aligned realtime loopback mux & ffprobe video/audio verification...\n");
        HMODULE hWinmm = LoadLibraryW(L"winmm.dll");
        using PFN_WaveOutGetNumDevs = UINT(WINAPI*)(void);
        using PFN_PlaySoundW        = BOOL(WINAPI*)(LPCWSTR, HMODULE, DWORD);
        auto fnNumDevs = hWinmm ? reinterpret_cast<PFN_WaveOutGetNumDevs>(GetProcAddress(hWinmm, "waveOutGetNumDevs")) : nullptr;
        auto fnPlaySnd = hWinmm ? reinterpret_cast<PFN_PlaySoundW>(GetProcAddress(hWinmm, "PlaySoundW")) : nullptr;
        if (!fnNumDevs || !fnPlaySnd || fnNumDevs() == 0) {
            std::printf("[Case 5A] SKIPPED (no audio output endpoint detected on host).\n");
            if (hWinmm) FreeLibrary(hWinmm);
        } else {
            struct PlayStopGuard {
                PFN_PlaySoundW fn = nullptr;
                HMODULE        hm = nullptr;
                ~PlayStopGuard() {
                    if (fn) fn(nullptr, nullptr, 0);
                    if (hm) FreeLibrary(hm);
                }
            } playGuard{ fnPlaySnd, hWinmm };

            std::vector<uint8_t> memWav = BuildLowLevelTestWav16Stereo(48000u, 48000u);
            constexpr DWORD kSndMemory = 0x0004u;
            constexpr DWORD kSndAsync  = 0x0001u;
            constexpr DWORD kSndLoop   = 0x0008u;
            fnPlaySnd(reinterpret_cast<LPCWSTR>(memWav.data()), nullptr, kSndMemory | kSndAsync | kSndLoop);
            Sleep(80); // Ensure process audio stream is active before start so head gap <= 500ms!

            fs::path vid5a     = outDir / L"case5a_native_qpc_mux.mp4";
            fs::path procWav5a = outDir / L"case5a_native_qpc_mux.mp4.proc_audio.wav";
            fs::path js5a      = outDir / L"case5a_native_qpc_mux.mp4.audio.json";
            std::string st5a = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid5a.wstring()) +
                "\",\"fps\":60,\"pacing\":\"realtime\",\"encoder\":\"software\",\"zero_copy\":false,"
                "\"capture_audio\":true,\"audio_mode\":\"realtime\",\"audio_delivery\":\"mux\","
                "\"audio_codec\":\"aac\",\"allow_unverified_audio_mux\":true}");
            if (!Contains(st5a, "\"ok\":true")) {
                std::fprintf(stderr, "[Case 5A] FAIL: Tier-3 QPC mux start failed: %s\n", st5a.c_str());
                return 48;
            }
            for (uint32_t f = 0; f < 24; ++f) {
                d3d.PresentFrame(900 + f);
                Sleep(18);
            }
            std::string fin5a = CmdJson(hMod, "{\"op\":\"stop\",\"timeout_ms\":30000}");
            fnPlaySnd(nullptr, nullptr, 0);
            playGuard.fn = nullptr;

            if (!Contains(fin5a, "\"state\":\"completed\"") ||
                !Contains(fin5a, "\"tier\":\"tier3_wallclock_reference\"") ||
                !Contains(fin5a, "\"audio_muxed\":true") ||
                !Contains(fin5a, "\"deliverable_ready\":true") ||
                !fs::exists(vid5a) || fs::exists(procWav5a) || !fs::exists(js5a))
            {
                std::fprintf(stderr, "[Case 5A] FAIL: Tier-3 QPC mux did not complete cleanly! wavRemains=%d fin=%s\n",
                             fs::exists(procWav5a) ? 1 : 0, fin5a.c_str());
                return 49;
            }
            const std::string audSt5a = CmdJson(hMod, "{\"op\":\"audio_status\"}");
            if (!Contains(audSt5a, "\"ok\":true") || !Contains(audSt5a, "\"output_path\":\"\"")) {
                std::fprintf(stderr, "[Case 5A] FAIL: audio_status still references deleted .proc_audio.wav after successful mux! resp=%s\n",
                             audSt5a.c_str());
                return 49;
            }
            const std::wstring ffprobeExe = ResolveTestFfprobeExe(modRoot);
            if (!ffprobeExe.empty()) {
                DWORD rcAud = 1, rcVid = 1;
                std::string outAud, outVid;
                const std::wstring cmdAud = L"\"" + ffprobeExe + L"\" -v error -select_streams a:0 -count_packets "
                                            L"-show_entries stream=nb_read_packets -of csv=p=0 \"" + vid5a.wstring() + L"\"";
                const std::wstring cmdVid = L"\"" + ffprobeExe + L"\" -v error -select_streams v:0 "
                                            L"-show_entries packet=pts -of csv=p=0 \"" + vid5a.wstring() + L"\"";
                if (!RunHiddenCmdCapture(ffprobeExe, cmdAud, rcAud, outAud) || rcAud != 0 ||
                    std::strtoull(outAud.c_str(), nullptr, 10) == 0 ||
                    !RunHiddenCmdCapture(ffprobeExe, cmdVid, rcVid, outVid) || rcVid != 0)
                {
                    std::fprintf(stderr, "[Case 5A] FAIL: ffprobe verification failed! rcAud=%lu aud='%s' rcVid=%lu\n",
                                 rcAud, outAud.c_str(), rcVid);
                    return 49;
                }
                std::istringstream iss(outVid);
                std::string line;
                std::vector<int64_t> pts;
                while (std::getline(iss, line)) {
                    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                    if (line.empty() || line == "N/A") continue;
                    pts.push_back(std::strtoll(line.c_str(), nullptr, 10));
                }
                std::sort(pts.begin(), pts.end());
                bool monotonic = !pts.empty();
                for (size_t k = 1; k < pts.size(); ++k) {
                    if (pts[k] <= pts[k - 1]) monotonic = false;
                }
                if (!monotonic || pts.size() < 10) {
                    std::fprintf(stderr, "[Case 5A] FAIL: remuxed video PTS non-monotonic or too short! count=%zu\n", pts.size());
                    return 49;
                }
                std::printf("[Case 5A] PASSED (muxed a:0 packets=%llu, v:0 strictly monotonic frames=%zu).\n",
                            std::strtoull(outAud.c_str(), nullptr, 10), pts.size());
            } else {
                std::printf("[Case 5A] PASSED.\n");
            }

            // Case 5B (R1 P1 #2 sibling contract — process_loopback aborted under audio_delivery=mux MUST delete .proc_audio.wav & clear sidecar output_path!)
            {
                fnPlaySnd(reinterpret_cast<LPCWSTR>(memWav.data()), nullptr, kSndMemory | kSndAsync | kSndLoop);
                playGuard.fn = fnPlaySnd;
                Sleep(60);

                fs::path vid5b     = outDir / L"case5b_loopback_aborted_mux.mp4";
                fs::path procWav5b = outDir / L"case5b_loopback_aborted_mux.mp4.proc_audio.wav";
                fs::path js5b      = outDir / L"case5b_loopback_aborted_mux.mp4.audio.json";
                std::string st5b = CmdJson(hMod,
                    "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vid5b.wstring()) +
                    "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":200,\"allow_present_fallback\":false,"
                    "\"encoder\":\"software\",\"zero_copy\":false,"
                    "\"capture_audio\":true,\"audio_mode\":\"realtime\",\"audio_delivery\":\"mux\","
                    "\"audio_codec\":\"aac\",\"allow_unverified_audio_mux\":true}");
                if (!Contains(st5b, "\"ok\":true")) {
                    fnPlaySnd(nullptr, nullptr, 0);
                    playGuard.fn = nullptr;
                    std::fprintf(stderr, "[Case 5B] FAIL: loopback aborted-mux start failed: %s\n", st5b.c_str());
                    return 49;
                }
                for (uint32_t f = 0; f < 4; ++f) {
                    fnTick();
                    d3d.PresentFrame(940 + f);
                    Sleep(15);
                }
                // Stop ticks so Worker hits game_tick_stalled_no_ticks (abortedNow == true) while audio_delivery == "mux"!
                std::string fin5b = CmdJson(hMod, "{\"op\":\"wait\",\"timeout_ms\":10000}");
                const std::string audSt5b = CmdJson(hMod, "{\"op\":\"audio_status\"}");
                const bool evidenceOk = checkAbortSidecar(L"r6_abort_loopback.mp4", "realtime");
                fnPlaySnd(nullptr, nullptr, 0);
                playGuard.fn = nullptr;
                if (!evidenceOk) return 49;

                const std::string side5b  = ReadTextFile(js5b);
                if (!Contains(fin5b, "\"state\":\"failed\"") ||
                    fs::exists(procWav5b) ||
                    !fs::exists(js5b) ||
                    !Contains(side5b, "\"ok\":false") ||
                    !Contains(side5b, "\"output_path\":\"\"") ||
                    !Contains(audSt5b, "\"ok\":false") ||
                    !Contains(audSt5b, "\"output_path\":\"\""))
                {
                    std::fprintf(stderr, "[Case 5B] FAIL: aborted process_loopback mux leaked .proc_audio.wav or stale sidecar/audio_status! wav=%d fin=%s side=%s audSt=%s\n",
                                 fs::exists(procWav5b) ? 1 : 0, fin5b.c_str(), side5b.c_str(), audSt5b.c_str());
                    return 49;
                }
                std::printf("[Case 5B] PASSED (aborted process_loopback mux cleaned .proc_audio.wav, sidecar & audio_status).\n");
            }
        }
    }

    // --- Case 5 (P1 #4): Event-driven render stream survives `uecap_shutdown()` with relay intact until stream Release-to-0! ---
    {
        std::printf("[Case 5] Testing live event-driven WASAPI relay survival across uecap_shutdown()...\n");
        SynthMixerRunner liveAcrossShutdown;
        liveAcrossShutdown.Start(hMod, 48000, 2, 0x3u, 440.0, 0.2f);
        Sleep(35);
        d3d.Destroy();
        fnShutdown();
        const uint32_t wakesBefore = liveAcrossShutdown.eventWakeups.load(std::memory_order_acquire);
        const uint64_t curBefore   = liveAcrossShutdown.sampleCursor.load(std::memory_order_acquire);
        Sleep(60);
        const uint32_t wakesAfter = liveAcrossShutdown.eventWakeups.load(std::memory_order_acquire);
        const uint64_t curAfter   = liveAcrossShutdown.sampleCursor.load(std::memory_order_acquire);
        liveAcrossShutdown.Stop();
        if (wakesAfter <= wakesBefore || curAfter <= curBefore) {
            std::fprintf(stderr, "[Case 5] FAIL: event-driven WASAPI relay stalled after uecap_shutdown()! wakes=%u->%u samples=%llu->%llu\n",
                         wakesBefore, wakesAfter,
                         static_cast<unsigned long long>(curBefore), static_cast<unsigned long long>(curAfter));
            return 50;
        }
        std::printf("[Case 5] PASSED (post-shutdown WAIT_OBJECT_0 wakes=%u, frames advanced=%llu).\n",
                    wakesAfter - wakesBefore,
                    static_cast<unsigned long long>(curAfter - curBefore));
    }
    std::printf("[ALL DETERMINISTIC AUDIO C++ VERIFICATION CASES PASSED]\n");
    return 0;
}

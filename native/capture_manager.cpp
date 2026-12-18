#include "qpc_clock.h"
#include "capture_manager.h"
#include "background_input_guard.h"
#include "mini_json.h"
#include "ue4ss_bridge.h"

#include <intrin.h>
#include <sddl.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#pragma intrinsic(_ReturnAddress)

namespace uecap {

namespace {

IUnknown* CanonicalUnk(IUnknown* p) {
    if (!p) return nullptr;
    constexpr GUID kSlNativeIid{0xadec44e2, 0x61f0, 0x45c3, {0xad, 0x9f, 0x1b, 0x37, 0x37, 0x92, 0x84, 0xff}};
    Microsoft::WRL::ComPtr<IUnknown> native;
    if (FAILED(p->QueryInterface(kSlNativeIid, reinterpret_cast<void**>(native.GetAddressOf()))) || !native) {
        native = p;
    }
    IUnknown* raw = native ? native.Get() : p;
    IUnknown* u   = nullptr;
    if (SUCCEEDED(raw->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&u))) && u) {
        u->Release();
        return u;
    }
    return raw;
}

uint64_t NowQpcUs() { return QpcMicroseconds(); }

std::wstring Utf8ToW(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string WToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char hex[8];
                    std::snprintf(hex, sizeof(hex), "\\u%04x", c);
                    out += hex;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

bool DecodeJsonStringAt(const std::string& js, size_t pos, std::string& outVal,
                        size_t maxBytes = 4096, bool isKey = false) {
    if (pos >= js.size() || js[pos] != '"') return false;
    size_t i = pos + 1;
    while (i < js.size() && js[i] != '"') {
        if (js[i] == '\\' && i + 1 < js.size()) ++i;
        ++i;
    }
    if (i >= js.size()) return false;
    const auto delim = js.find_first_not_of(" \t\r\n", i + 1);
    if (isKey) {
        if (delim == std::string::npos || js[delim] != ':') return false;
    } else if (delim == std::string::npos) {
        if (js.find_first_not_of(" \t\r\n") != pos) return false;
    } else if (js[delim] != ',' && js[delim] != '}' && js[delim] != ']') {
        return false;
    }
    MiniJsonParser parser(js.substr(pos, (i - pos) + 1));
    JsonVal val;
    if (!parser.Parse(val) || val.type != JsonVal::Type::String) return false;
    if (val.strVal.size() > maxBytes || val.strVal.find('\0') != std::string::npos) return false;
    outVal = std::move(val.strVal);
    return true;
}

// The op lookup checks every top-level key, including those after op. Keep
// nested objects/arrays intact for their existing, operation-specific parsers.
size_t FindMemberValue(const std::string& js, const char* key, bool* invalidKey = nullptr) {
    unsigned depth = 0;
    size_t i = 0;
    size_t found = std::string::npos;
    bool expectKey = false;
    if (invalidKey) *invalidKey = false;
    while (i < js.size()) {
        const char c = js[i++];
        if (c == '{' || c == '[') {
            if (++depth == 1) expectKey = c == '{';
        }
        else if (c == '}' || c == ']') { if (depth) --depth; }
        else if (c == ',' && depth == 1) expectKey = true;
        else if (c == '"') {
            const auto start = i;
            bool needsDecode = false;
            while (i < js.size() && js[i] != '"') {
                if (js[i] == '\\' || static_cast<unsigned char>(js[i]) < 0x20) needsDecode = true;
                if (js[i] == '\\' && i + 1 < js.size()) ++i;
                ++i;
            }
            const size_t len = i - start;
            if (i == js.size()) {
                if (invalidKey && depth == 1 && expectKey) *invalidKey = true;
                break;
            }
            ++i;
            if (depth != 1 || !expectKey) continue;
            expectKey = false;
            const size_t colon = js.find_first_not_of(" \t\r\n", i);
            std::string decodedKey;
            if (colon == std::string::npos || js[colon] != ':' ||
                (needsDecode && !DecodeJsonStringAt(js, start - 1, decodedKey, 4096, true))) {
                if (invalidKey) *invalidKey = true;
                return std::string::npos;
            }
            if (found == std::string::npos && (needsDecode ? decodedKey == key : js.compare(start, len, key) == 0)) {
                found = js.find_first_not_of(" \t\r\n", colon + 1);
                if (found == std::string::npos) found = js.size(); // present, missing value
                if (!invalidKey) return found;
            }
        }
    }
    return found;
}

bool ExtractJsonString(const std::string& js, const char* key, std::string& outVal) {
    size_t pos = FindMemberValue(js, key);
    if (pos == std::string::npos) return false;
    return DecodeJsonStringAt(js, pos, outVal, 4096); // RFC 8259 \uXXXX + length guard (`S6`)
}

bool ExtractJsonNumber(const std::string& js, const char* key, double& outVal) {
    size_t pos = FindMemberValue(js, key);
    if (pos == std::string::npos) return false;
    if (pos >= js.size()) return false;
    char* endPtr = nullptr;
    double v = std::strtod(js.c_str() + pos, &endPtr);
    if (endPtr == js.c_str() + pos || !std::isfinite(v)) return false; // Reject NaN / Inf (`S6`)!
    outVal = v;
    return true;
}

bool ExtractJsonBool(const std::string& js, const char* key, bool& outVal) {
    size_t pos = FindMemberValue(js, key);
    if (pos == std::string::npos) return false;
    if (js.compare(pos, 4, "true") == 0)  { outVal = true;  return true; }
    if (js.compare(pos, 5, "false") == 0) { outVal = false; return true; }
    return false;
}

bool ExtractJsonRawValue(const std::string& js, const char* key, char openChar, char closeChar, std::string& outRaw) {
    size_t pos = FindMemberValue(js, key);
    if (pos == std::string::npos) return false;
    if (pos >= js.size() || js[pos] != openChar) return false;
    size_t start = pos;
    int depth = 0;
    bool inStr = false;
    while (pos < js.size()) {
        char c = js[pos++];
        if (inStr) {
            if (c == '\\' && pos < js.size()) ++pos;
            else if (c == '\"') inStr = false;
        } else {
            if (c == '\"') inStr = true;
            else if (c == openChar) ++depth;
            else if (c == closeChar) {
                --depth;
                if (depth == 0) {
                    outRaw = js.substr(start, pos - start);
                    return outRaw.size() <= 16384;
                }
            }
        }
    }
    return false;
}

bool ExtractJsonRawObject(const std::string& js, const char* key, std::string& outRawObj) {
    return ExtractJsonRawValue(js, key, '{', '}', outRawObj);
}

bool ExtractJsonRawArrayOrObject(const std::string& js, const char* key, std::string& outRaw) {
    return ExtractJsonRawValue(js, key, '[', ']', outRaw) ||
           ExtractJsonRawValue(js, key, '{', '}', outRaw);
}

size_t SkipWs(const std::string& js, size_t pos) {
    while (pos < js.size() && (js[pos] == ' ' || js[pos] == '\t' || js[pos] == '\r' || js[pos] == '\n')) {
        ++pos;
    }
    return pos;
}

bool JsonValueHasEffectiveOption(const std::string& js, size_t& pos);

bool JsonObjectHasEffectiveOption(const std::string& js, size_t& pos) {
    pos = SkipWs(js, pos);
    if (pos >= js.size() || js[pos] != '{') return false;
    ++pos;
    bool anyEffective = false;
    for (;;) {
        pos = SkipWs(js, pos);
        if (pos >= js.size()) return false;
        if (js[pos] == '}') {
            ++pos;
            return anyEffective;
        }
        if (js[pos] != '\"') return false;
        ++pos;
        while (pos < js.size()) {
            char c = js[pos++];
            if (c == '\\' && pos < js.size()) ++pos;
            else if (c == '\"') break;
        }
        pos = SkipWs(js, pos);
        if (pos >= js.size() || js[pos] != ':') return false;
        ++pos;
        if (JsonValueHasEffectiveOption(js, pos)) {
            anyEffective = true;
        }
        pos = SkipWs(js, pos);
        if (pos < js.size() && js[pos] == ',') {
            ++pos;
            continue;
        }
        if (pos < js.size() && js[pos] == '}') {
            ++pos;
            return anyEffective;
        }
        return false;
    }
}

bool JsonValueHasEffectiveOption(const std::string& js, size_t& pos) {
    pos = SkipWs(js, pos);
    if (pos >= js.size()) return false;
    const char c = js[pos];
    if (c == '{') {
        return JsonObjectHasEffectiveOption(js, pos);
    }
    if (c == '[') {
        ++pos;
        pos = SkipWs(js, pos);
        if (pos < js.size() && js[pos] == ']') {
            ++pos;
            return false;
        }
        int depth = 1;
        bool inStr = false;
        while (pos < js.size() && depth > 0) {
            char ch = js[pos++];
            if (inStr) {
                if (ch == '\\' && pos < js.size()) ++pos;
                else if (ch == '\"') inStr = false;
            } else {
                if (ch == '\"') inStr = true;
                else if (ch == '[') ++depth;
                else if (ch == ']') --depth;
            }
        }
        return true;
    }
    if (c == '\"') {
        size_t sStart = ++pos;
        while (pos < js.size()) {
            char ch = js[pos++];
            if (ch == '\\' && pos < js.size()) ++pos;
            else if (ch == '\"') {
                return (pos - 1) > sStart;
            }
        }
        return false;
    }
    size_t tokStart = pos;
    while (pos < js.size() && js[pos] != ',' && js[pos] != '}' && js[pos] != ']' &&
           js[pos] != ' ' && js[pos] != '\t' && js[pos] != '\r' && js[pos] != '\n') {
        ++pos;
    }
    std::string_view tok(js.data() + tokStart, pos - tokStart);
    return !tok.empty() && tok != "null";
}

bool HasEffectiveEngineOptionsJson(const std::string& rawObj) {
    if (rawObj.empty()) return false;
    size_t pos = 0;
    return JsonObjectHasEffectiveOption(rawObj, pos);
}

bool WriteTextFileAtomicW(const std::wstring& finalPath, const std::string& content) {
    std::wstring tmpPath = finalPath + L".tmp";
    HANDLE hf = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    WriteFile(hf, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(hf);
    return MoveFileExW(tmpPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

const char* DxgiFormatName(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:      return "B8G8R8A8_UNORM";
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
        case DXGI_FORMAT_R8G8B8A8_UNORM:      return "R8G8B8A8_UNORM";
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
        case DXGI_FORMAT_R10G10B10A2_UNORM:   return "R10G10B10A2_UNORM";
        case DXGI_FORMAT_R16G16B16A16_FLOAT:  return "R16G16B16A16_FLOAT";
        default:                              return "OTHER";
    }
}

const char* SessionStateName(SessionState st) {
    switch (st) {
        case SessionState::Idle:      return "idle";
        case SessionState::Starting:  return "starting";
        case SessionState::Recording: return "recording";
        case SessionState::Draining:  return "draining";
        case SessionState::Completed: return "completed";
        case SessionState::Failed:    return "failed";
    }
    return "idle";
}

thread_local bool g_inPresentReentryGuard = false;

bool OverlappedWaitWithTimeout(HANDLE hFile, OVERLAPPED& ov, HANDLE cancelEvt, DWORD timeoutMs, DWORD& outTransferred) {
    outTransferred = 0;
    HANDLE handles[2] = { ov.hEvent, cancelEvt };
    DWORD count = cancelEvt ? 2u : 1u;
    DWORD w = WaitForMultipleObjects(count, handles, FALSE, timeoutMs);
    if (w == WAIT_OBJECT_0) {
        return GetOverlappedResult(hFile, &ov, &outTransferred, FALSE) != 0;
    }
    CancelIoEx(hFile, &ov);
    GetOverlappedResult(hFile, &ov, &outTransferred, TRUE);
    return false;
}

} // namespace

CaptureManager& CaptureManager::Instance() {
    static CaptureManager s_inst;
    return s_inst;
}

bool CaptureManager::Initialize(const wchar_t* modRootDir) {
    return InitializeCommon(modRootDir, true, false, false);
}

bool CaptureManager::InitializeEarlyFromMod(const wchar_t* modRootDir, bool hostAlreadyInitialized) {
    // Cold-start `start_mod()` (`!hostAlreadyInitialized`): strictly non-intrusive creation observers ONLY
    // (zero dummy D3D11/D3D12 devices, zero dummy HWNDs, zero host-thread `CoInitializeEx`!).
    // Hot-reload after Unreal initialized (`hostAlreadyInitialized`): arms observers + runs isolated-thread late fallback.
    return InitializeCommon(modRootDir, hostAlreadyInitialized, hostAlreadyInitialized, true);
}

bool CaptureManager::InitializeCommon(const wchar_t* modRootDir, bool runLateFallbackImmediately, bool markAudioUnprovenLate, bool clearModUnloading) {
    std::lock_guard lock(m_lifecycle);
    if (clearModUnloading && !m_shuttingDown.load(std::memory_order_acquire)) {
        AcquireSRWLockExclusive(&m_ctrlLock);
        // A timed-out GT drain can leave the manager resident across a full Mod reload.
        // Reopen only the new instance. Existing requests still carry the old generation.
        if (m_startSealed && m_modUnloading.load(std::memory_order_acquire)) {
            m_startSealed = false;
            m_hooksBypass.store(false, std::memory_order_seq_cst);
        }
        m_modUnloading.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }
    ReapExitedThreadsLocked();
    if (m_deferredShutdownCleanupPending.load(std::memory_order_acquire) &&
        !HasActiveLifecycleWorkLocked())
    {
        m_deferredShutdownCleanupPending.store(false, std::memory_order_release);
        FinalizeShutdownResourcesLocked();
    }
    if (m_shuttingDown.load(std::memory_order_acquire) && m_initialized.load(std::memory_order_acquire)) {
        // Prior shutdown is still draining an active thread/provider; refuse re-entry until cleanup completes.
        return false;
    }
    bool expected = false;
    if (!m_initialized.compare_exchange_strong(expected, true)) {
        if (runLateFallbackImmediately && !EarlyObserver::Instance().HasSwapChainHooks()) {
            std::string lateDiag;
            if (EarlyObserver::Instance().RunIsolatedLateAttachFallback(this, markAudioUnprovenLate, lateDiag)) {
                m_hooksInstalled.store(true, std::memory_order_release);
                m_postInitLateFallbackDone.store(true, std::memory_order_release);
                m_lateFallbackRetryNeeded.store(false, std::memory_order_release);
                AcquireSRWLockExclusive(&m_ctrlLock);
                m_hookDiag += " " + lateDiag;
                ReleaseSRWLockExclusive(&m_ctrlLock);
            } else if (lateDiag == "late_attach_probe_previous_still_draining" ||
                       lateDiag == "late_attach_probe_timeout" ||
                       lateDiag == "late_attach_probe_cancelled") {
                m_lateFallbackRetryMarkAudio.store(markAudioUnprovenLate, std::memory_order_release);
                m_lateFallbackRetryNeeded.store(true, std::memory_order_release);
                m_postInitLateFallbackDone.store(false, std::memory_order_release);
            }
        }
        return m_hooksInstalled.load(std::memory_order_acquire);
    }

    AcquireSRWLockExclusive(&m_ctrlLock);
    m_startSealed = false;
    m_modUnloading.store(false, std::memory_order_release);
    m_shuttingDown.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&m_ctrlLock);
    m_bridgeSealingAtomic.store(false, std::memory_order_release);
    m_hasCommittedTickAnchorAtomic.store(false, std::memory_order_release);
    m_lastHandledPresentTickAtomic.store(0, std::memory_order_release);
    m_lastPrimaryPresentTid.store(0, std::memory_order_release);
    m_activePacingModeAtomic.store(static_cast<int>(PacingMode::EveryPresent), std::memory_order_release);
    m_pacingDegradedAtomic.store(false, std::memory_order_release);
    m_activeStallTimeoutMsAtomic.store(1500u, std::memory_order_release);
    m_gtRhiSyncWaits.store(0, std::memory_order_relaxed);
    m_gtRhiSyncWaitTotalUs.store(0, std::memory_order_relaxed);
    m_gtRhiSyncWaitMaxUs.store(0, std::memory_order_relaxed);
    m_gtRhiSyncWaitTimeouts.store(0, std::memory_order_relaxed);
    m_postInitLateFallbackDone.store(false, std::memory_order_release);
    m_lateFallbackRetryNeeded.store(false, std::memory_order_release);
    m_lateFallbackRetryMarkAudio.store(markAudioUnprovenLate, std::memory_order_release);
    m_lastLateRetryTickMs = 0;
    m_ue4ssUnrealInitTickMs.store(0, std::memory_order_release);
    m_windowGuard.Initialize();

    if (modRootDir && modRootDir[0] != L'\0') {
        m_modRoot = modRootDir;
    } else {
        HMODULE selfMod = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&CaptureManager::Instance),
            &selfMod);
        wchar_t dllPath[MAX_PATH]{};
        GetModuleFileNameW(selfMod, dllPath, MAX_PATH);
        std::wstring p(dllPath);
        size_t s1 = p.find_last_of(L"\\/");
        if (s1 != std::wstring::npos) p.erase(s1);
        size_t s2 = p.find_last_of(L"\\/");
        if (s2 != std::wstring::npos) p.erase(s2);
        m_modRoot = p;
    }

    std::wstring ue4ssRoot = m_modRoot;
    size_t ms = ue4ssRoot.find(L"\\Mods\\");
    if (ms != std::wstring::npos) {
        ue4ssRoot = ue4ssRoot.substr(0, ms);
    }
    m_captureDir = ue4ssRoot + L"\\capture";
    CreateDirectoryW(m_captureDir.c_str(), nullptr);

    wchar_t pipeBuf[128]{};
    std::swprintf(pipeBuf, 128, L"\\\\.\\pipe\\ue4ss_capture_%lu", GetCurrentProcessId());
    m_pipeName = pipeBuf;

    m_shutdownEvt    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_cancelEvt      = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_verdictEvt     = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_sessionStopEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_presentTickAckEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_workerWakeEvt  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_workerWakeEvtAtomic.store(m_workerWakeEvt, std::memory_order_release);
    m_encWakeEvt     = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_encSpaceEvt    = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_gtRestoreQueuedEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_activateDoneEvt = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    m_doneEvt        = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    m_hooksBypass.store(false, std::memory_order_release);

    std::string earlyDiag;
    bool armedOk = EarlyObserver::Instance().ArmCreationObservers(this, earlyDiag);
    std::string lateDiag;
    bool lateOk = false;
    if (runLateFallbackImmediately) {
        if (EarlyObserver::Instance().IsLateProbeDraining()) {
            const uint32_t waitMs = std::min<uint32_t>(m_shutdownProbeDrainTimeoutMs.load(std::memory_order_acquire), 250u);
            EarlyObserver::Instance().CancelAndDrainLateProbe(waitMs);
        }
        EarlyObserver::Instance().EnableLateProbes(this);
        lateOk = EarlyObserver::Instance().RunIsolatedLateAttachFallback(this, markAudioUnprovenLate, lateDiag);
        const bool transientReject =
            (lateDiag == "late_attach_probe_previous_still_draining") ||
            (lateDiag == "late_attach_probe_timeout") ||
            (lateDiag == "late_attach_probe_cancelled");
        if (transientReject) {
            m_postInitLateFallbackDone.store(false, std::memory_order_release);
            m_lateFallbackRetryMarkAudio.store(markAudioUnprovenLate, std::memory_order_release);
            m_lateFallbackRetryNeeded.store(true, std::memory_order_release);
        } else {
            m_postInitLateFallbackDone.store(true, std::memory_order_release);
            m_lateFallbackRetryNeeded.store(false, std::memory_order_release);
        }
    }
    m_hooksInstalled.store(armedOk || lateOk || EarlyObserver::Instance().HasSwapChainHooks(), std::memory_order_release);
    m_hookDiag = earlyDiag + (lateDiag.empty() ? "" : (" " + lateDiag));

    m_workerThread = CreateThread(nullptr, 0, WorkerThreadProc, this, 0, nullptr);
    if (m_workerThread) {
        m_workerRunning.store(true, std::memory_order_release);
    }
    m_encThread    = CreateThread(nullptr, 0, EncoderWriteThreadProc, this, 0, nullptr);
    if (m_encThread) {
        m_encThreadRunning.store(true, std::memory_order_release);
    }
    m_pipeThread   = CreateThread(nullptr, 0, PipeServerThreadProc, this, 0, nullptr);
    if (m_pipeThread) {
        m_pipeThreadRunning.store(true, std::memory_order_release);
    }

    WriteStatusSnapshotFile();
    return m_hooksInstalled.load(std::memory_order_acquire);
}

void CaptureManager::OnModUninstalling(bool insideCallback, bool deferWindowRestore) {
    AcquireSRWLockExclusive(&m_ctrlLock);
    ++m_lifecycleGen;
    m_modUnloading.store(true, std::memory_order_seq_cst);
    m_gtBridgeActive.store(false, std::memory_order_release);
    ClearTickSyncActiveLocked();
    const SessionState st = m_state.load(std::memory_order_acquire);
    if (st == SessionState::Starting) {
        m_gtDeadline.store(0, std::memory_order_release);
        m_abortDrain.store(true, std::memory_order_release);
    }
    const HWND observedHwnd = m_lastObservedHwnd;
    ReleaseSRWLockExclusive(&m_ctrlLock);
    if (m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);

    auto isObservedOwner = [&]() -> bool {
        if (!observedHwnd || !IsWindow(observedHwnd)) return false;
        DWORD pid = 0;
        const DWORD liveTid = GetWindowThreadProcessId(observedHwnd, &pid);
        return pid == GetCurrentProcessId() && liveTid == GetCurrentThreadId();
    };
    const bool onWinOwner = !insideCallback && (m_windowSession.IsWindowOwnerCurrentThread() || isObservedOwner());
    const bool shouldDeferWin = !insideCallback && (deferWindowRestore || onWinOwner);
    if (st == SessionState::Starting || st == SessionState::Recording || st == SessionState::Draining) {
        if (st == SessionState::Starting || st == SessionState::Recording) {
            RequestStopInternal("mod_uninstall");
        }
        if (insideCallback) {
            // Do not block inside an active UE4SS callback stack; worker finalizes asynchronously
            // and `DeferredTeardownThreadProc` calls `WaitUnloadSessionDrain` after unwinding.
            return;
        }
        if (shouldDeferWin) {
            m_windowSession.DisarmSizeLock();
            m_windowSession.SetDeferCrossThreadEndSession(true);
        }
        if (m_doneEvt) WaitForSingleObject(m_doneEvt, 5000);
        if (onWinOwner && !deferWindowRestore) {
            FinishModUninstallingWindowRestore();
        }
    } else if (deferWindowRestore && !insideCallback) {
        m_windowSession.DisarmSizeLock();
        m_windowSession.SetDeferCrossThreadEndSession(true);
    }
    m_camSeqController.CancelPendingSession(m_sessionId.load(std::memory_order_acquire));
    if (!insideCallback) {
        m_audioRecorder.Stop(3000);
    }
}

void CaptureManager::FinishModUninstallingWindowRestore() {
    const bool onOwnerNow = m_windowSession.IsWindowOwnerCurrentThread();
    if (!onOwnerNow) {
        // Allow cross-thread restore when GT != window owner, AFTER GT has already recorded any third-resolution takeover.
        m_windowSession.SetDeferCrossThreadEndSession(false);
    }
    bool usedTakeover = false;
    const bool ownerRestored = RestoreWindowSessionWithTakeover(
        m_sessionId.load(std::memory_order_acquire), &usedTakeover);
    if (onOwnerNow) {
        m_windowSession.SetDeferCrossThreadEndSession(false);
    }
    AcquireSRWLockExclusive(&m_ctrlLock);
    if (m_hasLatchedWinSessionSnap) {
        m_latchedWinSessionSnap.restorePending = !ownerRestored;
        if (ownerRestored) {
            m_latchedWinSessionSnap.active    = false;
            m_latchedWinSessionSnap.lockArmed = false;
            if (usedTakeover) m_sourcePhase = "user_takeover";
            else if (m_sourcePhase == "locked") m_sourcePhase = "restored";
        }
    }
    ReleaseSRWLockExclusive(&m_ctrlLock);
}

void CaptureManager::WakeWorker() {
    if (HANDLE hEvt = m_workerWakeEvtAtomic.load(std::memory_order_acquire)) {
        SetEvent(hEvt);
    }
}

void CaptureManager::WaitUnloadSessionDrain(uint32_t timeoutMs) {
    SessionState st = m_state.load(std::memory_order_acquire);
    if (st == SessionState::Starting || st == SessionState::Recording || st == SessionState::Draining) {
        if (GetCurrentThreadId() == m_workerThreadId.load(std::memory_order_acquire)) {
            // Already running on `WorkerThreadProc`: wait for any active start/publish transaction,
            // then finalize ONLY if it finished and the session is still in an active non-finalized state.
            const ULONGLONG actWaitEnd = GetTickCount64() + std::min<uint32_t>(timeoutMs, 10000u);
            while (m_publishing.load(std::memory_order_acquire) ||
                   m_sessionActivateInFlight.load(std::memory_order_acquire) ||
                   m_detAudioBeginInFlight.load(std::memory_order_acquire))
            {
                const ULONGLONG now = GetTickCount64();
                if (now >= actWaitEnd) break;
                if (m_activateDoneEvt && (m_sessionActivateInFlight.load(std::memory_order_acquire) ||
                                          m_detAudioBeginInFlight.load(std::memory_order_acquire))) {
                    WaitForSingleObject(m_activateDoneEvt, static_cast<DWORD>(std::min<ULONGLONG>(10u, actWaitEnd - now)));
                } else {
                    Sleep(1);
                }
            }
            if (!m_publishing.load(std::memory_order_acquire) &&
                !m_sessionActivateInFlight.load(std::memory_order_acquire) &&
                !m_detAudioBeginInFlight.load(std::memory_order_acquire))
            {
                FinalizeRecordingOnWorker("mod_uninstall");
            }
        } else if (m_doneEvt) {
            WaitForSingleObject(m_doneEvt, timeoutMs);
        }
    }
    m_audioRecorder.Stop(std::min<uint32_t>(timeoutMs, 3000u));
}

void CaptureManager::OnUe4ssUnrealInit() {
    m_ue4ssUnrealInitTickMs.store(GetTickCount64(), std::memory_order_release);
}

void CaptureManager::SetGameThreadBridgeActive(bool active) {
    if (active) {
        m_bridgeSealingAtomic.store(false, std::memory_order_release);
        m_gtBridgeActive.store(true, std::memory_order_release);
    } else {
        m_gtBridgeActive.store(false, std::memory_order_release);
        if (m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
    }
}

void CaptureManager::NotifyBridgeSealing() {
    m_bridgeSealingAtomic.store(true, std::memory_order_seq_cst);
    if (m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
}

void CaptureManager::ResetTickSyncForSessionStartLocked() {
    m_hasCommittedTickAnchorAtomic.store(false, std::memory_order_release);
    m_lastHandledPresentTickAtomic.store(0, std::memory_order_release);
    m_activePacingModeAtomic.store(static_cast<int>(m_req.pacing), std::memory_order_release);
    m_pacingDegradedAtomic.store(false, std::memory_order_release);
    m_activeStallTimeoutMsAtomic.store(m_req.gameTickStallTimeoutMs, std::memory_order_release);
    m_gtRhiSyncWaits.store(0, std::memory_order_relaxed);
    m_gtRhiSyncWaitTotalUs.store(0, std::memory_order_relaxed);
    m_gtRhiSyncWaitMaxUs.store(0, std::memory_order_relaxed);
    m_gtRhiSyncWaitTimeouts.store(0, std::memory_order_relaxed);
}

void CaptureManager::ClearTickSyncActiveLocked() {
    m_hasCommittedTickAnchorAtomic.store(false, std::memory_order_release);
    m_lastHandledPresentTickAtomic.store(0, std::memory_order_release);
}

void CaptureManager::SetAllowExternalEngineAckForTest(bool allow) {
    m_allowExternalEngineAckForTest.store(allow, std::memory_order_release);
}

void CaptureManager::SetHostBridgeMetadata(bool hostLoaded, int bridgeLevel, const std::string& diag) {
    m_ue4ssHostLoaded.store(hostLoaded, std::memory_order_release);
    m_bridgeLevel.store(bridgeLevel, std::memory_order_release);
    AcquireSRWLockExclusive(&m_ctrlLock);
    m_bridgeDiag = diag;
    ReleaseSRWLockExclusive(&m_ctrlLock);
}

void CaptureManager::AttachEngineReflection(IEngineReflectionApi* refl, ICamSeqReflectionApi* camSeqRefl) {
    m_gtController.Attach(refl, &m_hostSink);
    m_camSeqController.Attach(camSeqRefl, &m_camSeqHookHost);
}

void CaptureManager::DetachEngineReflection(
    IEngineReflectionApi* expectedOwner,
    ICamSeqReflectionApi* expectedCamSeqOwner,
    bool                  insideCallback)
{
    // Preserve any un-restored engine baseline in `m_deferredRestore` across hot-reload!
    m_gtController.OnReflectionDetaching(expectedOwner);
    m_camSeqController.OnReflectionDetaching(expectedCamSeqOwner, insideCallback);
}

bool CaptureManager::HostSinkAdapter::SubmitEngineAck(
    uint64_t sid, bool applied, const std::string& err, const std::string& detCs)
{
    bool finalApplied = applied;
    std::string finalErr = err;
    if (finalApplied && m_owner->m_camSeqController.HasPendingSession(sid)) {
        std::string camErr;
        if (!m_owner->m_camSeqController.ApplyPendingSessionOnGameThread(
                sid, m_owner->m_gtController.GetCurrentWorldGeneration(), camErr))
        {
            finalApplied = false;
            finalErr     = camErr.empty() ? "camera_sequencer_prepare_failed" : camErr;
            m_owner->m_gtController.RestoreEngineStateSyncOnGameThread();
        }
    } else if (!finalApplied) {
        m_owner->m_camSeqController.CancelPendingSession(sid);
    }
    const bool ackAccepted = m_owner->ApplyEngineAckInternal(sid, finalApplied, finalErr, detCs, false);
    if (ackAccepted && finalApplied) {
        if (m_owner->m_state.load(std::memory_order_acquire) == SessionState::Recording) {
            m_owner->m_camSeqController.NotifyCaptureStartedOnGameThread(sid);
        }
    } else if (!ackAccepted && finalApplied) {
        m_owner->m_camSeqController.RequestRestoreScopeOnGameThread(
            CameraSequencerController::UndoScope::Session, sid);
    }
    return ackAccepted;
}

bool CaptureManager::CamSeqHookHostAdapter::EnsureCamSeqHooksRegistered() {
    if (!m_owner->m_ue4ssHostLoaded.load(std::memory_order_acquire)) return true;
    return Ue4ssBridge::Instance().SetCamSeqHooksEnabled(true);
}

void CaptureManager::CamSeqHookHostAdapter::SyncCamSeqScriptHooksOnGameThread() {
    if (!m_owner->m_ue4ssHostLoaded.load(std::memory_order_acquire)) return;
    Ue4ssBridge::Instance().SyncCamSeqScriptHooksOnGameThread();
}

bool CaptureManager::CamSeqHookHostAdapter::HasRegisteredCamSeqHooks() const {
    return Ue4ssBridge::Instance().AreCamSeqHooksRegistered();
}

void CaptureManager::CamSeqHookHostAdapter::NotifyCamSeqHooksIdleChanged() {
    m_owner->WakeWorker();
}

void CaptureManager::CamSeqHookHostAdapter::OnCamSeqRestoreAllExecuted() {
    // Synchronous cross-module LIFO inside `CameraSequencerController` (`RestoreAll`) already invokes
    // `RestoreEngineGtSyncOnGameThread()` cleanly on the GameThread; keep this hook as a safe no-op.
}

bool CaptureManager::HostSinkAdapter::BeforeEngineRestoreOnGameThread(uint64_t sessionId) {
    if (!m_owner->m_camSeqController.HasActiveOrPendingSessionUndo(sessionId)) {
        return true;
    }
    m_owner->m_camSeqController.CancelPendingSession(sessionId);
    const bool ok = m_owner->m_camSeqController.RequestRestoreScopeOnGameThread(
        CameraSequencerController::UndoScope::Session, sessionId);
    return ok && !m_owner->m_camSeqController.HasActiveOrPendingSessionUndo(sessionId);
}

bool CaptureManager::HostSinkAdapter::HasPendingWindowResize(uint64_t sessionId) const {
    return m_owner->m_sessionId.load(std::memory_order_acquire) == sessionId &&
           m_owner->m_windowSession.HasPendingResize();
}

bool CaptureManager::HostSinkAdapter::GetPendingWindowResizeSize(uint64_t sessionId, uint32_t& outW, uint32_t& outH) const {
    outW = 0;
    outH = 0;
    if (m_owner->m_sessionId.load(std::memory_order_acquire) != sessionId) return false;
    const WindowSessionSnapshot snap = m_owner->m_windowSession.GetSnapshot();
    if (!snap.active || snap.targetW == 0u || snap.targetH == 0u) return false;
    outW = snap.targetW;
    outH = snap.targetH;
    return true;
}

bool CaptureManager::HostSinkAdapter::ApplyPendingWindowResizeOnGameThread(uint64_t sessionId, std::string& outErr) {
    if (m_owner->m_sessionId.load(std::memory_order_acquire) != sessionId) return true;
    return m_owner->m_windowSession.ApplyPendingResize(outErr);
}

bool CaptureManager::HostSinkAdapter::TryHandoffCameraCutToNewerLayer(
    const WeakObjectHandle& seqPlayer, uint64_t engApplySeq, bool origWasDisabled)
{
    return m_owner->m_camSeqController.HandoffCameraCutsBaselineOnGt(
        seqPlayer, engApplySeq, origWasDisabled);
}

bool CaptureManager::CamSeqHookHostAdapter::RestoreEngineGtSyncOnGameThread() {
    if (!m_owner->m_gtController.HasSavedOrDeferredState()) return true;
    return m_owner->m_gtController.RestoreEngineStateSyncOnGameThread() &&
           !m_owner->m_gtController.HasSavedOrDeferredState();
}

uint64_t CaptureManager::CamSeqHookHostAdapter::GetEngineGtCameraCutApplySeqOnGt(
    const WeakObjectHandle& seqPlayer, uint64_t afterSeq) const
{
    return m_owner->m_gtController.GetCameraCutApplySeqForPlayerOnGt(seqPlayer, afterSeq);
}

bool CaptureManager::CamSeqHookHostAdapter::TryHandoffCameraCutToEngineGt(
    const WeakObjectHandle& seqPlayer, uint64_t camApplySeq, bool origWasDisabled)
{
    return m_owner->m_gtController.HandoffCameraCutsFromOlderLayerOnGt(
        seqPlayer, camApplySeq, origWasDisabled);
}

HWND CaptureManager::QueryTargetGameWindow() const {
    HWND hwndHint = nullptr;
    AcquireSRWLockShared(&m_ctrlLock);
    hwndHint = m_lastObservedHwnd;
    ReleaseSRWLockShared(&m_ctrlLock);
    const WindowStatus ws = m_windowGuard.Query(hwndHint);
    return ws.found ? reinterpret_cast<HWND>(static_cast<uintptr_t>(ws.hwnd)) : nullptr;
}

void CaptureManager::Shutdown() {
    std::lock_guard lock(m_lifecycle);
    if (!m_initialized.load()) return;

    // 0. Seal recording FIRST and restore/seal/unregister/drain any active Level-2 UE4SS GameThread callbacks
    //    BEFORE stopping worker or touching `EngineGtController` (prevents direct `uecap_shutdown()` vs GT race!).
    AcquireSRWLockExclusive(&m_ctrlLock);
    ++m_lifecycleGen;
    m_startSealed = true;
    ReleaseSRWLockExclusive(&m_ctrlLock);
    RequestStopInternal("shutdown");
    const uint32_t gtDrainMs = std::min<uint32_t>(m_shutdownProbeDrainTimeoutMs.load(std::memory_order_acquire), 3000u);
    const bool gtCallbacksDrained = Ue4ssBridge::Instance().PrepareForDirectCaptureShutdown(gtDrainMs);

    // 1. Seal hook entrypoints (`Safety #5`: all hook callbacks immediately become direct pass-throughs!)
    m_gtBridgeActive.store(false, std::memory_order_release);
    m_bridgeSealingAtomic.store(true, std::memory_order_release);
    m_hasCommittedTickAnchorAtomic.store(false, std::memory_order_release);
    m_lastHandledPresentTickAtomic.store(0, std::memory_order_release);
    m_hooksBypass.store(true, std::memory_order_seq_cst);
    m_stopRequested.store(true, std::memory_order_release);

    if (m_sessionStopEvt) SetEvent(m_sessionStopEvt);
    if (m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
    if (m_cancelEvt)      SetEvent(m_cancelEvt);
    if (m_verdictEvt)     SetEvent(m_verdictEvt);
    m_encoder.ForceTerminateChild();
    if (m_workerWakeEvt)  SetEvent(m_workerWakeEvt);

    auto disarmHostGuardsOnEarlyExit = [&]() {
        (void)RestoreWindowSessionWithTakeover(m_sessionId.load(std::memory_order_acquire));
        m_windowSession.SetDeferCrossThreadEndSession(false);
        m_windowGuard.DisarmStickyBottom();
        BackgroundInputGuard::Instance().SetSessionUnfocusedGuard(false);
        BackgroundInputGuard::Instance().SetUnfocusedGuard(false);
        BackgroundInputGuard::Instance().SetActive(false);
    };

    if (!gtCallbacksDrained) {
        // Active/re-entrant UE4SS GT callback or host `UnregisterCallback()` did not drain within budget:
        // fail closed BEFORE signaling `m_shutdownEvt`, resetting `EngineGtController`, or destroying backends
        // so live host callbacks/executors and fallback worker drains remain 100% protected!
        disarmHostGuardsOnEarlyExit();
        return;
    }

    m_shuttingDown.store(true, std::memory_order_release);

    // Cancel any active late-attach fallback probe FIRST so `WorkerThreadProc` blocked in
    // `RunIsolatedLateAttachFallback` wakes up immediately instead of deadlocking/timing out Shutdown()!
    EarlyObserver::Instance().RequestCancelActiveLateProbe();

    if (m_shutdownEvt)    SetEvent(m_shutdownEvt);
    if (m_workerWakeEvt)  SetEvent(m_workerWakeEvt);
    if (m_encWakeEvt)     SetEvent(m_encWakeEvt);
    if (m_encSpaceEvt)    SetEvent(m_encSpaceEvt);

    bool onWinOwnerAtShut = m_windowSession.IsWindowOwnerCurrentThread();
    if (!onWinOwnerAtShut) {
        HWND obsHwnd = nullptr;
        AcquireSRWLockShared(&m_ctrlLock);
        obsHwnd = m_lastObservedHwnd;
        ReleaseSRWLockShared(&m_ctrlLock);
        if (obsHwnd && IsWindow(obsHwnd)) {
            DWORD pid = 0;
            onWinOwnerAtShut = (GetWindowThreadProcessId(obsHwnd, &pid) == GetCurrentThreadId() && pid == GetCurrentProcessId());
        }
    }
    if (onWinOwnerAtShut) {
        m_windowSession.DisarmSizeLock();
        m_windowSession.SetDeferCrossThreadEndSession(true);
    }
    bool allThreadsExited = true;
    if (m_pipeThread) {
        if (WaitForSingleObject(m_pipeThread, 3000) == WAIT_OBJECT_0) {
            CloseHandle(m_pipeThread);
            m_pipeThread = nullptr;
            m_pipeThreadRunning.store(false, std::memory_order_release);
        } else {
            allThreadsExited = false;
        }
    }
    if (m_workerThread) {
        bool workerDone = (WaitForSingleObject(m_workerThread, 8000) == WAIT_OBJECT_0);
        if (!workerDone) {
            m_encoder.ForceTerminateChild();
            workerDone = (WaitForSingleObject(m_workerThread, 3000) == WAIT_OBJECT_0);
        }
        if (workerDone) {
            CloseHandle(m_workerThread);
            m_workerThread = nullptr;
            m_workerRunning.store(false, std::memory_order_release);
        } else {
            allThreadsExited = false;
        }
    }
    if (m_encThread) {
        bool encDone = (WaitForSingleObject(m_encThread, 5000) == WAIT_OBJECT_0);
        if (!encDone) {
            m_encoder.ForceTerminateChild();
            encDone = (WaitForSingleObject(m_encThread, 3000) == WAIT_OBJECT_0);
        }
        if (encDone) {
            CloseHandle(m_encThread);
            m_encThread = nullptr;
            m_encThreadRunning.store(false, std::memory_order_release);
        } else {
            allThreadsExited = false;
        }
    }
    if (!m_audioRecorder.Stop(3000)) {
        allThreadsExited = false;
    }

    if (!allThreadsExited ||
        m_sessionActivateInFlight.load(std::memory_order_seq_cst) ||
        m_detAudioBeginInFlight.load(std::memory_order_seq_cst))
    {
        m_deferredShutdownCleanupPending.store(true, std::memory_order_seq_cst);
        ReapExitedThreadsLocked();
        if (HasActiveLifecycleWorkLocked() || m_audioRecorder.IsActive()) {
            disarmHostGuardsOnEarlyExit();
            return;
        }
        m_deferredShutdownCleanupPending.store(false, std::memory_order_seq_cst);
    }
    FinalizeShutdownResourcesLocked();
}

void CaptureManager::ReapExitedThreadsLocked() {
    const DWORD curTid = GetCurrentThreadId();
    auto reap = [&](HANDLE& h, std::atomic<bool>& running, std::atomic<DWORD>& tidAtomic) {
        if (!h) return;
        const DWORD tid = tidAtomic.load(std::memory_order_acquire);
        if (tid != 0 && tid == curTid) return;
        if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
            CloseHandle(h);
            h = nullptr;
            running.store(false, std::memory_order_release);
            tidAtomic.store(0, std::memory_order_release);
        }
    };
    reap(m_pipeThread, m_pipeThreadRunning, m_pipeThreadId);
    reap(m_workerThread, m_workerRunning, m_workerThreadId);
    reap(m_encThread, m_encThreadRunning, m_encThreadId);
}

bool CaptureManager::HasActiveLifecycleWorkLocked() const {
    return m_sessionActivateInFlight.load(std::memory_order_seq_cst) ||
           m_detAudioBeginInFlight.load(std::memory_order_seq_cst) ||
           m_workerRunning.load(std::memory_order_seq_cst) ||
           m_encThreadRunning.load(std::memory_order_seq_cst) ||
           m_pipeThreadRunning.load(std::memory_order_seq_cst);
}

bool CaptureManager::RestoreWindowSessionWithTakeover(uint64_t sid, bool* outUsedTakeover) {
    const auto ut = m_gtController.ConsumeUserDisplayTakeover(sid);
    const WindowRestoreOverride ovr{ ut.active, ut.resX, ut.resY, ut.mode };
    const bool ok = m_windowSession.EndSession(ut.active ? &ovr : nullptr);
    if (outUsedTakeover) {
        *outUsedTakeover = ut.active || m_windowSession.GetSnapshot().usedUserTakeover;
    }
    return ok;
}

void CaptureManager::CompleteDeferredShutdown() {
    std::lock_guard lock(m_lifecycle);
    if (!m_shuttingDown.load(std::memory_order_acquire) ||
        !m_deferredShutdownCleanupPending.load(std::memory_order_acquire))
    {
        return;
    }
    ReapExitedThreadsLocked();
    if (HasActiveLifecycleWorkLocked()) {
        return;
    }
    if (m_audioRecorder.IsActive() && !m_audioRecorder.Stop(3000)) {
        return;
    }
    m_deferredShutdownCleanupPending.store(false, std::memory_order_release);
    FinalizeShutdownResourcesLocked();
}

void CaptureManager::FinalizeShutdownResourcesLocked() {
    // 2. Wait for all active hook callbacks to exit (`m_activeHookCalls == 0`) BEFORE touching backends (`Safety #5`)!
    for (int i = 0; i < 400 && m_activeHookCalls.load(std::memory_order_seq_cst) != 0; ++i) {
        Sleep(5);
    }
    if (m_activeHookCalls.load(std::memory_order_seq_cst) != 0) {
        m_windowSession.DisarmSizeLock();
        m_windowSession.SetDeferCrossThreadEndSession(false);
        m_windowGuard.DisarmStickyBottom();
        BackgroundInputGuard::Instance().SetSessionUnfocusedGuard(false);
        BackgroundInputGuard::Instance().SetUnfocusedGuard(false);
        BackgroundInputGuard::Instance().SetActive(false);
        return;
    }

    const uint32_t probeDrainMs = m_shutdownProbeDrainTimeoutMs.load(std::memory_order_acquire);
    const bool probeDrained = EarlyObserver::Instance().ShutdownAndBypass(probeDrainMs);
    DeterministicAudioManager::Instance().ShutdownAll(2000);
    m_hooksInstalled.store(false, std::memory_order_release);
    m_postInitLateFallbackDone.store(false, std::memory_order_release);
    m_lateFallbackRetryNeeded.store(false, std::memory_order_release);
    if (!probeDrained) {
        AcquireSRWLockExclusive(&m_ctrlLock);
        m_hookDiag = "shutdown_late_probe_still_draining";
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }
    if (!m_gtController.HasSavedOrDeferredState()) {
        m_gtController.ResetAllState();
    }
    if (!m_camSeqController.HasPendingOrDeferredUndo()) {
        m_camSeqController.ResetAllState();
    }

    AcquireSRWLockExclusive(&m_ctrlLock);
    m_prewarmHint = PrewarmSwapChainHint{};
    ResetSourceStabilityLocked();
    m_lastObservedScIdentity = nullptr;
    m_lastObservedHwnd = nullptr;
    m_deferredActivationCleanupSid = 0;
    m_liveRhi.store(0);
    m_liveWidth.store(0);
    m_liveHeight.store(0);
    m_liveFormat.store(DXGI_FORMAT_UNKNOWN);
    m_liveColorSpace.store(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    m_liveColorSpaceExplicit.store(false);
    m_lastPresentQpcUs = 0;
    m_livePresentFps.store(0.0);
    m_lastPrimaryPresentTid.store(0);
    ReleaseSRWLockExclusive(&m_ctrlLock);

    (void)RestoreWindowSessionWithTakeover(m_sessionId.load(std::memory_order_acquire));
    m_windowSession.SetDeferCrossThreadEndSession(false);
    m_windowGuard.DisarmStickyBottom();
    BackgroundInputGuard::Instance().Shutdown();
    m_d3d12.Shutdown();
    m_d3d11.Shutdown();
    InvalidateCachedVramAdapter();
    {
        std::lock_guard budgetLock(m_statusBudgetMu);
        m_statusBudgetUntil = 0;
    }
    m_encoder.Stop(3000);

    m_workerWakeEvtAtomic.store(nullptr, std::memory_order_release);
    if (m_cancelEvt)  { CloseHandle(m_cancelEvt);  m_cancelEvt  = nullptr; }
    if (m_verdictEvt) { CloseHandle(m_verdictEvt); m_verdictEvt = nullptr; }
    if (m_sessionStopEvt){ CloseHandle(m_sessionStopEvt);m_sessionStopEvt= nullptr; }
    if (m_presentTickAckEvt) { CloseHandle(m_presentTickAckEvt); m_presentTickAckEvt = nullptr; }
    if (m_shutdownEvt)   { CloseHandle(m_shutdownEvt);   m_shutdownEvt   = nullptr; }
    if (m_workerWakeEvt) { CloseHandle(m_workerWakeEvt); m_workerWakeEvt = nullptr; }
    if (m_encWakeEvt)    { CloseHandle(m_encWakeEvt);    m_encWakeEvt    = nullptr; }
    if (m_encSpaceEvt)   { CloseHandle(m_encSpaceEvt);   m_encSpaceEvt   = nullptr; }
    if (m_gtRestoreQueuedEvt) { CloseHandle(m_gtRestoreQueuedEvt); m_gtRestoreQueuedEvt = nullptr; }
    if (m_activateDoneEvt)    { CloseHandle(m_activateDoneEvt);    m_activateDoneEvt    = nullptr; }
    if (m_doneEvt)       { CloseHandle(m_doneEvt);       m_doneEvt       = nullptr; }
    if (m_pipeThread)   { CloseHandle(m_pipeThread);   m_pipeThread   = nullptr; }
    if (m_workerThread) { CloseHandle(m_workerThread); m_workerThread = nullptr; }
    if (m_encThread)    { CloseHandle(m_encThread);    m_encThread    = nullptr; }
    m_pipeThreadId.store(0, std::memory_order_release);
    m_workerThreadId.store(0, std::memory_order_release);
    m_encThreadId.store(0, std::memory_order_release);
    m_modUnloading.store(false, std::memory_order_release);
    m_shuttingDown.store(false, std::memory_order_release);
    m_initialized.store(false);
}

void CaptureManager::OnSwapChainCreated(IDXGISwapChain* sc, IUnknown* pDevice) {
    // A new secondary chain must not unpublish a recording's bound primary.
    const auto st = m_state.load(std::memory_order_acquire);
    IUnknown* bound = m_sessionScIdentity.load(std::memory_order_acquire);
    if ((st != SessionState::Recording && st != SessionState::Draining) || !bound ||
        CanonicalUnk(D3D12Backend::UnwrapSwapChain(sc).Get()) == bound) {
        m_lastObservedScIdentity = nullptr; // Recycled COM address.
        m_liveColorSpaceExplicit.store(false, std::memory_order_release);
        AcquireSRWLockExclusive(&m_ctrlLock);
        ResetSourceStabilityLocked();
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }
    m_d3d12.RegisterSwapChainQueue(sc, pDevice);
}

void CaptureManager::OnExecuteCommandLists(
    ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, PFN_ExecuteCommandLists origExec)
{
    m_d3d12.NotifyExecuteCommandLists(queue, count, lists, origExec);
}

HRESULT CaptureManager::OnQueueSignal(
    ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, const void* callerRetAddr, PFN_QueueSignal origSig)
{
    const HRESULT hr = origSig ? origSig(queue, fence, value) : E_FAIL;
    if (SUCCEEDED(hr)) {
        m_d3d12.RecordDxgiPresentQueueWitness(queue, callerRetAddr);
    }
    return hr;
}

HRESULT CaptureManager::OnSetColorSpace1(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE colorSpace, PFN_SetColorSpace1 origSetCs1) {
    HRESULT hr = origSetCs1 ? origSetCs1(sc, colorSpace) : E_FAIL;
    if (SUCCEEDED(hr) && sc) {
        m_d3d12.SetSwapChainColorSpace(sc, colorSpace);
        m_d3d11.SetSwapChainColorSpace(sc, colorSpace);
        auto nativeSc = D3D12Backend::UnwrapSwapChain(sc);
        IUnknown* id = CanonicalUnk(nativeSc.Get());
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (id && id == m_lastObservedScIdentity.load(std::memory_order_acquire)) {
            m_liveColorSpace.store(static_cast<int>(colorSpace), std::memory_order_relaxed);
            m_liveColorSpaceExplicit.store(true, std::memory_order_release);
            m_prewarmHint.colorSpace = colorSpace;
            m_prewarmHint.colorSpaceExplicit = true;
        }
        if (id && id == m_sourceStableScId && (m_sourceStableCs != colorSpace || !m_sourceStableCsExplicit)) {
            ResetSourceStabilityLocked();
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }
    return hr;
}

HRESULT CaptureManager::OnResizeBuffers(
    IDXGISwapChain* sc, UINT bufCount, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags, PFN_ResizeBuffers origResize)
{
    if (!m_d3d12.OnBeforeResizeBuffers(sc)) {
        m_d3d12.OnAfterResizeBuffers(sc, DXGI_ERROR_WAS_STILL_DRAWING);
        return DXGI_ERROR_WAS_STILL_DRAWING;
    }
    m_d3d11.OnBeforeResizeBuffers();
    HRESULT hr = origResize ? origResize(sc, bufCount, w, h, fmt, flags) : E_FAIL;
    m_d3d12.OnAfterResizeBuffers(sc, hr);
    m_d3d11.OnAfterResizeBuffers();
    if (SUCCEEDED(hr) && sc) {
        auto nativeSc = D3D12Backend::UnwrapSwapChain(sc);
        IUnknown* id = CanonicalUnk(nativeSc.Get());
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (id && (id == m_sourceStableScId || m_sourceStableScId == nullptr)) {
            ResetSourceStabilityLocked();
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }
    if (m_windowGuard.IsStickyBottomActive()) {
        m_stickyWindowCheckPending.store(true, std::memory_order_release);
        WakeWorker();
    }
    return hr;
}

HRESULT CaptureManager::OnResizeBuffers1(
    IDXGISwapChain* sc, UINT bufCount, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags,
    const UINT* nodeMask, IUnknown* const* ppQueues, PFN_ResizeBuffers1 origResize1)
{
    if (!m_d3d12.OnBeforeResizeBuffers(sc)) {
        m_d3d12.OnAfterResizeBuffers(sc, DXGI_ERROR_WAS_STILL_DRAWING);
        return DXGI_ERROR_WAS_STILL_DRAWING;
    }
    m_d3d11.OnBeforeResizeBuffers();
    HRESULT hr = origResize1 ? origResize1(static_cast<IDXGISwapChain3*>(sc), bufCount, w, h, fmt, flags, nodeMask, ppQueues) : E_FAIL;
    if (SUCCEEDED(hr) && ppQueues) {
        m_d3d12.UpdateResizeBuffers1Queues(sc, bufCount, nodeMask, ppQueues);
    }
    m_d3d12.OnAfterResizeBuffers(sc, hr, ppQueues != nullptr);
    m_d3d11.OnAfterResizeBuffers();
    if (SUCCEEDED(hr) && sc) {
        auto nativeSc = D3D12Backend::UnwrapSwapChain(sc);
        IUnknown* id = CanonicalUnk(nativeSc.Get());
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (id && (id == m_sourceStableScId || m_sourceStableScId == nullptr)) {
            ResetSourceStabilityLocked();
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }
    if (m_windowGuard.IsStickyBottomActive()) {
        m_stickyWindowCheckPending.store(true, std::memory_order_release);
        WakeWorker();
    }
    return hr;
}

void CaptureManager::NotifyGameTick() {
    m_lastGameTickQpcUs.store(NowQpcUs(), std::memory_order_release);

    // Bounded zero-deadlock GT<->RHI catch-up gate (Layer 1 for UE 5.4 `r.VSync=0` where
    // `FRenderCommandFence::BeginFence(true)` falls back to a RenderThread-only fence):
    // >99.8% of normal frames pass without waiting or entering the kernel.
    if (m_state.load(std::memory_order_acquire) == SessionState::Recording &&
        m_activePacingModeAtomic.load(std::memory_order_acquire) == static_cast<int>(PacingMode::OnePerGameTick) &&
        !m_pacingDegradedAtomic.load(std::memory_order_acquire) &&
        m_hasCommittedTickAnchorAtomic.load(std::memory_order_acquire) &&
        !m_stopRequested.load(std::memory_order_acquire) &&
        !m_shuttingDown.load(std::memory_order_acquire) &&
        !m_modUnloading.load(std::memory_order_acquire) &&
        !m_bridgeSealingAtomic.load(std::memory_order_acquire) &&
        m_gtBridgeActive.load(std::memory_order_acquire))
    {
        const DWORD presTid = m_lastPrimaryPresentTid.load(std::memory_order_relaxed);
        if (presTid != 0 && presTid != GetCurrentThreadId() && m_presentTickAckEvt) {
            const uint64_t curSeq   = m_gameTickSeq.load(std::memory_order_acquire);
            const uint64_t startSid = m_sessionId.load(std::memory_order_acquire);
            if (m_lastHandledPresentTickAtomic.load(std::memory_order_acquire) < curSeq) {
                HANDLE waits[4]{};
                DWORD waitCount = 0;
                waits[waitCount++] = m_presentTickAckEvt;
                if (m_sessionStopEvt) waits[waitCount++] = m_sessionStopEvt;
                if (m_cancelEvt)      waits[waitCount++] = m_cancelEvt;
                if (m_shutdownEvt)    waits[waitCount++] = m_shutdownEvt;

                const uint64_t stallMs  = m_activeStallTimeoutMsAtomic.load(std::memory_order_relaxed);
                const uint64_t budgetMs = std::min<uint64_t>(350ull, std::max<uint64_t>(40ull, stallMs / 2ull));
                const uint64_t waitStartUs = NowQpcUs();
                const uint64_t deadlineUs  = waitStartUs + budgetMs * 1000ull;

                auto isStillRecording = [&]() -> bool {
                    return m_state.load(std::memory_order_acquire) == SessionState::Recording &&
                           m_sessionId.load(std::memory_order_acquire) == startSid &&
                           m_activePacingModeAtomic.load(std::memory_order_acquire) == static_cast<int>(PacingMode::OnePerGameTick) &&
                           !m_pacingDegradedAtomic.load(std::memory_order_acquire) &&
                           m_hasCommittedTickAnchorAtomic.load(std::memory_order_acquire) &&
                           !m_stopRequested.load(std::memory_order_acquire) &&
                           !m_shuttingDown.load(std::memory_order_acquire) &&
                           !m_modUnloading.load(std::memory_order_acquire) &&
                           !m_bridgeSealingAtomic.load(std::memory_order_acquire) &&
                           m_gtBridgeActive.load(std::memory_order_acquire);
                };

                while (isStillRecording() &&
                       m_lastHandledPresentTickAtomic.load(std::memory_order_acquire) < curSeq)
                {
                    const uint64_t nowLoopUs = NowQpcUs();
                    if (nowLoopUs >= deadlineUs) break;
                    const uint64_t remUs = deadlineUs - nowLoopUs;
                    const DWORD sliceMs  = static_cast<DWORD>(std::min<uint64_t>(10ull, (remUs + 999ull) / 1000ull));
                    const DWORD w = WaitForMultipleObjects(waitCount, waits, FALSE, sliceMs > 0 ? sliceMs : 1u);
                    if (w != WAIT_OBJECT_0 && w != WAIT_TIMEOUT) {
                        break;
                    }
                }

                const uint64_t waitEndUs = NowQpcUs();
                const uint64_t waitedUs  = (waitEndUs >= waitStartUs) ? (waitEndUs - waitStartUs) : 0ull;
                m_gtRhiSyncWaits.fetch_add(1, std::memory_order_relaxed);
                m_gtRhiSyncWaitTotalUs.fetch_add(waitedUs, std::memory_order_relaxed);
                uint64_t prevMax = m_gtRhiSyncWaitMaxUs.load(std::memory_order_relaxed);
                while (waitedUs > prevMax &&
                       !m_gtRhiSyncWaitMaxUs.compare_exchange_weak(prevMax, waitedUs, std::memory_order_relaxed)) {}
                if (isStillRecording() &&
                    m_lastHandledPresentTickAtomic.load(std::memory_order_acquire) < curSeq)
                {
                    m_gtRhiSyncWaitTimeouts.fetch_add(1, std::memory_order_relaxed);
                }
                m_lastGameTickQpcUs.store(NowQpcUs(), std::memory_order_release);
            }
        }
    }

    m_gameTickSeq.fetch_add(1, std::memory_order_acq_rel);
}

void CaptureManager::EnqueueGtWorkItem(GtWorkItem::Action action, uint64_t sessionId, const std::string& optionsJson) {
    GtWorkItem item{};
    item.action      = action;
    item.sessionId   = sessionId;
    item.worldGen    = m_gtController.GetCurrentWorldGeneration();
    item.optionsJson = optionsJson;
    m_gtController.EnqueueWork(std::move(item));
}

LiveCaptureStatusSnapshot CaptureManager::QueryLiveStatusSnapshot() {
    LiveCaptureStatusSnapshot snap{};
    snap.sessionId           = m_sessionId.load(std::memory_order_acquire);
    snap.state               = SessionStateName(m_state.load(std::memory_order_acquire));
    snap.swapchainWidth      = m_liveWidth.load(std::memory_order_relaxed);
    snap.swapchainHeight     = m_liveHeight.load(std::memory_order_relaxed);
    snap.swapchainFormat     = DxgiFormatName(static_cast<DXGI_FORMAT>(m_liveFormat.load(std::memory_order_relaxed)));
    snap.swapchainColorSpace = m_liveColorSpace.load(std::memory_order_relaxed);
    snap.swapchainColorSpaceExplicit = m_liveColorSpaceExplicit.load(std::memory_order_acquire);

    const int rhi = m_liveRhi.load(std::memory_order_acquire);
    RuntimeGpuCapabilities caps{};
    bool hasCaps = false;
    if (rhi == 12 && m_d3d12.HasCapabilities()) {
        caps = m_d3d12.GetCapabilities();
        hasCaps = true;
    } else if (rhi == 11 && m_d3d11.HasCapabilities()) {
        caps = m_d3d11.GetCapabilities();
        hasCaps = true;
    }
    if (hasCaps) {
        uint64_t liveBudget = 0, liveUsage = 0;
        if (QueryLiveVramBudget(caps.adapterLuid, liveBudget, liveUsage)) {
            caps.vramBudgetBytes = liveBudget;
            caps.vramUsageBytes  = liveUsage;
        }
        snap.hw10Bit       = caps.supports10Bit;
        snap.uavBgra8      = caps.uavStoreBgra8;
        snap.vramMib       = static_cast<double>(caps.dedicatedVramBytes) / (1024.0 * 1024.0);
        snap.vramBudgetMib = static_cast<double>(caps.vramBudgetBytes) / (1024.0 * 1024.0);
        snap.vramUsageMib  = static_cast<double>(caps.vramUsageBytes) / (1024.0 * 1024.0);
    }
    return snap;
}

void CaptureManager::RecordPresentCostSample(uint64_t costUs) noexcept {
    uint32_t bin = 0;
    if (costUs >= 16u) {
        uint32_t exp = 4;
        uint64_t v = costUs >> 4;
        while (v > 1u && exp < 34u) {
            v >>= 1;
            ++exp;
        }
        const uint32_t sub = static_cast<uint32_t>((costUs >> (exp - 1u)) & 1u);
        bin = 1u + (exp - 4u) * 2u + sub;
        if (bin >= kPresentCostHistogramBins) bin = kPresentCostHistogramBins - 1u;
    }
    m_presentCostBins[bin].fetch_add(1u, std::memory_order_relaxed);
}

uint64_t CaptureManager::ComputePresentCostPercentileUs(uint32_t pct) const noexcept {
    uint64_t total = 0;
    uint32_t counts[kPresentCostHistogramBins]{};
#pragma loop(no_vector)
    for (uint32_t i = 0; i < kPresentCostHistogramBins; ++i) {
        counts[i] = m_presentCostBins[i].load(std::memory_order_relaxed);
        total += counts[i];
    }
    if (total == 0) return 0;
    const uint64_t target = std::max<uint64_t>(1u, (total * pct + 99u) / 100u);
    uint64_t accum = 0;
#pragma loop(no_vector)
    for (uint32_t i = 0; i < kPresentCostHistogramBins; ++i) {
        accum += counts[i];
        if (accum >= target) {
            if (i == 0) return 15u;
            const uint32_t exp = 4u + (i - 1u) / 2u;
            const uint32_t sub = (i - 1u) & 1u;
            return ((uint64_t(3u + sub) << (exp - 1u)) - 1u);
        }
    }
    return m_submitCostMaxUs.load(std::memory_order_relaxed);
}

void CaptureManager::MarkRecordingArmedLocked() noexcept {
    m_enteredRecordingThisSession = true;
    m_recordingGen.fetch_add(1u, std::memory_order_acq_rel);
    uint64_t expected = 0;
    m_recordingArmedQpcUs.compare_exchange_strong(expected, NowQpcUs(), std::memory_order_release);
}

void CaptureManager::ResetSourceStabilityLocked() noexcept {
    m_sourceStablePresents   = 0;
    m_sourceStableScId       = nullptr;
    m_sourceStableDev        = nullptr;
    m_sourceStableCsExplicit = false;
}

bool CaptureManager::ApplyEngineAckInternal(
    uint64_t sessionId, bool applied, const std::string& error,
    const std::string& detectedCs, bool allowInlinePrewarm)
{
    bool needActivateDetAudio = false;
    bool lagVerifiedForAudio  = false;
    bool needInlinePrewarm    = false;
    bool needInlineRbProbe    = false;
    int  prewarmRhi           = 0;
    PrewarmSwapChainHint prewarmHintCopy{};
    SessionRequest inlineProbeReq{};
    DXGI_COLOR_SPACE_TYPE inlineEngineCs = static_cast<DXGI_COLOR_SPACE_TYPE>(-1);
    bool current              = false;

    AcquireSRWLockExclusive(&m_ctrlLock);
    current = m_state.load(std::memory_order_acquire) == SessionState::Starting &&
              sessionId == m_sessionId.load(std::memory_order_acquire) &&
              m_gtDeadline.load(std::memory_order_acquire) &&
              GetTickCount64() < m_gtDeadline.load(std::memory_order_acquire);
    if (current) {
        const bool wasHdrProbeOnly = m_hdrProbeOnly.exchange(false, std::memory_order_acq_rel);
        m_gtController.ClearPendingWorkForSession(sessionId);
        if (applied) {
            if (wasHdrProbeOnly && m_needSourceSizeGate) {
                const uint32_t remMs = (m_req.engineAckTimeoutMs > 1000u)
                    ? (m_req.engineAckTimeoutMs - 1000u)
                    : m_req.engineAckTimeoutMs;
                m_gtDeadline.store(GetTickCount64() + remMs, std::memory_order_release);
            }
            if (!detectedCs.empty() && m_req.sourceColorSpaceOverride == static_cast<DXGI_COLOR_SPACE_TYPE>(-1)) {
                DXGI_COLOR_SPACE_TYPE autoCs = static_cast<DXGI_COLOR_SPACE_TYPE>(-1);
                if (detectedCs == "hdr10_pq" || detectedCs == "hdr10" || detectedCs == "pq") {
                    autoCs = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                } else if (detectedCs == "scrgb" || detectedCs == "linear") {
                    autoCs = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
                }
                if (autoCs != static_cast<DXGI_COLOR_SPACE_TYPE>(-1)) {
                    m_sessionEngineDetectedCs = autoCs;
                    m_d3d12.SetSessionEngineColorSpace(autoCs);
                    m_d3d11.SetSessionEngineColorSpace(autoCs);
                }
            }
            m_engineHandshakeDone = true;
            const int ackRhi = (m_liveRhi.load(std::memory_order_acquire) != 0)
                ? m_liveRhi.load(std::memory_order_acquire)
                : m_sessionRhi.load(std::memory_order_relaxed);
            const bool ackAlreadyZc = (ackRhi == 12) ? m_d3d12.IsUsingZeroCopy()
                : (ackRhi == 11 ? m_d3d11.IsUsingZeroCopy() : false);
            const bool wantOffLockZcPrewarm =
                m_req.enableZeroCopy &&
                (m_req.encoder == "auto" || m_req.encoder == "nvenc" || m_req.encoder == "zerocopy") &&
                m_req.skipInitialFrames == 0 && !m_req.triggerOnMotion &&
                m_prewarmHint.canPrewarmEncoder && m_prewarmHint.width >= 64 && m_prewarmHint.height >= 64 &&
                !ackAlreadyZc;
            const bool wantReadbackProbeWarmup =
                !wantOffLockZcPrewarm &&
                (ackRhi == 11 || ackRhi == 12) &&
                m_prewarmHint.width >= 64 && m_prewarmHint.height >= 64 &&
                !ackAlreadyZc;

            if (m_needSourceSizeGate || ((wantOffLockZcPrewarm || wantReadbackProbeWarmup) && !allowInlinePrewarm)) {
                // Two-stage activation (`PERF-11` + `Stage B3`): hand off to WorkerThreadProc to verify
                // source-size stability and/or run off-Present NVENC or readback probe prewarm OUTSIDE `m_ctrlLock`!
                m_pendingOffLockPrewarm      = wantOffLockZcPrewarm;
                m_pendingReadbackProbeWarmup = wantReadbackProbeWarmup;
                if (m_sessionDetAudioUsed) {
                    m_pendingDetAudioLagVer = m_gtController.IsOneFrameThreadLagZeroVerified(sessionId) ||
                                              m_testOneFrameLagVerified.load(std::memory_order_acquire);
                    m_pendingDetAudioArm    = true;
                }
                if (!m_needSourceSizeGate) {
                    m_gtDeadline.store(0, std::memory_order_release);
                }
                m_sourcePhase = m_needSourceSizeGate ? "handshaking" : "prewarming";
            } else {
                m_gtDeadline.store(0, std::memory_order_release);
                if (wantOffLockZcPrewarm || wantReadbackProbeWarmup) {
                    needInlinePrewarm = wantOffLockZcPrewarm;
                    needInlineRbProbe = wantReadbackProbeWarmup || wantOffLockZcPrewarm;
                    prewarmHintCopy   = m_prewarmHint;
                    prewarmRhi        = ackRhi;
                    inlineProbeReq    = m_req;
                    inlineEngineCs    = m_sessionEngineDetectedCs;
                    m_sourcePhase     = "prewarming";
                }
                if (m_sessionDetAudioUsed) {
                    lagVerifiedForAudio = m_gtController.IsOneFrameThreadLagZeroVerified(sessionId) ||
                                          m_testOneFrameLagVerified.load(std::memory_order_acquire);
                    needActivateDetAudio = true;
                } else if (!needInlinePrewarm && !needInlineRbProbe) {
                    m_tickAtStart                    = m_gameTickSeq.load(std::memory_order_acquire);
                    m_lastCapturedTick               = m_tickAtStart;
                    m_hasCapturedTickAnchor          = false;
                    m_hasCommittedPresent            = false;
                    m_hadTickRollbackSinceLastCommit = false;
                    ResetTickSyncForSessionStartLocked();
                    m_lastGameTickQpcUs.store(NowQpcUs(), std::memory_order_release);
                    MarkRecordingArmedLocked();
                    m_state.store(SessionState::Recording, std::memory_order_release);
                }
            }
        } else {
            m_gtDeadline.store(0, std::memory_order_release);
            m_lastError  = "engine_options_failed: " + error;
            m_stopReason = "engine_options_failed";
            m_abortDrain.store(true);
            m_state.store(SessionState::Draining);
            m_stopBoundaryIdx.store(0);
            m_stopRequested.store(true);
            ClearTickSyncActiveLocked();
        }
    }
    ReleaseSRWLockExclusive(&m_ctrlLock);
    if (current && !applied && m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);

    if (needInlinePrewarm || needInlineRbProbe || needActivateDetAudio) {
        // Off-lock NVENC/readback prewarm (`PERF-11`) & virtual WASAPI lockstep arm strictly at `Starting -> Recording`
        // so synchronous `engine_ack` RPC callers enter `Recording` ready immediately upon reply!
        if (needInlinePrewarm) {
            if (prewarmRhi == 12 && prewarmHintCopy.dev12) {
                m_d3d12.PrepareZeroCopyEncoder(prewarmHintCopy);
            } else if (prewarmRhi == 11 && prewarmHintCopy.dev11) {
                m_d3d11.PrepareZeroCopyEncoder(prewarmHintCopy);
            }
        }
        if (needInlineRbProbe && (prewarmRhi == 11 || prewarmRhi == 12) &&
            prewarmHintCopy.width >= 64u && prewarmHintCopy.height >= 64u &&
            !(prewarmRhi == 12 ? m_d3d12.IsUsingZeroCopy() : m_d3d11.IsUsingZeroCopy()) &&
            !m_stopRequested.load(std::memory_order_acquire) &&
            !m_shuttingDown.load(std::memory_order_acquire))
        {
            const RuntimeGpuCapabilities caps = (prewarmRhi == 12 && m_d3d12.HasCapabilities())
                ? m_d3d12.GetCapabilities()
                : (m_d3d11.HasCapabilities() ? m_d3d11.GetCapabilities() : RuntimeGpuCapabilities{});
            uint32_t pw = prewarmHintCopy.width & ~1u;
            uint32_t ph = prewarmHintCopy.height & ~1u;
            if (inlineProbeReq.downscaleFactor == 2) { pw = (pw / 2u) & ~1u; ph = (ph / 2u) & ~1u; }
            if (inlineProbeReq.outputWidth >= 16u && inlineProbeReq.outputHeight >= 16u) {
                pw = inlineProbeReq.outputWidth & ~1u;
                ph = inlineProbeReq.outputHeight & ~1u;
            }
            const DXGI_COLOR_SPACE_TYPE effCs = ResolveEffectiveSourceColorSpace(
                inlineProbeReq.sourceColorSpaceOverride, inlineEngineCs,
                prewarmHintCopy.colorSpace, prewarmHintCopy.colorSpaceExplicit);
            const bool want10 = inlineProbeReq.allow10Bit && (inlineProbeReq.codec != "h264");
            const auto cplan = simd::NegotiateColorPlan(prewarmHintCopy.format, effCs, want10, inlineProbeReq.preserveHdr10Pq);
            EncoderConfig pcfg{};
            pcfg.width             = std::max<uint32_t>(16u, pw);
            pcfg.height            = std::max<uint32_t>(16u, ph);
            pcfg.ffmpegPath        = inlineProbeReq.ffmpegPath;
            pcfg.encoder           = inlineProbeReq.encoder;
            pcfg.codec             = inlineProbeReq.codec;
            pcfg.chroma            = inlineProbeReq.chroma;
            pcfg.qualityMode       = inlineProbeReq.qualityMode;
            pcfg.fps               = inlineProbeReq.fps;
            pcfg.fpsNum            = inlineProbeReq.fpsNum;
            pcfg.fpsDen            = inlineProbeReq.fpsDen;
            pcfg.qp                = inlineProbeReq.qp;
            pcfg.lowVram           = inlineProbeReq.lowVram;
            pcfg.crashSafeMp4      = inlineProbeReq.crashSafeMp4;
            pcfg.faststartMp4      = inlineProbeReq.faststartMp4;
            pcfg.presetOverride    = inlineProbeReq.presetOverride;
            pcfg.rcOverride        = inlineProbeReq.rcOverride;
            pcfg.bitrateKbps       = inlineProbeReq.bitrateKbps;
            pcfg.maxrateKbps       = inlineProbeReq.maxrateKbps;
            pcfg.multipassOverride = inlineProbeReq.multipassOverride;
            pcfg.bframesOverride   = inlineProbeReq.bframesOverride;
            pcfg.spatialAq         = inlineProbeReq.spatialAq;
            pcfg.temporalAq        = inlineProbeReq.temporalAq;
            pcfg.pixFmt            = cplan.output10Bit ? simd::OutputPixFmt::P010LE : simd::OutputPixFmt::NV12;
            pcfg.isHdr10Pq         = cplan.outputYuvSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
            pcfg.realtimeTimeline  = (inlineProbeReq.pacing == PacingMode::RealTimeDecimate);
            pcfg.preferAv1Auto     = caps.supportsAv1;
            pcfg.adapterVendorId   = caps.vendorId;
            pcfg.adapterLuid       = caps.adapterLuid;
            EncoderPipe::WarmupProbeCache(pcfg, m_modRoot, 2500u, &m_stopRequested);
        }
        if (needActivateDetAudio) {
            DeterministicAudioManager::Instance().SetOneFrameThreadLagZeroVerified(sessionId, lagVerifiedForAudio);
            DeterministicAudioManager::Instance().ActivateSessionVirtualization(sessionId);
        }

        AcquireSRWLockExclusive(&m_ctrlLock);
        if (m_state.load(std::memory_order_acquire) == SessionState::Starting &&
            sessionId == m_sessionId.load(std::memory_order_acquire) &&
            !m_stopRequested.load(std::memory_order_acquire) &&
            !m_shuttingDown.load(std::memory_order_acquire) &&
            !m_modUnloading.load(std::memory_order_acquire))
        {
            if (needInlinePrewarm && (prewarmRhi == 11 || prewarmRhi == 12)) {
                const bool zc = (prewarmRhi == 12) ? m_d3d12.IsUsingZeroCopy() : m_d3d11.IsUsingZeroCopy();
                if (zc || !(prewarmRhi == 12 ? m_d3d12.GetZeroCopyFallbackReason() : m_d3d11.GetZeroCopyFallbackReason()).empty()) {
                    LatchBackendMetadataLocked(prewarmRhi, zc);
                }
            }
            m_sourcePhase                    = "idle";
            m_tickAtStart                    = m_gameTickSeq.load(std::memory_order_acquire);
            m_lastCapturedTick               = m_tickAtStart;
            m_hasCapturedTickAnchor          = false;
            m_hasCommittedPresent            = false;
            m_hadTickRollbackSinceLastCommit = false;
            ResetTickSyncForSessionStartLocked();
            m_lastGameTickQpcUs.store(NowQpcUs(), std::memory_order_release);
            MarkRecordingArmedLocked();
            m_state.store(SessionState::Recording, std::memory_order_release);
        } else {
            current = false;
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }

    if (m_workerWakeEvt) SetEvent(m_workerWakeEvt);
    return current;
}

bool CaptureManager::AwaitFrameCommitted(uint64_t sessionId, uint64_t frameIdx, bool harvesting) {
    uint64_t waitBudgetMs = 2000ull;
    AcquireSRWLockShared(&m_ctrlLock);
    if (m_sessionDetAudioUsed && m_sessionId.load(std::memory_order_acquire) == sessionId) {
        // Cover both Stage 2a readiness retry (`BUSY_RETRY`) and Stage 2c lookahead backpressure
        // so valid Provider preloads up to `audio_step_progress_timeout_ms` never drop video frames!
        const uint64_t stepBudget = std::max<uint64_t>(1000ull, m_req.audioStepProgressTimeoutMs);
        waitBudgetMs = std::max<uint64_t>(waitBudgetMs, 2000ull + 2ull * stepBudget);
    }
    ReleaseSRWLockShared(&m_ctrlLock);
    const auto deadline = GetTickCount64() + waitBudgetMs;
    while (!m_shuttingDown.load(std::memory_order_acquire) &&
           !m_abortDrain.load(std::memory_order_acquire) &&
           GetTickCount64() < deadline)
    {
        AcquireSRWLockShared(&m_ctrlLock);
        if (sessionId != m_sessionId.load(std::memory_order_relaxed)) {
            ReleaseSRWLockShared(&m_ctrlLock);
            return false;
        }
        const auto& slot = m_verdictRing[frameIdx % kVerdictRingCap];
        const bool matched = slot.sessionId == sessionId && slot.frameIndex == frameIdx;
        const auto verdict = matched ? slot.verdict :
            (std::binary_search(m_cancelledFrameIndices.begin(), m_cancelledFrameIndices.end(), frameIdx)
                 ? FrameVerdict::Cancelled : FrameVerdict::Committed);
        const bool retire = harvesting && !m_cancelledFrameIndices.empty() &&
                            m_cancelledFrameIndices.front() <= frameIdx;
        ReleaseSRWLockShared(&m_ctrlLock);
        if (verdict == FrameVerdict::Committed || verdict == FrameVerdict::Cancelled) {
            // Both backends drain in source order. A later auto-stop can tighten
            // the boundary only to this slot or a later one. The final wait is
            // not a harvest and must never move the frontier.
            if (retire) {
                AcquireSRWLockExclusive(&m_ctrlLock);
                if (sessionId == m_sessionId.load(std::memory_order_relaxed)) {
                    const auto through = std::min(frameIdx, m_stopBoundaryIdx.load(std::memory_order_acquire));
                    while (!m_cancelledFrameIndices.empty() && m_cancelledFrameIndices.front() <= through) {
                        m_cancelledFrameIndices.pop_front();
                        ++m_retiredCancellationCount;
                    }
                }
                ReleaseSRWLockExclusive(&m_ctrlLock);
            }
            return verdict == FrameVerdict::Committed;
        }
        HANDLE waits[3] = { m_verdictEvt, m_cancelEvt, m_shutdownEvt };
        DWORD w = WaitForMultipleObjects(3, waits, FALSE, 10);
        if (w == WAIT_OBJECT_0 + 1 || w == WAIT_OBJECT_0 + 2) {
            return false;
        }
    }
    return false;
}

void CaptureManager::RequestStopInternal(const char* reason, uint64_t boundarySourceIdx) {
    AcquireSRWLockExclusive(&m_ctrlLock);
    auto state = m_state.load();
    if (state != SessionState::Recording && state != SessionState::Starting && state != SessionState::Draining) {
        ReleaseSRWLockExclusive(&m_ctrlLock);
        return;
    }
    m_state.store(SessionState::Draining);
    const auto registered = m_submittedToRing.load();
    const auto last = registered ? registered - 1 : 0;
    m_stopBoundaryIdx.store(std::min({m_stopBoundaryIdx.load(), boundarySourceIdx, last}));
    if ((m_stopReason == "recording" || m_stopReason == "starting") && reason) {
        m_stopReason = reason;
    }
    m_stopRequested.store(true, std::memory_order_release);
    ClearTickSyncActiveLocked();
    ReleaseSRWLockExclusive(&m_ctrlLock);
    if (m_sessionStopEvt)    SetEvent(m_sessionStopEvt);
    if (m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
    if (m_verdictEvt)        SetEvent(m_verdictEvt);
    if (m_workerWakeEvt)     SetEvent(m_workerWakeEvt);
}

bool CaptureManager::RequestStopMatchingOwner(
    const char*        reason,
    bool               hasExpectedReqId,
    const std::string& expectedReqId,
    bool               hasExpectedSid,
    uint64_t           expectedSid,
    bool               ownerConstraintInvalid,
    uint64_t&          outCurrentSid,
    std::string&       outCurrentReqId,
    SessionState&      outObservedState,
    bool&              outOwnerMatched)
{
    AcquireSRWLockExclusive(&m_ctrlLock);
    const SessionState state = m_state.load(std::memory_order_acquire);
    const uint64_t curSid    = m_sessionId.load(std::memory_order_acquire);
    const std::string curReq = m_req.requestId;
    outCurrentSid            = curSid;
    outCurrentReqId          = curReq;
    outObservedState         = state;
    const bool reqOk         = !hasExpectedReqId || (!expectedReqId.empty() && curReq == expectedReqId);
    const bool sidOk         = !hasExpectedSid || (curSid == expectedSid);
    outOwnerMatched          = !ownerConstraintInvalid && reqOk && sidOk;
    if (!outOwnerMatched) {
        ReleaseSRWLockExclusive(&m_ctrlLock);
        return false;
    }
    if (state != SessionState::Recording && state != SessionState::Starting && state != SessionState::Draining) {
        ReleaseSRWLockExclusive(&m_ctrlLock);
        return false;
    }
    bool needSignalStop = false;
    if (state != SessionState::Draining) {
        if (state == SessionState::Starting) {
            m_gtDeadline.store(0, std::memory_order_release);
        }
        m_state.store(SessionState::Draining, std::memory_order_release);
        const auto registered = m_submittedToRing.load(std::memory_order_acquire);
        const auto last       = registered ? registered - 1 : 0;
        m_stopBoundaryIdx.store(std::min({m_stopBoundaryIdx.load(), UINT64_MAX, last}), std::memory_order_release);
        if ((m_stopReason == "recording" || m_stopReason == "starting") && reason) {
            m_stopReason = reason;
        }
        m_stopRequested.store(true, std::memory_order_release);
        ClearTickSyncActiveLocked();
        needSignalStop = true;
    }
    ReleaseSRWLockExclusive(&m_ctrlLock);
    if (needSignalStop) {
        if (m_sessionStopEvt)    SetEvent(m_sessionStopEvt);
        if (m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
        if (m_verdictEvt)        SetEvent(m_verdictEvt);
        if (m_workerWakeEvt)     SetEvent(m_workerWakeEvt);
    }
    return true;
}

HRESULT CaptureManager::OnPresent(
    IDXGISwapChain* sc,
    UINT syncInterval,
    UINT flags,
    bool isPresent1,
    const DXGI_PRESENT_PARAMETERS* pParams,
    PFN_Present origPres,
    PFN_Present1 origPres1)
{
    auto callOriginal = [&]() -> HRESULT {
        HRESULT hr = isPresent1 && origPres1
            ? origPres1(static_cast<IDXGISwapChain1*>(sc), syncInterval, flags, pParams)
            : (origPres ? origPres(sc, syncInterval, flags) : E_FAIL);
        if (hr == DXGI_STATUS_OCCLUDED) m_occludedPresents.fetch_add(1, std::memory_order_relaxed);
        return hr;
    };

    if (g_inPresentReentryGuard || (flags & DXGI_PRESENT_TEST) != 0 || m_shuttingDown.load(std::memory_order_acquire)) {
        return callOriginal();
    }
    g_inPresentReentryGuard = true;
    AcquireSRWLockExclusive(&m_presentLock);

    Microsoft::WRL::ComPtr<IDXGISwapChain> unwrappedSc = D3D12Backend::UnwrapSwapChain(sc);
    IDXGISwapChain* inspectSc = unwrappedSc ? unwrappedSc.Get() : sc;

    DXGI_SWAP_CHAIN_DESC scDesc{};
    const bool hasDesc = inspectSc && SUCCEEDED(inspectSc->GetDesc(&scDesc));
    const bool isPrimarySized = hasDesc && scDesc.BufferDesc.Width >= 64 && scDesc.BufferDesc.Height >= 64;

    uint64_t nowUs = NowQpcUs();
    IUnknown* scId = isPrimarySized ? CanonicalUnk(inspectSc) : nullptr;

    bool publishObservation = false;
    uint64_t presentSeq = 0;
    if (isPrimarySized) {
        if (m_lastPresentQpcUs != 0 && nowUs > m_lastPresentQpcUs) {
            double instFps = 1000000.0 / static_cast<double>(nowUs - m_lastPresentQpcUs);
            double prevFps = m_livePresentFps.load(std::memory_order_relaxed);
            m_livePresentFps.store((prevFps <= 0.1) ? instFps : (prevFps * 0.85 + instFps * 0.15), std::memory_order_relaxed);
        }
        m_lastPresentQpcUs = nowUs;
        presentSeq = m_totalPresents.fetch_add(1, std::memory_order_relaxed) + 1;

        // Continuously observe per-Present DIRECT queue cadence even while idle (late-attach dual-queue + `Safety #6`),
        // without letting unrelated secondary swapchains overwrite global `queue_proof_mode` during an active session!
        AcquireSRWLockShared(&m_ctrlLock);
        const auto obsSt       = m_state.load(std::memory_order_acquire);
        IUnknown*  activeScId  = m_sessionScIdentity.load(std::memory_order_acquire);
        HWND       targetHwnd  = m_sourceTargetHwnd;
        ReleaseSRWLockShared(&m_ctrlLock);
        const bool wrongStartWin = (obsSt == SessionState::Starting && targetHwnd != nullptr &&
                                    scDesc.OutputWindow != targetHwnd);
        publishObservation = !wrongStartWin &&
                             ((obsSt != SessionState::Recording && obsSt != SessionState::Draining) ||
                              (activeScId == nullptr || activeScId == scId));
        if (publishObservation) {
            m_lastPrimaryPresentTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        }
        m_d3d12.ObservePresentForQueueProof(inspectSc, publishObservation);
    }

    Microsoft::WRL::ComPtr<ID3D12Device> presentDev12;
    IUnknown* presentDevIdentity = nullptr;
    int detectedRhi = 0;
    if (isPrimarySized) {
        Microsoft::WRL::ComPtr<ID3D11Device> d11;
        presentDev12 = D3D12Backend::UnwrapSwapChainD3D12Device(inspectSc);
        if (presentDev12) {
            detectedRhi = 12;
            presentDevIdentity = presentDev12.Get();
        } else if (SUCCEEDED(inspectSc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(d11.GetAddressOf()))) && d11) {
            detectedRhi = 11;
            presentDevIdentity = d11.Get();
        }
        if (publishObservation && detectedRhi) {
            const auto curCs = detectedRhi == 12 ? m_d3d12.GetSwapChainColorSpace(inspectSc)
                                                : m_d3d11.GetSwapChainColorSpace(inspectSc);
            const bool explicitCs = detectedRhi == 12 ? m_d3d12.HasExplicitSwapChainColorSpace(inspectSc)
                                                       : m_d3d11.HasExplicitSwapChainColorSpace(inspectSc);
            bool canPrewarm = detectedRhi == 11;
            if (detectedRhi == 12) {
                canPrewarm = D3D12Backend::IsPrewarmProvenQueueKind(m_d3d12.GetQueueProofKindByIdentity(scId));
            }

            // The refcounted hint pins the last device even if the swap chain is replaced.
            // Only probe a new device. Different chains may share the same adapter and device.
            AcquireSRWLockShared(&m_ctrlLock);
            const bool newDevice = m_prewarmHint.dev12.Get() != presentDev12.Get() ||
                                   m_prewarmHint.dev11.Get() != d11.Get();
            const bool newWindow = scDesc.OutputWindow && m_lastObservedHwnd != scDesc.OutputWindow;
            const bool changed = newDevice || newWindow || m_lastObservedScIdentity.load() != scId ||
                m_liveRhi.load() != detectedRhi || m_prewarmHint.width != scDesc.BufferDesc.Width ||
                m_prewarmHint.height != scDesc.BufferDesc.Height || m_prewarmHint.format != scDesc.BufferDesc.Format ||
                m_prewarmHint.colorSpace != curCs || m_prewarmHint.colorSpaceExplicit != explicitCs ||
                m_liveColorSpaceExplicit.load() != explicitCs ||
                m_prewarmHint.canPrewarmEncoder != canPrewarm;
            ReleaseSRWLockShared(&m_ctrlLock);

            if (changed) {
                if (newDevice) {
                    if (detectedRhi == 12) m_d3d12.ProbeCapabilitiesFromSwapChain(inspectSc);
                    else m_d3d11.ProbeCapabilitiesFromSwapChain(inspectSc);
                }
                const bool hwndChanged = newWindow && IsWindow(scDesc.OutputWindow);
                AcquireSRWLockExclusive(&m_ctrlLock);
                if (newDevice) {
                    m_prewarmHint.dev12 = presentDev12;
                    m_prewarmHint.dev11 = d11;
                    ResetSourceStabilityLocked();
                }
                m_prewarmHint.width              = scDesc.BufferDesc.Width;
                m_prewarmHint.height             = scDesc.BufferDesc.Height;
                m_prewarmHint.format             = scDesc.BufferDesc.Format;
                m_prewarmHint.colorSpace         = curCs;
                m_prewarmHint.colorSpaceExplicit = explicitCs;
                m_prewarmHint.canPrewarmEncoder  = canPrewarm;
                m_liveWidth.store(m_prewarmHint.width, std::memory_order_relaxed);
                m_liveHeight.store(m_prewarmHint.height, std::memory_order_relaxed);
                m_liveFormat.store(static_cast<int>(m_prewarmHint.format), std::memory_order_relaxed);
                m_liveColorSpace.store(static_cast<int>(curCs), std::memory_order_relaxed);
                m_liveColorSpaceExplicit.store(explicitCs, std::memory_order_release);
                m_lastObservedScIdentity.store(scId, std::memory_order_release);
                m_liveRhi.store(detectedRhi, std::memory_order_release);
                if (hwndChanged) m_lastObservedHwnd = scDesc.OutputWindow;
                ReleaseSRWLockExclusive(&m_ctrlLock);
                if (hwndChanged && m_windowGuard.IsStickyBottomActive()) {
                    m_stickyWindowCheckPending.store(true, std::memory_order_release);
                    WakeWorker();
                }
            }
        }
    }

    bool publishedThisPresent  = false;
    bool preSkippedThisPresent = false;
    bool usedGameTick          = false;
    bool tickDeltaExactOne     = false;
    bool detAudioActiveHere    = false;
    uint64_t admittedTick      = 0;
    uint64_t publishedIndex    = 0;
    uint64_t publishedSid      = 0;
    uint64_t preSkipIdx        = 0;
    uint64_t prevCapturedTick  = UINT64_MAX;
    bool     prevHasTickAnchor = false;
    bool     prevHadTickRollback = false;
    uint32_t prevTickStall     = 0;
    uint64_t prevNextRtTarget  = 0;
    DetAudioTickMismatchInfo tickMismatchDiag{};

    // Track consecutive stable Presents on a single SwapChain identity while `Starting` with strict `source_size` (`§2.2`).
    const SessionState enterState = m_state.load(std::memory_order_acquire);
    const uint64_t enterRecGen    = m_recordingGen.load(std::memory_order_acquire);
    if (isPrimarySized && enterState == SessionState::Starting && detectedRhi != 0 && scId != nullptr) {
        bool wakeForStableSource = false;
        const auto proofKind = (detectedRhi == 12)
            ? m_d3d12.GetQueueProofKindByIdentity(scId)
            : D3D12Backend::QueueProofKind::CreationHook;
        const uint64_t liveGen = (detectedRhi == 12) ? m_d3d12.GetSwapChainResizeGeneration(scId)
                                                     : m_d3d11.GetResizeGeneration();
        const auto liveCs = (detectedRhi == 12) ? m_d3d12.GetSwapChainColorSpace(inspectSc)
                                                : m_d3d11.GetSwapChainColorSpace(inspectSc);
        const bool liveCsExplicit = (detectedRhi == 12) ? m_d3d12.HasExplicitSwapChainColorSpace(inspectSc)
                                                        : m_d3d11.HasExplicitSwapChainColorSpace(inspectSc);
        AcquireSRWLockExclusive(&m_ctrlLock);
        const bool winMatches = (m_sourceTargetHwnd == nullptr || scDesc.OutputWindow == m_sourceTargetHwnd);
        if (winMatches && m_state.load(std::memory_order_acquire) == SessionState::Starting && m_needSourceSizeGate &&
            m_req.sourceWidth > 0 && m_req.sourceHeight > 0)
        {
            const bool sizeOk = (scDesc.BufferDesc.Width == m_req.sourceWidth &&
                                 scDesc.BufferDesc.Height == m_req.sourceHeight);
            const bool queueOk = (detectedRhi == 11) ||
                                 D3D12Backend::IsSubmittableQueueProofKind(proofKind, m_req.allowLateQueueHeuristic);
            if (sizeOk && queueOk) {
                if (m_sourceStableScId == scId && m_sourceStableResizeGen == liveGen &&
                    m_sourceStableRhi == detectedRhi && m_sourceStableDev == presentDevIdentity &&
                    m_sourceStableFormat == scDesc.BufferDesc.Format && m_sourceStableCs == liveCs &&
                    m_sourceStableCsExplicit == liveCsExplicit)
                {
                    if (m_sourceStablePresents < 1000u) ++m_sourceStablePresents;
                } else {
                    m_sourceStableScId       = scId;
                    m_sourceStableResizeGen  = liveGen;
                    m_sourceStableRhi        = detectedRhi;
                    m_sourceStableDev        = presentDevIdentity;
                    m_sourceStableFormat     = scDesc.BufferDesc.Format;
                    m_sourceStableCs         = liveCs;
                    m_sourceStableCsExplicit = liveCsExplicit;
                    m_sourceStablePresents   = 1;
                }
                m_sourceResizeGen = liveGen;
                if (m_sourceStablePresents >= 3u) {
                    wakeForStableSource = true;
                }
            } else if (m_sourceStableScId == scId) {
                m_sourceStablePresents  = 0;
                m_sourceStableResizeGen = liveGen;
            }
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
        if (wakeForStableSource && m_workerWakeEvt) SetEvent(m_workerWakeEvt);
    }

    if (isPrimarySized && enterState == SessionState::Recording) {
        bool pacingDegradedThisPresent = false;
        const uint64_t lockReqUs = NowQpcUs();
        AcquireSRWLockExclusive(&m_ctrlLock);
        const uint64_t lockAcqUs = NowQpcUs();
        const uint64_t lockWaitUs = (lockAcqUs >= lockReqUs) ? (lockAcqUs - lockReqUs) : 0;
        if (lockWaitUs > 0) {
            m_ctrlLockWaitSumUs.fetch_add(lockWaitUs, std::memory_order_relaxed);
            uint64_t prevLockMax = m_ctrlLockWaitMaxUs.load(std::memory_order_relaxed);
            while (lockWaitUs > prevLockMax && !m_ctrlLockWaitMaxUs.compare_exchange_weak(prevLockMax, lockWaitUs, std::memory_order_relaxed)) {}
        }
        // Activation-boundary guard (`PERF-11`): never admit a Present that crossed a Starting->Recording edge,
        // and use post-lock QPC so lock contention cannot create artificial Frame-0 PTS gaps.
        bool admit = (m_state.load(std::memory_order_acquire) == SessionState::Recording) &&
                     (m_recordingGen.load(std::memory_order_acquire) == enterRecGen);
        if (admit) nowUs = lockAcqUs;
        if (admit && !m_sessionScIdentity.load(std::memory_order_relaxed)) {
            m_sessionScIdentity.store(scId, std::memory_order_release);
            m_sessionRhi = m_liveRhi.load();
        }
        admit = admit && (m_sessionScIdentity.load(std::memory_order_relaxed) == scId);
        if (admit && !m_req.windowMode.empty() && m_req.windowMode != "keep" && IsIconic(scDesc.OutputWindow))
            ShowWindowAsync(scDesc.OutputWindow, SW_SHOWNOACTIVATE);
        prevCapturedTick    = m_lastCapturedTick;
        prevHasTickAnchor   = m_hasCapturedTickAnchor;
        prevHadTickRollback = m_hadTickRollbackSinceLastCommit;
        prevTickStall       = m_presentsWithoutTickAdv;
        prevNextRtTarget    = m_nextRealTimeTargetUs;
        if (admit && m_req.pacing == PacingMode::OnePerGameTick) {
            const auto tick = m_gameTickSeq.load(std::memory_order_acquire);
            if (m_pendingCancelledTickRetry && tick > m_cancelledTickTarget) {
                // Defer boundary classification to `FinalizeRecordingOnWorker` once `m_stopBoundaryIdx` is final,
                // avoiding premature drop increments when `max_frames` tightens `m_stopBoundaryIdx` asynchronously!
                m_pendingCancelledTickRetry = false;
                if (m_unretriedCancelledFrameIndices.size() < 4096) {
                    m_unretriedCancelledFrameIndices.push_back(m_cancelledTickFrameIdx);
                } else {
                    ++m_unretriedOverflowCount;
                }
            }
            if (tick == m_lastCapturedTick) {
                ++m_presentsWithoutTickAdv;
                const uint64_t lastTickUs = m_lastGameTickQpcUs.load(std::memory_order_acquire);
                const bool wallStalled = (lastTickUs > 0 && nowUs >= lastTickUs &&
                                          (nowUs - lastTickUs) >= static_cast<uint64_t>(m_req.gameTickStallTimeoutMs) * 1000ULL);
                if (m_pacingDegraded || (m_req.allowPresentFallback && (m_presentsWithoutTickAdv >= 180 || wallStalled))) {
                    admit = true;
                    if (!m_pacingDegraded) {
                        m_pacingDegraded = true;
                        m_pacingDegradedAtomic.store(true, std::memory_order_release);
                        pacingDegradedThisPresent = true;
                    }
                    if (m_sessionDetAudioUsed) {
                        DeterministicAudioManager::Instance().SetPacingDegraded(m_sessionId.load(std::memory_order_acquire), true);
                    }
                    if (m_pacingNote.empty()) m_pacingNote = "game_tick_degraded_to_present_opt_in";
                    tickDeltaExactOne = false;
                    tickMismatchDiag.valid      = true;
                    tickMismatchDiag.presentSeq = presentSeq;
                    tickMismatchDiag.prevTick   = prevCapturedTick;
                    tickMismatchDiag.tick       = tick;
                    tickMismatchDiag.tickDelta  = 0;
                    tickMismatchDiag.qpcUs      = nowUs;
                    tickMismatchDiag.stage      = !prevHasTickAnchor ? "frame0_anchor"
                                                : (prevHadTickRollback ? "post_rollback" : "mid_session");
                } else {
                    admit = false;
                    if (wallStalled || m_presentsWithoutTickAdv >= 180) {
                        if (m_pacingNote.empty()) m_pacingNote = "game_tick_stalled_no_ticks";
                    }
                }
            } else {
                // First-frame tick anchor contract: before any real delivered video frame has been anchored
                // (`!prevHasTickAnchor`), `m_lastCapturedTick` holds only the pre-recording ACK/start snapshot
                // (`m_tickAtStart`) or a pre-skipped frame tick to filter duplicate-tick presents. Under 4K 100% GPU
                // load (or after skip_initial_frames + pre-first-frame D3D12 warmup rollback), GT may advance 2+
                // ticks before the first delivered frame commits; establishing the session anchor on that first
                // delivered frame is NOT mid-session multi-tick coalescing!
                if (!prevHasTickAnchor) {
                    tickDeltaExactOne = true;
                } else {
                    tickDeltaExactOne = (prevCapturedTick != UINT64_MAX && tick == prevCapturedTick + 1);
                }
                if (!tickDeltaExactOne) {
                    tickMismatchDiag.valid      = true;
                    tickMismatchDiag.presentSeq = presentSeq;
                    tickMismatchDiag.prevTick   = prevCapturedTick;
                    tickMismatchDiag.tick       = tick;
                    tickMismatchDiag.tickDelta  = (prevCapturedTick == UINT64_MAX)
                        ? 0
                        : static_cast<int64_t>(tick) - static_cast<int64_t>(prevCapturedTick);
                    tickMismatchDiag.qpcUs      = nowUs;
                    tickMismatchDiag.stage      = prevHadTickRollback ? "post_rollback" : "mid_session";
                }
                m_lastCapturedTick       = tick;
                m_presentsWithoutTickAdv = 0;
                usedGameTick = true;
                admittedTick = tick;
            }
        } else if (admit && m_req.pacing == PacingMode::RealTimeDecimate) {
            admit = !m_nextRealTimeTargetUs || nowUs + 1500 >= m_nextRealTimeTargetUs;
            if (admit) {
                uint32_t fn = m_req.fpsNum, fd = m_req.fpsDen;
                if (fn == 0u || fd == 0u) NormalizeFpsToRational(m_req.fps, fn, fd);
                const auto step = std::max<uint64_t>(1ULL, (1000000ULL * static_cast<uint64_t>(fd)) / static_cast<uint64_t>(fn));
                m_nextRealTimeTargetUs = m_nextRealTimeTargetUs ? std::max(nowUs, m_nextRealTimeTargetUs + step) : nowUs + step;
            }
        }
        const auto sid = m_sessionId.load();
        detAudioActiveHere = m_sessionDetAudioUsed;
        // Pre-skip deterministic `skipInitialFrames` BEFORE locking Zero-Copy / Semi-Planar canvas & colorspace (`P1 #5` + `Perf #B`)!
        if (admit && m_req.skipInitialFrames > 0 && !m_req.triggerOnMotion && m_preSkippedPresents < m_req.skipInitialFrames) {
            preSkipIdx = m_preSkippedPresents;
            ++m_preSkippedPresents;
            m_submittedToRing.fetch_add(1, std::memory_order_acq_rel);
            m_excludedFrames.fetch_add(1, std::memory_order_acq_rel);
            m_lastSubmitQpcUs.store(nowUs, std::memory_order_release);
            preSkippedThisPresent = true;
            publishedSid          = sid;
            admit = false;
        }
        const int rhi = m_sessionRhi;
        const bool strict = EffectiveBackpressure();
        const bool hardStrict = m_req.strictNoDrop;
        uint64_t index = 0;
        if (admit) {
            if (usedGameTick) {
                m_hasCapturedTickAnchor = true;
            }
            index = m_submittedToRing.fetch_add(1);
            if (tickMismatchDiag.valid) {
                tickMismatchDiag.frameIndex = index;
            }
            auto& vs = m_verdictRing[index % kVerdictRingCap];
            vs.sessionId  = sid;
            vs.frameIndex = index;
            vs.verdict    = FrameVerdict::Pending;
            m_publishing.store(true);
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
        if (pacingDegradedThisPresent && m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
        if (admit) {
            char error[256]{};
            uint64_t cost = 0;
            bool warming = false;
            const auto qpc = static_cast<int64_t>(nowUs);
            PresentObservation obs{};
            obs.unwrappedSwapChain = inspectSc;
            obs.scIdentity         = scId;
            obs.device12           = presentDev12.Get();
            obs.desc               = scDesc;
            obs.hasDesc            = hasDesc;
            obs.presentSequence    = presentSeq;
            obs.observationQpcUs   = nowUs;
            EnqueueSourceFeedback srcFb{};
            const bool published = rhi == 12 ?
                m_d3d12.EnqueuePresentCopy(inspectSc, index, qpc, strict, m_workerWakeEvt, cost, warming, error, sizeof(error), &obs, &srcFb) :
                rhi == 11 && m_d3d11.EnqueuePresentAndHarvestLagged(inspectSc, index, qpc, strict, m_workerWakeEvt, cost, error, sizeof(error), &srcFb);
            bool fatalSubmitFailure = false;
            bool sourceSizeMismatchStop = false;
            bool signalTickAck      = false;
            AcquireSRWLockExclusive(&m_ctrlLock);
            if (sid == m_sessionId.load()) {
                if (published) {
                    publishedThisPresent = true;
                    publishedIndex       = index;
                    publishedSid         = sid;
                    if (srcFb.srcW > 0 && srcFb.srcH > 0) {
                        if (m_firstSourceW == 0 && m_firstSourceH == 0) {
                            m_firstSourceW = srcFb.srcW;
                            m_firstSourceH = srcFb.srcH;
                        }
                        m_lastSourceW     = srcFb.srcW;
                        m_lastSourceH     = srcFb.srcH;
                        m_sourceActualW   = srcFb.srcW;
                        m_sourceActualH   = srcFb.srcH;
                        m_sourceResizeGen = srcFb.resizeGeneration;
                        if (m_req.outputWidth == 0u && m_req.outputHeight == 0u && m_req.downscaleFactor <= 1 &&
                            m_lockedOutW > 0u && m_lockedOutH > 0u &&
                            ((srcFb.srcW & ~1u) != m_lockedOutW || (srcFb.srcH & ~1u) != m_lockedOutH))
                        {
                            ++m_unexpectedScalingCount;
                        }
                        if (m_sourceSizeMismatchCount == 0) m_sourceSizeVerified = true;
                    }
                    if (rhi == 12) m_sessionQueueProofMode = m_d3d12.GetQueueProofModeByIdentity(scId);
                    if (m_lastAcceptedQpcUs && nowUs > m_lastAcceptedQpcUs) {
                        const double interval = double(nowUs - m_lastAcceptedQpcUs);
                        const double prev = m_boundSubmitFps.load();
                        m_boundSubmitFps.store(1000000.0 / (prev > 0 ? .85 * (1000000.0 / prev) + .15 * interval : interval));
                    }
                    m_lastAcceptedQpcUs = nowUs;
                    m_lastSubmitQpcUs.store(nowUs);
                    m_lastSubmitCostUs.store(cost, std::memory_order_relaxed);
                    m_submitCostSumUs.fetch_add(cost, std::memory_order_relaxed);
                    m_submitCostSamples.fetch_add(1, std::memory_order_relaxed);
                    RecordPresentCostSample(cost);
                    if (cost > m_submitCostMaxUs.load(std::memory_order_relaxed)) {
                        m_submitCostMaxUs.store(cost, std::memory_order_relaxed);
                    }
                } else {
                    auto& vs = m_verdictRing[index % kVerdictRingCap];
                    if (vs.sessionId == sid && vs.frameIndex == index) {
                        vs.verdict = FrameVerdict::Cancelled;
                    }
                    const bool queueRefusal = std::strstr(error, "unproven_swapchain_queue") ||
                                              std::strstr(error, "ambiguous_multi_active_direct_queues");
                    const bool stoppingNow  = (m_state.load(std::memory_order_acquire) != SessionState::Recording) ||
                                              (index > m_stopBoundaryIdx.load(std::memory_order_acquire)) ||
                                              (std::strcmp(error, "session_stopping") == 0);
                    const bool hadDeliveredFrames = (m_acceptedFrames.load(std::memory_order_relaxed) > 0) ||
                                                    (m_harvestedCount.load(std::memory_order_relaxed) > 0) ||
                                                    m_hasCommittedPresent;
                    // Pre-first-frame late-attach warmup is harmless; once frames are being committed/delivered, ANY non-stopping
                    // refusal/warmup/skip MUST be counted in `m_droppedFrames` (zero silent mid-session frame swallowing!).
                    const bool preStartWarmup = (!hadDeliveredFrames && warming);
                    if (srcFb.sourceSizeMismatch && !stoppingNow) {
                        // Strict source-size fail-closed (`PERF-29`): independent of `strict_no_drop`, reject frame & stop!
                        ++m_sourceSizeMismatchCount;
                        m_sourceSizeVerified = false;
                        m_sourcePhase        = "mismatch";
                        m_sourceActualW      = srcFb.srcW;
                        m_sourceActualH      = srcFb.srcH;
                        m_sourceResizeGen    = srcFb.resizeGeneration;
                        if (!m_hasFirstMismatchFrame) {
                            m_hasFirstMismatchFrame = true;
                            m_firstMismatchFrame    = index;
                        }
                        m_submittedToRing.fetch_sub(1);
                        m_lastError  = error[0] ? error : "source_size_mismatch";
                        m_stopReason = "source_size_mismatch";
                        sourceSizeMismatchStop = true;
                        if (usedGameTick) {
                            const uint64_t prevHandled = m_lastHandledPresentTickAtomic.load(std::memory_order_relaxed);
                            if (admittedTick > prevHandled) {
                                m_lastHandledPresentTickAtomic.store(admittedTick, std::memory_order_release);
                            }
                            signalTickAck = true;
                        }
                    } else {
                        if (preStartWarmup || queueRefusal || stoppingNow || !hardStrict) {
                            m_submittedToRing.fetch_sub(1);
                            m_lastCapturedTick       = prevCapturedTick;
                            m_hasCapturedTickAnchor  = prevHasTickAnchor;
                            m_presentsWithoutTickAdv = prevTickStall;
                            m_nextRealTimeTargetUs   = prevNextRtTarget;
                            if (prevHasTickAnchor) {
                                m_hadTickRollbackSinceLastCommit = true;
                            }
                        }
                        if (usedGameTick) {
                            const uint64_t prevHandled = m_lastHandledPresentTickAtomic.load(std::memory_order_relaxed);
                            if (admittedTick > prevHandled) {
                                m_lastHandledPresentTickAtomic.store(admittedTick, std::memory_order_release);
                            }
                            signalTickAck = true;
                        }
                        if (!stoppingNow && (hadDeliveredFrames || (!warming && !queueRefusal))) {
                            m_droppedFrames.fetch_add(1);
                        }
                        if (!preStartWarmup && !stoppingNow &&
                            (hardStrict || EffectiveFailOnDrop() || !hadDeliveredFrames || (error[0] && !queueRefusal)))
                        {
                            if (m_lastError.empty()) m_lastError = error[0] ? error : "backend_frame_submission_failed";
                            if (rhi == 12) m_sessionQueueProofMode = m_d3d12.GetQueueProofModeByIdentity(scId);
                        }
                        fatalSubmitFailure = (!preStartWarmup && !stoppingNow && hardStrict);
                    }
                }
            }
            ReleaseSRWLockExclusive(&m_ctrlLock);
            if (!published && m_verdictEvt) SetEvent(m_verdictEvt);
            if (signalTickAck && m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
            if (sourceSizeMismatchStop) RequestStopInternal("source_size_mismatch");
            else if (fatalSubmitFailure) RequestStopInternal("frame_submission_failed");
            m_publishing.store(false);
        }
    }

    bool armWitness        = false;
    UINT witnessBbIdx      = 0;
    uint64_t witnessScGen  = 0;
    if (isPrimarySized && detectedRhi == 12 && presentDev12) {
        armWitness = m_d3d12.NeedsDxgiPresentWitness(inspectSc, witnessScGen, witnessBbIdx);
    }

    ReleaseSRWLockExclusive(&m_presentLock);

    struct ScopedDxgiPresentWitness {
        D3D12Backend*   backend  = nullptr;
        IDXGISwapChain* sc       = nullptr;
        ID3D12Device*   dev      = nullptr;
        UINT            bbIdx    = 0;
        uint64_t        scGen    = 0;
        HRESULT         hr       = E_FAIL;
        bool            active   = false;
        ScopedDxgiPresentWitness(D3D12Backend* b, IDXGISwapChain* s, ID3D12Device* d, UINT idx, uint64_t gen, bool en)
            : backend(b), sc(s), dev(d), bbIdx(idx), scGen(gen), active(en) {
            if (active) backend->BeginDxgiPresentWitness(dev);
        }
        ~ScopedDxgiPresentWitness() {
            if (active) backend->EndDxgiPresentWitness(sc, dev, bbIdx, scGen, hr);
        }
    };

    HRESULT res = E_FAIL;
    {
        ScopedDxgiPresentWitness witness(&m_d3d12, inspectSc, presentDev12.Get(), witnessBbIdx, witnessScGen, armWitness);
        const bool timeOrigPresent = publishedThisPresent || preSkippedThisPresent;
        const uint64_t origStartUs = timeOrigPresent ? NowQpcUs() : 0;
        res = callOriginal();
        if (timeOrigPresent) {
            const uint64_t origEndUs = NowQpcUs();
            const uint64_t origDur = (origEndUs > origStartUs) ? (origEndUs - origStartUs) : 0;
            m_origPresentSumUs.fetch_add(origDur, std::memory_order_relaxed);
            m_origPresentSamples.fetch_add(1, std::memory_order_relaxed);
            uint64_t prevMax = m_origPresentMaxUs.load(std::memory_order_relaxed);
            while (origDur > prevMax && !m_origPresentMaxUs.compare_exchange_weak(prevMax, origDur, std::memory_order_relaxed)) {}
        }
        witness.hr = res;
    }
    if (res == DXGI_ERROR_DEVICE_REMOVED || res == DXGI_ERROR_DEVICE_RESET) {
        if (publishedThisPresent || preSkippedThisPresent) {
            bool signalTickAck = false;
            AcquireSRWLockExclusive(&m_ctrlLock);
            if (publishedThisPresent) {
                auto& vs = m_verdictRing[publishedIndex % kVerdictRingCap];
                if (vs.sessionId == publishedSid && vs.frameIndex == publishedIndex) {
                    vs.verdict = FrameVerdict::Cancelled;
                }
            }
            if (usedGameTick && publishedSid == m_sessionId.load()) {
                const uint64_t prevHandled = m_lastHandledPresentTickAtomic.load(std::memory_order_relaxed);
                if (admittedTick > prevHandled) {
                    m_lastHandledPresentTickAtomic.store(admittedTick, std::memory_order_release);
                }
                signalTickAck = true;
            }
            ReleaseSRWLockExclusive(&m_ctrlLock);
            if (publishedThisPresent && m_verdictEvt) SetEvent(m_verdictEvt);
            if (signalTickAck && m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
        }
        if (m_state.load(std::memory_order_acquire) == SessionState::Recording) {
            m_abortDrain.store(true, std::memory_order_release);
            RequestStopInternal("present_device_removed");
        }
    } else if (publishedThisPresent) {
        // `P1 #4`: Resolve per-frame `FrameVerdict` ONLY AFTER `origPresent` returns so `WorkerThread` NEVER races ahead
        // of `DXGI_ERROR_WAS_STILL_DRAWING` cancellation!
        // Also advance the deterministic audio step (pure reservation + lock-free propulsion, OUTSIDE `m_presentLock` and
        // `m_ctrlLock`) STRICTLY BEFORE publishing `FrameVerdict::Committed` so `WorkerThread` can never observe Frame 0
        // committed before `candidateIdxToStepOrd` is populated nor finalize the final frame before its step is driven.
        const bool presentRejected = (res == DXGI_ERROR_WAS_STILL_DRAWING || FAILED(res));
        if (!presentRejected && detAudioActiveHere) {
            uint64_t reservedAudioStep = 0;
            if (DeterministicAudioManager::Instance().ReserveCandidateStep(
                    publishedSid, publishedIndex, tickDeltaExactOne, false, reservedAudioStep,
                    tickMismatchDiag.valid ? &tickMismatchDiag : nullptr))
            {
                const uint64_t stepDriveStartUs = NowQpcUs();
                DeterministicAudioManager::Instance().DriveReservedCandidateStep(
                    publishedSid, reservedAudioStep, usedGameTick ? admittedTick : 0, false);

                const uint64_t stepDriveEndUs = NowQpcUs();
                if (stepDriveEndUs > stepDriveStartUs + 50000ull) {
                    AcquireSRWLockShared(&m_ctrlLock);
                    if (publishedSid == m_sessionId.load(std::memory_order_acquire) &&
                        m_lastGameTickQpcUs.load(std::memory_order_acquire) > 0)
                    {
                        m_lastGameTickQpcUs.store(stepDriveEndUs, std::memory_order_release);
                    }
                    ReleaseSRWLockShared(&m_ctrlLock);
                }
            }
        }
        bool signalTickAck = false;
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (publishedSid == m_sessionId.load()) {
            auto& vs = m_verdictRing[publishedIndex % kVerdictRingCap];
            if (vs.sessionId == publishedSid && vs.frameIndex == publishedIndex) {
                vs.verdict = presentRejected ? FrameVerdict::Cancelled : FrameVerdict::Committed;
            }
            if (presentRejected) {
                // Original Present runs outside m_presentLock, so replies may arrive out of order.
                if (m_cancelledFrameIndices.empty() || m_cancelledFrameIndices.back() < publishedIndex) {
                    m_cancelledFrameIndices.push_back(publishedIndex);
                } else {
                    auto at = std::lower_bound(m_cancelledFrameIndices.begin(), m_cancelledFrameIndices.end(), publishedIndex);
                    m_cancelledFrameIndices.insert(at, publishedIndex);
                }
                m_lastCapturedTick       = prevCapturedTick;
                m_hasCapturedTickAnchor  = prevHasTickAnchor;
                m_presentsWithoutTickAdv = prevTickStall;
                m_nextRealTimeTargetUs   = prevNextRtTarget;
                if (prevHasTickAnchor) {
                    m_hadTickRollbackSinceLastCommit = true;
                }
                if (usedGameTick) {
                    const uint64_t prevHandled = m_lastHandledPresentTickAtomic.load(std::memory_order_relaxed);
                    if (admittedTick > prevHandled) {
                        m_lastHandledPresentTickAtomic.store(admittedTick, std::memory_order_release);
                    }
                    signalTickAck = true;
                }
                // Record regardless of whether `m_state` already transitioned to `Draining` during an overlapping manual `stop`,
                // then classify against the final settled `m_stopBoundaryIdx` in `FinalizeRecordingOnWorker`!
                if (m_req.pacing == PacingMode::OnePerGameTick) {
                    if (usedGameTick) {
                        if (!m_pendingCancelledTickRetry) {
                            m_pendingCancelledTickRetry = true;
                            m_cancelledTickTarget       = admittedTick;
                            m_cancelledTickFrameIdx     = publishedIndex;
                        } else if (m_cancelledTickTarget != admittedTick) {
                            if (m_unretriedCancelledFrameIndices.size() < 4096) {
                                m_unretriedCancelledFrameIndices.push_back(m_cancelledTickFrameIdx);
                            } else {
                                ++m_unretriedOverflowCount;
                            }
                            m_cancelledTickTarget   = admittedTick;
                            m_cancelledTickFrameIdx = publishedIndex;
                        }
                        // Same-tick consecutive rejections (`m_cancelledTickTarget == admittedTick`) keep the single
                        // pending retry record for `admittedTick` so a subsequent same-tick success clears all of them!
                    } else {
                        if (m_unretriedCancelledFrameIndices.size() < 4096) {
                            m_unretriedCancelledFrameIndices.push_back(publishedIndex);
                        } else {
                            ++m_unretriedOverflowCount;
                        }
                    }
                }
            } else {
                m_hasCommittedPresent            = true;
                m_hadTickRollbackSinceLastCommit = false;
                if (tickMismatchDiag.valid && m_videoTickDeltaMismatches.fetch_add(1, std::memory_order_relaxed) == 0) {
                    m_firstVideoTickMismatch = tickMismatchDiag;
                    m_firstVideoTickMismatch.frameIndex = publishedIndex;
                }
                if (usedGameTick) {
                    const uint64_t prevHandled = m_lastHandledPresentTickAtomic.load(std::memory_order_relaxed);
                    if (admittedTick > prevHandled) {
                        m_lastHandledPresentTickAtomic.store(admittedTick, std::memory_order_release);
                    }
                    if (m_state.load(std::memory_order_acquire) == SessionState::Recording &&
                        !m_stopRequested.load(std::memory_order_acquire))
                    {
                        m_hasCommittedTickAnchorAtomic.store(true, std::memory_order_release);
                    }
                    signalTickAck = true;
                }
                if (m_pendingCancelledTickRetry && usedGameTick && admittedTick == m_cancelledTickTarget) {
                    m_pendingCancelledTickRetry = false;
                }
            }
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
        if (signalTickAck && m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
        if (m_verdictEvt)    SetEvent(m_verdictEvt);
        if (m_workerWakeEvt) SetEvent(m_workerWakeEvt);
    } else if (preSkippedThisPresent) {
        if (res == DXGI_ERROR_WAS_STILL_DRAWING || FAILED(res)) {
            bool signalTickAck = false;
            AcquireSRWLockExclusive(&m_ctrlLock);
            if (publishedSid == m_sessionId.load()) {
                if (m_preSkippedPresents > 0) --m_preSkippedPresents;
                m_lastCapturedTick       = prevCapturedTick;
                m_hasCapturedTickAnchor  = prevHasTickAnchor;
                m_presentsWithoutTickAdv = prevTickStall;
                m_nextRealTimeTargetUs   = prevNextRtTarget;
                if (prevHasTickAnchor) {
                    m_hadTickRollbackSinceLastCommit = true;
                }
                if (usedGameTick) {
                    const uint64_t prevHandled = m_lastHandledPresentTickAtomic.load(std::memory_order_relaxed);
                    if (admittedTick > prevHandled) {
                        m_lastHandledPresentTickAtomic.store(admittedTick, std::memory_order_release);
                    }
                    signalTickAck = true;
                }
            }
            ReleaseSRWLockExclusive(&m_ctrlLock);
            if (signalTickAck && m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
        } else {
            bool signalTickAck = false;
            AcquireSRWLockExclusive(&m_ctrlLock);
            if (publishedSid == m_sessionId.load()) {
                m_hadTickRollbackSinceLastCommit = false;
                if (usedGameTick) {
                    const uint64_t prevHandled = m_lastHandledPresentTickAtomic.load(std::memory_order_relaxed);
                    if (admittedTick > prevHandled) {
                        m_lastHandledPresentTickAtomic.store(admittedTick, std::memory_order_release);
                    }
                    signalTickAck = true;
                }
            }
            ReleaseSRWLockExclusive(&m_ctrlLock);
            if (signalTickAck && m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
            if (detAudioActiveHere) {
                const uint64_t stepDriveStartUs = NowQpcUs();
                DeterministicAudioManager::Instance().OnCandidateStepAdvanced(
                    publishedSid, preSkipIdx, usedGameTick ? admittedTick : 0, true, true);
                const uint64_t stepDriveEndUs = NowQpcUs();
                if (stepDriveEndUs > stepDriveStartUs + 50000ull) {
                    AcquireSRWLockShared(&m_ctrlLock);
                    if (publishedSid == m_sessionId.load(std::memory_order_acquire) &&
                        m_lastGameTickQpcUs.load(std::memory_order_acquire) > 0)
                    {
                        m_lastGameTickQpcUs.store(stepDriveEndUs, std::memory_order_release);
                    }
                    ReleaseSRWLockShared(&m_ctrlLock);
                }
            }
        }
    }
    g_inPresentReentryGuard = false;
    return res;
}

namespace {

std::string ToLowerAsciiStr(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string ExtractLowerExtUtf8(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    const size_t slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return "";
    std::string ext;
    for (size_t i = dot; i < path.size(); ++i) {
        wchar_t wc = path[i];
        if (wc >= L'A' && wc <= L'Z') wc = static_cast<wchar_t>(wc - L'A' + L'a');
        if (wc < 128) ext.push_back(static_cast<char>(wc));
    }
    return ext;
}

bool ValidateAudioDeliveryAndCodec(
    const std::wstring& outputPath,
    const std::string&  delivery,
    const std::string&  codec,
    std::string&        outErr)
{
    if (delivery != "wav" && delivery != "mux" && delivery != "both") {
        outErr = "invalid_audio_delivery: expected wav, mux, or both";
        return false;
    }
    if (delivery == "wav") {
        return true;
    }
    if (codec.empty()) {
        outErr = "audio_codec_required_for_mux_delivery: specify explicit audio_codec (e.g. alac, flac, pcm_s24le, pcm_f32le, aac)";
        return false;
    }
    const std::string c = ToLowerAsciiStr(codec);
    for (char ch : c) {
        const bool okChar = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
        if (!okChar) {
            outErr = "invalid_audio_codec_characters";
            return false;
        }
    }
    if (c == "copy") {
        outErr = "unsupported_audio_codec_copy_requires_explicit_encode_codec";
        return false;
    }
    const std::string ext = ExtractLowerExtUtf8(outputPath);
    const bool isMp4 = (ext == ".mp4" || ext == ".m4v");
    const bool isMovOrMkv = (ext == ".mov" || ext == ".mkv");
    if (c.rfind("pcm_", 0) == 0) {
        if (isMp4) {
            outErr = "mp4_container_does_not_support_raw_pcm_use_mov_mkv_or_alac_flac_aac";
            return false;
        }
        if (c == "pcm_s16le" || c == "pcm_s24le" || c == "pcm_s32le" || c == "pcm_f32le" || c == "pcm_f64le") {
            return true;
        }
        outErr = "unsupported_pcm_audio_codec: " + codec;
        return false;
    }
    if (c == "alac" || c == "flac" || c == "aac" || c == "opus" || c == "mp3") {
        if (isMp4 || isMovOrMkv || ext.empty()) return true;
    }
    outErr = "unsupported_audio_codec_for_container: " + codec + " (" + ext + ")";
    return false;
}

bool WantsDeterministicAudio(const SessionRequest& req) {
    if (!req.captureAudio) return false;
    const std::string m = ToLowerAsciiStr(req.audioMode);
    if (m == "deterministic") return true;
    if (m == "realtime" || m == "calibration") return false;
    return req.pacing != PacingMode::RealTimeDecimate;
}

std::wstring NormalizeWin32FullPathW(const std::wstring& path) {
    if (path.empty()) return L"";
    DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (needed > 0 && needed < 32768) {
        std::wstring buf(needed, L'\0');
        DWORD written = GetFullPathNameW(path.c_str(), needed, buf.data(), nullptr);
        if (written > 0 && written < needed) {
            buf.resize(written);
            return buf;
        }
    }
    std::wstring fallback = path;
    for (wchar_t& c : fallback) {
        if (c == L'/') c = L'\\';
    }
    return fallback;
}

bool PathsCollideCaseInsensitiveWin32(const std::wstring& a, const std::wstring& b) {
    if (a.empty() || b.empty()) return false;
    const std::wstring na = NormalizeWin32FullPathW(a);
    const std::wstring nb = NormalizeWin32FullPathW(b);
    return !na.empty() && !nb.empty() && (_wcsicmp(na.c_str(), nb.c_str()) == 0);
}

bool HasConflictingSuperRealtimeDilation(const std::string& engineJson, double topSrMult, bool hasTopSrMult, const std::string& topSr) {
    auto isForceSr = [](const std::string& s) {
        const std::string l = ToLowerAsciiStr(s);
        return l == "on" || l == "true" || l == "force";
    };
    if ((hasTopSrMult && topSrMult > 1.0 + 1e-9) || isForceSr(topSr)) return true;
    if (!engineJson.empty()) {
        double mult = 1.0;
        if (ExtractJsonNumber(engineJson, "super_realtime_mult", mult) && mult > 1.0 + 1e-9) return true;
        std::string sr;
        if (ExtractJsonString(engineJson, "super_realtime", sr) && isForceSr(sr)) return true;
    }
    return false;
}

bool RunHiddenProcessCaptureStdout(
    const std::wstring& exePath,
    const std::wstring& cmdLine,
    uint32_t            timeoutMs,
    DWORD&              outExitCode,
    std::string&        outStdout)
{
    outExitCode = 1;
    outStdout.clear();
    SECURITY_ATTRIBUTES sa{};
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRd = nullptr, hWr = nullptr;
    if (!CreatePipe(&hRd, &hWr, &sa, 0)) return false;
    SetHandleInformation(hRd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput  = hWr;
    si.hStdError   = hWr;
    si.hStdInput   = nullptr;

    std::wstring mutableCmd = cmdLine;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        exePath.c_str(),
        mutableCmd.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    CloseHandle(hWr);
    if (!ok) {
        CloseHandle(hRd);
        return false;
    }

    const uint64_t deadline = GetTickCount64() + timeoutMs;
    char buf[1024]{};
    while (true) {
        DWORD avail = 0;
        if (PeekNamedPipe(hRd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD nRead = 0;
            if (ReadFile(hRd, buf, std::min<DWORD>(avail, sizeof(buf)), &nRead, nullptr) && nRead > 0) {
                if (outStdout.size() < 65536) outStdout.append(buf, nRead);
                continue;
            }
        }
        const DWORD wr = WaitForSingleObject(pi.hProcess, 15);
        if (wr == WAIT_OBJECT_0) {
            while (PeekNamedPipe(hRd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                DWORD nRead = 0;
                if (!ReadFile(hRd, buf, std::min<DWORD>(avail, sizeof(buf)), &nRead, nullptr) || nRead == 0) break;
                if (outStdout.size() < 65536) outStdout.append(buf, nRead);
            }
            break;
        }
        if (GetTickCount64() >= deadline) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 1000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            CloseHandle(hRd);
            return false;
        }
    }

    GetExitCodeProcess(pi.hProcess, &outExitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(hRd);
    return true;
}

template <typename LineCb>
bool RunHiddenProcessStreamLines(
    const std::wstring& exePath,
    const std::wstring& cmdLine,
    uint32_t            timeoutMs,
    DWORD&              outExitCode,
    LineCb&&            onLine)
{
    outExitCode = 1;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRd = nullptr, hWr = nullptr;
    if (!CreatePipe(&hRd, &hWr, &sa, 0)) return false;
    SetHandleInformation(hRd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput  = hWr;
    si.hStdError   = hWr;
    si.hStdInput   = nullptr;

    std::wstring mutableCmd = cmdLine;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        exePath.c_str(),
        mutableCmd.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    CloseHandle(hWr);
    if (!ok) {
        CloseHandle(hRd);
        return false;
    }

    std::string pending;
    auto flushLines = [&](bool finalFlush) {
        size_t start = 0;
        while (true) {
            size_t nl = pending.find('\n', start);
            if (nl == std::string::npos) break;
            size_t len = nl - start;
            if (len > 0 && pending[start + len - 1] == '\r') --len;
            onLine(std::string_view(pending.data() + start, len));
            start = nl + 1;
        }
        if (start > 0) pending.erase(0, start);
        if (finalFlush && !pending.empty()) {
            while (!pending.empty() && (pending.back() == '\r' || pending.back() == '\n')) pending.pop_back();
            if (!pending.empty()) onLine(std::string_view(pending));
            pending.clear();
        }
    };

    const uint64_t deadline = GetTickCount64() + timeoutMs;
    char buf[4096]{};
    while (true) {
        DWORD avail = 0;
        if (PeekNamedPipe(hRd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD nRead = 0;
            if (ReadFile(hRd, buf, std::min<DWORD>(avail, sizeof(buf)), &nRead, nullptr) && nRead > 0) {
                pending.append(buf, nRead);
                flushLines(false);
                continue;
            }
        }
        const DWORD wr = WaitForSingleObject(pi.hProcess, 15);
        if (wr == WAIT_OBJECT_0) {
            while (PeekNamedPipe(hRd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                DWORD nRead = 0;
                if (!ReadFile(hRd, buf, std::min<DWORD>(avail, sizeof(buf)), &nRead, nullptr) || nRead == 0) break;
                pending.append(buf, nRead);
                flushLines(false);
            }
            flushLines(true);
            break;
        }
        if (GetTickCount64() >= deadline) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 1000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            CloseHandle(hRd);
            return false;
        }
    }

    GetExitCodeProcess(pi.hProcess, &outExitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(hRd);
    return true;
}

bool ParseFractionI64(const std::string& s, int64_t& outNum, int64_t& outDen) {
    outNum = 0;
    outDen = 1;
    const size_t slash = s.find('/');
    if (slash == std::string::npos) {
        char* endp = nullptr;
        long long v = std::strtoll(s.c_str(), &endp, 10);
        if (endp == s.c_str()) return false;
        outNum = static_cast<int64_t>(v);
        outDen = 1;
        return true;
    }
    char* e1 = nullptr;
    char* e2 = nullptr;
    long long n = std::strtoll(s.c_str(), &e1, 10);
    long long d = std::strtoll(s.c_str() + slash + 1, &e2, 10);
    if (e1 == s.c_str() || e2 == s.c_str() + slash + 1 || d <= 0) return false;
    outNum = static_cast<int64_t>(n);
    outDen = static_cast<int64_t>(d);
    return true;
}

bool ParseSourceSizeWxH(const std::string& raw, uint32_t& outW, uint32_t& outH) {
    outW = 0;
    outH = 0;
    size_t i = 0;
    while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t')) ++i;
    size_t xPos = raw.find_first_of("xX", i);
    if (xPos == std::string::npos || xPos == i || xPos + 1 >= raw.size()) return false;
    char* e1 = nullptr;
    char* e2 = nullptr;
    unsigned long w = std::strtoul(raw.c_str() + i, &e1, 10);
    unsigned long h = std::strtoul(raw.c_str() + xPos + 1, &e2, 10);
    if (e1 != raw.c_str() + xPos || e2 == raw.c_str() + xPos + 1) return false;
    while (e2 && (*e2 == ' ' || *e2 == '\t')) ++e2;
    if (!e2 || *e2 != '\0') return false;
    if (w < 64u || h < 64u || w > 8192u || h > 8192u || (w & 1u) != 0 || (h & 1u) != 0) return false;
    if (static_cast<uint64_t>(w) * h > 8192ULL * 4320ULL) return false;
    outW = static_cast<uint32_t>(w);
    outH = static_cast<uint32_t>(h);
    return true;
}

bool ParseResCmdSpec(const std::string& raw, uint32_t& outW, uint32_t& outH, std::string& outMode) {
    outW = 0;
    outH = 0;
    outMode.clear();
    size_t i = 0;
    while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\r' || raw[i] == '\n')) ++i;
    if (raw.size() >= i + 9 && ToLowerAsciiStr(raw.substr(i, 8)) == "r.setres" &&
        (raw[i + 8] == ' ' || raw[i + 8] == '\t'))
    {
        i += 8;
        while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t')) ++i;
    }
    size_t xPos = raw.find_first_of("xX", i);
    if (xPos == std::string::npos || xPos == i || xPos + 1 >= raw.size()) return false;
    char* e1 = nullptr;
    char* e2 = nullptr;
    unsigned long w = std::strtoul(raw.c_str() + i, &e1, 10);
    unsigned long h = std::strtoul(raw.c_str() + xPos + 1, &e2, 10);
    if (e1 != raw.c_str() + xPos || e2 == raw.c_str() + xPos + 1 || w < 64u || h < 64u) return false;
    outW = static_cast<uint32_t>(w);
    outH = static_cast<uint32_t>(h);
    if (e2) {
        std::string tail(e2);
        while (!tail.empty() && (tail.back() == ' ' || tail.back() == '\t' || tail.back() == '\r' || tail.back() == '\n')) tail.pop_back();
        outMode = ToLowerAsciiStr(tail);
    }
    return true;
}

} // namespace

bool CaptureManager::ValidateStartLocked(const SessionRequest& req, std::string& outErr) {
    if (m_modUnloading.load(std::memory_order_acquire)) { outErr = "mod_unloading"; return false; }
    if (m_startSealed || m_shuttingDown.load()) { outErr = "capture is shutting down"; return false; }
    SessionState cur = m_state.load(std::memory_order_acquire);
    if (cur == SessionState::Starting || cur == SessionState::Recording || cur == SessionState::Draining) {
        outErr = "A recording session is still active or draining; wait for completion first.";
        return false;
    }
    if (req.outputPath.empty()) {
        outErr = "output_path is required.";
        return false;
    }
    if ((req.outputWidth > 0u) != (req.outputHeight > 0u) ||
        (req.outputWidth > 0u && (req.outputWidth < 64u || req.outputHeight < 64u)))
    {
        outErr = "invalid_output_dimensions: output_width and output_height must both be 0 or >= 64.";
        return false;
    }
    if (req.outputWidth > 8192 || req.outputHeight > 8192 ||
        static_cast<uint64_t>(req.outputWidth) * req.outputHeight > 8192ULL * 4320ULL)
    {
        outErr = "Requested output dimensions exceed maximum 8K (8192x4320) safety bound.";
        return false;
    }
    if (req.downscaleFactor != 1 && req.downscaleFactor != 2) {
        outErr = "invalid_downscale_factor: supported values are 1 or 2";
        return false;
    }
    if (!EncoderPipe::IsKnownEncoderName(ToLowerAsciiStr(req.encoder))) {
        outErr = "unsupported_encoder: " + req.encoder;
        return false;
    }
    if (req.sourceWidth != 0 || req.sourceHeight != 0) {
        if (req.sourceWidth < 64 || req.sourceHeight < 64 ||
            req.sourceWidth > 8192 || req.sourceHeight > 8192 ||
            (req.sourceWidth & 1u) != 0 || (req.sourceHeight & 1u) != 0 ||
            static_cast<uint64_t>(req.sourceWidth) * req.sourceHeight > 8192ULL * 4320ULL)
        {
            outErr = "invalid_source_size: source_size must be positive even dimensions within 8192x4320.";
            return false;
        }
    }
    // Pre-check explicit NVENC H.264 >4096 dimensions before touching any window or engine state (`Stage B2` / §5.1).
    {
        uint32_t effEncW = req.outputWidth;
        uint32_t effEncH = req.outputHeight;
        if (effEncW == 0 || effEncH == 0) {
            const uint32_t baseW = req.sourceWidth > 0 ? req.sourceWidth : m_liveWidth.load(std::memory_order_relaxed);
            const uint32_t baseH = req.sourceHeight > 0 ? req.sourceHeight : m_liveHeight.load(std::memory_order_relaxed);
            const uint32_t ds    = (req.downscaleFactor > 1) ? static_cast<uint32_t>(req.downscaleFactor) : 1u;
            effEncW = (baseW / ds) & ~1u;
            effEncH = (baseH / ds) & ~1u;
        }
        const std::string codecLow = ToLowerAsciiStr(req.codec);
        const std::string encLow   = ToLowerAsciiStr(req.encoder);
        const int liveRhi          = m_liveRhi.load(std::memory_order_acquire);
        const uint32_t liveVendor  = (liveRhi == 12) ? m_d3d12.GetAdapterVendorId()
                                   : (liveRhi == 11 ? m_d3d11.GetAdapterVendorId() : 0u);
        if ((effEncW > 4096u || effEncH > 4096u) &&
            (codecLow == "h264" || encLow == "h264_nvenc") &&
            (encLow == "nvenc" || encLow == "h264_nvenc" || encLow == "zerocopy" ||
             (encLow == "auto" && liveVendor == 0x10DEu)))
        {
            outErr = "nvenc_codec_resolution_exceeded: explicit h264 " +
                     std::to_string(effEncW) + "x" + std::to_string(effEncH) +
                     " exceeds NVENC H.264 4096x4096 limit (use hevc or av1)";
            return false;
        }
    }
    const bool wantDetAudio = WantsDeterministicAudio(req);
    if (req.captureAudio) {
        if (!IsSupportedExplicitMixChannels(req.audioMixChannels)) {
            outErr = "unsupported_audio_mix_channels: supported layouts are 1, 2, 4, 6, 8 (or 0 for default 2)";
            return false;
        }
        if (req.pacing == PacingMode::RealTimeDecimate && wantDetAudio) {
            outErr = "unsupported_audio_pacing_combination: deterministic audio requires CFR pacing (game_tick or every_present); use audio_mode=realtime or auto with pacing=realtime";
            return false;
        }
        if (!ValidateAudioDeliveryAndCodec(req.outputPath, req.audioDelivery, req.audioCodec, outErr)) {
            return false;
        }
        const std::wstring effWavPath = req.audioWavPath.empty()
            ? (wantDetAudio ? (req.outputPath + L".master.wav") : (req.outputPath + L".proc_audio.wav"))
            : req.audioWavPath;
        const std::wstring effSidecarPath = req.outputPath + L".audio.json";
        if (PathsCollideCaseInsensitiveWin32(req.outputPath, effWavPath) ||
            PathsCollideCaseInsensitiveWin32(req.outputPath, effSidecarPath) ||
            PathsCollideCaseInsensitiveWin32(effWavPath, effSidecarPath))
        {
            outErr = "audio_output_path_conflicts_with_video_output_path";
            return false;
        }
        if (!wantDetAudio) {
            const std::string maxTierLow = ToLowerAsciiStr(req.audioMaxTier);
            if (req.hasExplicitAudioMaxTier && (maxTierLow == "tier1" || maxTierLow == "tier2")) {
                outErr = "audio_tier_exceeds_max_tier: process_loopback is tier3_wallclock_reference (exceeds " + req.audioMaxTier + ")";
                return false;
            }
            if ((req.audioDelivery == "mux" || req.audioDelivery == "both") && !req.allowUnverifiedAudioMux) {
                outErr = "refused_mux_of_unverified_audio_tier: process_loopback (tier3_wallclock_reference) requires allow_unverified_audio_mux=true";
                return false;
            }
        }
        if (m_audioRecorder.IsActive() || DeterministicAudioManager::Instance().IsSessionActive()) {
            outErr = "An independent audio recording is active";
            return false;
        }
    }

    const bool needEngineHandshakeCheck = HasEffectiveEngineOptionsJson(req.engineCaptureJson);
    const bool needCamSeqHandshake = !req.cameraCtlJson.empty() || !req.sequenceRangesJson.empty();
    if (needCamSeqHandshake) {
        std::string cfgErr;
        if (!CameraSequencerController::ValidateSessionConfigsJson(req.cameraCtlJson, req.sequenceRangesJson, cfgErr)) {
            outErr = cfgErr;
            return false;
        }
    }
    if ((needEngineHandshakeCheck || needCamSeqHandshake) && m_ue4ssHostLoaded.load(std::memory_order_acquire) &&
        m_bridgeLevel.load(std::memory_order_acquire) < 2)
    {
        outErr = "engine_bridge_unavailable_in_host_abi: " + m_bridgeDiag;
        return false;
    }
    if (needCamSeqHandshake && !m_gtBridgeActive.load(std::memory_order_acquire) &&
        !m_allowExternalEngineAckForTest.load(std::memory_order_acquire))
    {
        outErr = "cam_seq_bridge_unavailable: " + m_bridgeDiag;
        return false;
    }
    if (req.pacing == PacingMode::OnePerGameTick && !req.allowPresentFallback &&
        m_ue4ssHostLoaded.load(std::memory_order_acquire) && m_bridgeLevel.load(std::memory_order_acquire) < 2)
    {
        outErr = "game_tick_bridge_unavailable: " + m_bridgeDiag;
        return false;
    }

    if (needEngineHandshakeCheck && !EngineGtController::ValidateOptionsJson(req.engineCaptureJson, &outErr)) {
        if (outErr.empty()) outErr = "invalid_engine_options_json";
        return false;
    }
    return true;
}

bool CaptureManager::StartRecordingLocked(
    const SessionRequest&     req,
    uint64_t&                 outSessionId,
    std::string&              outErr,
    bool&                     outNeedDetAudioBegin,
    DetAudioSessionConfig&    outDetCfg,
    PendingSessionActivation& outActivation)
{
    outNeedDetAudioBegin = false;
    outDetCfg            = DetAudioSessionConfig{};
    outActivation        = PendingSessionActivation{};

    if (!ValidateStartLocked(req, outErr)) return false;
    const bool wantDetAudio = WantsDeterministicAudio(req);
    const bool needCamSeqHandshake = !req.cameraCtlJson.empty() || !req.sequenceRangesJson.empty();
    if (!EncoderPipe::EnsureParentDirs(req.outputPath)) {
        outErr = "Cannot create video output directory"; return false;
    }

    m_encoder.ResetCancellation();
    ResetEvent(m_cancelEvt);
    if (needCamSeqHandshake) {
        // Hold `m_hookArmInFlight` (`WantsPeHooks() == true`) continuously from BEFORE `EnsureCamSeqHooksRegistered()`
        // across synchronous `process_loopback` / async `deterministic_audio` init until `ArmPendingSession`
        // (or rollback), preventing `WorkerThreadProc` idle cleanup from disarming PE/ScriptHooks mid-start!
        m_camSeqController.BeginHookArmScope();
        if (!m_camSeqHookHost.EnsureCamSeqHooksRegistered()) {
            m_camSeqController.EndHookArmScope();
            m_camSeqHookHost.NotifyCamSeqHooksIdleChanged();
            outErr = "cam_seq_hook_registration_failed";
            return false;
        }
    }
    if (m_activateDoneEvt) ResetEvent(m_activateDoneEvt);
    m_sessionActivateInFlight.store(true, std::memory_order_release);
    m_state.store(SessionState::Starting, std::memory_order_release);
    const uint64_t sid = m_sessionId.fetch_add(1, std::memory_order_acq_rel) + 1;
    outSessionId = sid;

    AcquireSRWLockExclusive(&m_encQueueLock);
    for (uint32_t i = 0; i < kEncQueueSlots; ++i) {
        m_encQueue[i].ready       = false;


    }
    m_activeEncQueueSlots = req.lowVram ? 3u : kEncQueueSlots;
    m_encWriteIdx = m_encReadIdx = m_encReadyCount = 0;
    ReleaseSRWLockExclusive(&m_encQueueLock);

    m_req                     = req;
    NormalizeFpsToRational(m_req.fps, m_req.fpsNum, m_req.fpsDen);
    m_lastStartReqId.clear();
    m_lastStartRespJson.clear();
    m_lastStartSessionId      = 0;
    m_lockedOutW              = 0;
    m_lockedOutH              = 0;
    m_lockedPixFmt            = simd::OutputPixFmt::NV12;
    m_encoderOpened           = false;
    m_effectiveChroma         = "420";
    m_chromaFallbackReason.clear();
    m_sessionActiveRingSlots  = 0;
    m_sessionSplitReconfigAttempts   = 0;
    m_sessionSplitReconfigSuccesses  = 0;
    m_sessionSplitReconfigLastStatus = 0;
    m_sessionZeroCopyUsed     = false;
    m_sessionCopyQueueUsed    = false;
    m_sessionSemiPlanarUsed   = false;
    m_sessionAudioUsed        = false;
    m_sessionAudioTempOwned   = false;
    m_sessionDetAudioUsed     = false;
    m_sessionAudioMuxed       = false;
    m_wasStickyBeforeThisSession  = false;
    m_addedStickyThisSession      = false;
    m_touchedWinGuardThisSession  = false;
    m_hadWgSavedBeforeThisSession = false;
    m_hadWgZOrderBeforeThisSession= false;
    m_enteredRecordingThisSession = false;
    m_latchedAudioStats       = AudioCaptureStats{};
    m_latchedDetAudioSummary  = DetAudioSessionSummary{};
    m_sessionZcFallbackReason.clear();
    m_encoderFallbackReason.clear();
    m_sessionQueueProofMode.clear();
    m_activeEncoder.clear();
    m_pacingNote.clear();
    m_pacingDegraded          = false;
    m_lastError.clear();
    m_stopReason              = "recording";
    m_sessionScIdentity.store(nullptr, std::memory_order_release);
    m_sessionRhi              = m_liveRhi.load(std::memory_order_acquire);
    m_sessionStartUs          = NowQpcUs();
    m_sessionEndUs            = 0;
    m_recordingArmedQpcUs.store(0, std::memory_order_relaxed);
    m_firstDeliveredQpcUs.store(0, std::memory_order_relaxed);
    m_secondDeliveredQpcUs.store(0, std::memory_order_relaxed);
    m_lastDeliveredQpcUs.store(0, std::memory_order_relaxed);
    m_first10MaxGapUs.store(0, std::memory_order_relaxed);
    m_first10MaxGapFrame.store(0, std::memory_order_relaxed);
    m_first10GapSamples.store(0, std::memory_order_relaxed);
    m_ctrlLockWaitSumUs.store(0, std::memory_order_relaxed);
    m_ctrlLockWaitMaxUs.store(0, std::memory_order_relaxed);
    m_stopEnterQpcUs.store(0, std::memory_order_relaxed);
    m_drainDoneQpcUs.store(0, std::memory_order_relaxed);
    m_verifyDoneQpcUs.store(0, std::memory_order_relaxed);
    m_deliveryDoneQpcUs.store(0, std::memory_order_relaxed);
    m_sessionMuxQueueHighWatermark = 0;
    m_sessionRingWaitTotalUs  = 0;
    m_sessionRingWaitMaxUs    = 0;
    m_needSourceSizeGate        = false;
    m_needEngineHandshakeActive = false;
    m_engineHandshakeDone       = false;
    m_pendingDetAudioArm        = false;
    m_pendingDetAudioLagVer     = false;
    m_pendingOffLockPrewarm      = false;
    m_pendingReadbackProbeWarmup = false;
    m_sessionEngineDetectedCs    = static_cast<DXGI_COLOR_SPACE_TYPE>(-1);
    m_sourceTargetHwnd           = nullptr;
    m_sourceStableScId           = nullptr;
    m_sourceStableRhi            = 0;
    m_sourceStableDev            = nullptr;
    m_sourceStableFormat         = DXGI_FORMAT_UNKNOWN;
    m_sourceStableCs             = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    m_sourceStableCsExplicit     = false;
    m_sourceStableResizeGen     = 0;
    m_sourceStablePresents      = 0;
    m_sourceActualW             = 0;
    m_sourceActualH             = 0;
    m_firstSourceW              = 0;
    m_firstSourceH              = 0;
    m_lastSourceW               = 0;
    m_lastSourceH               = 0;
    m_sourceResizeGen           = 0;
    m_sourceSizeMismatchCount   = 0;
    m_unexpectedScalingCount    = 0;
    m_hasFirstMismatchFrame     = false;
    m_firstMismatchFrame        = 0;
    m_sourceSizeVerified        = false;
    m_sourcePhase               = (req.sourceWidth > 0 && req.sourceHeight > 0) ? "resizing" : "idle";
    m_latchedWinSessionSnap     = WindowSessionSnapshot{};
    m_hasLatchedWinSessionSnap  = false;
    for (uint32_t i = 0; i < kPresentCostHistogramBins; ++i) {
        m_presentCostBins[i].store(0, std::memory_order_relaxed);
    }
    m_lastSubmitQpcUs.store(0);
    m_videoMuxFinalized.store(false, std::memory_order_relaxed);
    m_videoFinalized.store(false, std::memory_order_relaxed);
    m_audioFinalized.store(false, std::memory_order_relaxed);
    m_hostRestored.store(false, std::memory_order_relaxed);
    m_deliverableReady.store(false, std::memory_order_relaxed);
    m_muxFinalized.store(false, std::memory_order_relaxed);
    m_excludedFrames.store(0);
    m_preSkippedPresents      = 0;
    for (auto& vs : m_verdictRing) vs = FrameVerdictSlot{};
    m_cancelledFrameIndices.clear();
    m_retiredCancellationCount = 0;
    m_nextRealTimeTargetUs    = 0;
    m_lastAcceptedQpcUs       = 0;
    m_boundSubmitFps.store(0.0, std::memory_order_relaxed);

    m_submittedToRing.store(0, std::memory_order_relaxed);
    m_harvestedCount.store(0, std::memory_order_relaxed);
    m_acceptedFrames.store(0, std::memory_order_relaxed);
    m_encodedFrames.store(0, std::memory_order_relaxed);
    m_droppedFrames.store(0, std::memory_order_relaxed);
    m_blackFrames.store(0, std::memory_order_relaxed);
    m_frozenFrames.store(0, std::memory_order_relaxed);
    m_consecutiveIdle         = 0;
    m_motionTriggered         = !req.triggerOnMotion;
    m_telemetryValid.store(false, std::memory_order_relaxed);
    m_hasPrevSample           = false;
    m_lastLumaMean.store(0.0, std::memory_order_relaxed);
    m_lastMotionMad.store(0.0, std::memory_order_relaxed);
    m_peakMotionMad.store(0.0, std::memory_order_relaxed);
    m_peakMotionFrame.store(0, std::memory_order_relaxed);
    m_lastSubmitCostUs.store(0, std::memory_order_relaxed);
    m_submitCostSumUs.store(0, std::memory_order_relaxed);
    m_submitCostMaxUs.store(0, std::memory_order_relaxed);
    m_submitCostSamples.store(0, std::memory_order_relaxed);
    m_origPresentSumUs.store(0, std::memory_order_relaxed);
    m_origPresentMaxUs.store(0, std::memory_order_relaxed);
    m_origPresentSamples.store(0, std::memory_order_relaxed);
    m_videoTickDeltaMismatches.store(0, std::memory_order_relaxed);
    m_firstVideoTickMismatch = DetAudioTickMismatchInfo{};

    m_tickAtStart                    = m_gameTickSeq.load(std::memory_order_acquire);
    m_lastCapturedTick               = m_tickAtStart;
    m_hasCapturedTickAnchor          = false;
    m_hasCommittedPresent            = false;
    m_hadTickRollbackSinceLastCommit = false;
    ResetTickSyncForSessionStartLocked();
    m_presentsWithoutTickAdv         = 0;
    m_pendingCancelledTickRetry = false;
    m_cancelledTickTarget       = 0;
    m_cancelledTickFrameIdx     = 0;
    m_unretriedCancelledFrameIndices.clear();
    m_unretriedCancelledFrameIndices.reserve(32);
    m_unretriedOverflowCount    = 0;
    m_stopBoundaryIdx.store(UINT64_MAX, std::memory_order_release);

    if (req.captureAudio) {
        if (wantDetAudio) {
            std::wstring wavPath = req.audioWavPath.empty() ? (req.outputPath + L".master.wav") : req.audioWavPath;
            m_req.audioWavPath = wavPath;
            m_sessionDetAudioUsed = true;
            m_sessionAudioUsed    = true;
            outNeedDetAudioBegin  = true;

            outDetCfg.sessionId                   = sid;
            outDetCfg.outputVideoPath             = req.outputPath;
            outDetCfg.audioWavPath                = wavPath;
            outDetCfg.sidecarJsonPath             = req.outputPath + L".audio.json";
            outDetCfg.fps                         = req.fps;
            outDetCfg.fpsNum                      = m_req.fpsNum;
            outDetCfg.fpsDen                      = m_req.fpsDen;
            outDetCfg.audioMode                   = req.audioMode;
            outDetCfg.audioMaxTier                = req.hasExplicitAudioMaxTier
                                                        ? req.audioMaxTier
                                                        : ((ToLowerAsciiStr(req.audioMode) == "deterministic") ? "tier1" : "tier2");
            outDetCfg.audioDelivery               = req.audioDelivery;
            outDetCfg.audioCodec                  = req.audioCodec;
            outDetCfg.mixPolicy                   = req.audioMixPolicy;
            outDetCfg.mixSampleRate               = req.audioMixSampleRate;
            outDetCfg.mixChannels                 = req.audioMixChannels;
            outDetCfg.suppressSpeakers            = req.suppressSpeakers;
            outDetCfg.allowVideoOnlyOnUnavailable = req.allowVideoOnlyOnAudioUnavailable;
            outDetCfg.allowSessionMute            = req.allowSessionMute;
            outDetCfg.pacingIsGameTick            = (req.pacing == PacingMode::OnePerGameTick);
            outDetCfg.skipInitialFrames           = req.skipInitialFrames;
            outDetCfg.triggerOnMotion             = req.triggerOnMotion;
            outDetCfg.maxStepLookahead            = req.audioMaxStepLookahead;
            outDetCfg.stepProgressTimeoutMs       = req.audioStepProgressTimeoutMs;
        } else {
            std::wstring wavPath = req.audioWavPath.empty() ? (req.outputPath + L".proc_audio.wav") : req.audioWavPath;
            m_req.audioWavPath = wavPath;
            std::string audErr;
            if (HANDLE hEntered = static_cast<HANDLE>(m_testStartAudioEnteredEvt.exchange(nullptr, std::memory_order_acq_rel))) {
                HANDLE hHold = static_cast<HANDLE>(m_testStartAudioHoldEvt.exchange(nullptr, std::memory_order_acq_rel));
                SetEvent(hEntered);
                if (hHold) WaitForSingleObject(hHold, 5000);
            }
            // Video-coupled loopback session audio runs unbounded (`0.0`) until `FinalizeRecordingOnWorker` / shutdown stops it.
            if (m_audioRecorder.Start(GetCurrentProcessId(), wavPath, 0.0, audErr)) {
                m_sessionAudioUsed      = true;
                m_sessionAudioTempOwned = (req.audioDelivery == "mux");
            } else {
                if (needCamSeqHandshake) {
                    m_camSeqController.EndHookArmScope();
                    m_camSeqHookHost.NotifyCamSeqHooksIdleChanged();
                }
                outErr = "audio_start_failed: " + audErr;
                m_lastError = outErr;
                m_stopReason = "audio_start_failed";
                m_finalizedSessionId = sid;
                m_hostRestored.store(true, std::memory_order_release);
                m_state.store(SessionState::Failed, std::memory_order_release);
                m_sessionActivateInFlight.store(false, std::memory_order_release);
                if (m_activateDoneEvt) SetEvent(m_activateDoneEvt);
                SetEvent(m_doneEvt);
                return false;
            }
        }
    }

    const bool liveFp16ScRgb = (static_cast<DXGI_FORMAT>(m_liveFormat.load(std::memory_order_relaxed)) == DXGI_FORMAT_R16G16B16A16_FLOAT);
    const bool needEngineHandshake = HasEffectiveEngineOptionsJson(req.engineCaptureJson);
    const std::string monLow = ToLowerAsciiStr(req.monitorTarget);
    outActivation.needSourceSizeGate  = (req.sourceWidth > 0 && req.sourceHeight > 0);
    outActivation.needWindowSession   = outActivation.needSourceSizeGate ||
                                        (!monLow.empty() && monLow != "auto" && monLow != "current");
    const bool hasLevel2Gt = m_gtBridgeActive.load(std::memory_order_acquire) &&
                             m_bridgeLevel.load(std::memory_order_acquire) >= 2;
    const bool needWindowGtSnapshot = !needEngineHandshake && !needCamSeqHandshake &&
                                      outActivation.needWindowSession && hasLevel2Gt;
    // `UC-2`: Plain `start` (without `engine_capture_options`) in a UE4SS session MUST still probe GameThread
    // `r.HDR.EnableHDROutput` whenever `source_color_space == auto` and the active swapchain had no observed `SetColorSpace1`!
    const bool needAutoHdrProbe = !needEngineHandshake &&
                                  !needCamSeqHandshake &&
                                  !needWindowGtSnapshot &&
                                  (req.sourceColorSpaceOverride == static_cast<DXGI_COLOR_SPACE_TYPE>(-1)) &&
                                  !m_liveColorSpaceExplicit.load(std::memory_order_acquire) &&
                                  !liveFp16ScRgb &&
                                  (m_gtBridgeActive.load(std::memory_order_acquire) || req.probeEngineHdr);
    outActivation.needEngineHandshake  = needEngineHandshake;
    outActivation.needCamSeqHandshake  = needCamSeqHandshake;
    outActivation.needWindowGtSnapshot = needWindowGtSnapshot;
    outActivation.needAutoHdrProbe     = needAutoHdrProbe;
    const bool waitGameThread = needEngineHandshake || needCamSeqHandshake || needWindowGtSnapshot || needAutoHdrProbe;
    m_needSourceSizeGate        = outActivation.needSourceSizeGate;
    m_needEngineHandshakeActive = waitGameThread;
    m_engineHandshakeDone       = !waitGameThread;
    if (outNeedDetAudioBegin) {
        outDetCfg.startsInStartingState = waitGameThread || outActivation.needSourceSizeGate;
    }

    if (m_sessionStopEvt) ResetEvent(m_sessionStopEvt);
    if (m_gtRestoreQueuedEvt) ResetEvent(m_gtRestoreQueuedEvt);
    ResetEvent(m_doneEvt);
    m_abortDrain.store(false, std::memory_order_release);
    m_stopRequested.store(false, std::memory_order_release);
    m_hdrProbeOnly.store(false, std::memory_order_release);
    m_gtDeadline.store(0, std::memory_order_release);

    // Defer ALL heavy activation (WindowGuard, CaptureWindowSession GUI dispatch, D3D BeginSession/NVENC prewarm)
    // OUTSIDE `m_ctrlLock` (`PERF-11` + `Stage B3`) so OnPresent never stalls waiting on control lock!
    outActivation.holdingHookArmScope = needCamSeqHandshake;
    if (outNeedDetAudioBegin) {
        m_detAudioBeginInFlight.store(true, std::memory_order_release);
    }
    return true;
}

bool CaptureManager::ActivateSessionResourcesOutOfLock(uint64_t sid, PendingSessionActivation& act, std::string& outErr) {
    SessionRequest reqCopy{};
    PrewarmSwapChainHint hintCopy{};
    HWND observedHwnd = nullptr;
    int activeRhi = 0;
    uint32_t liveW = 0, liveH = 0;
    bool sessionDetAudio = false;
    bool sessionAudioOwned = false;
    bool sessionAudioTempMux = false;
    bool alreadyCancelled = false;

    AcquireSRWLockExclusive(&m_ctrlLock);
    if (m_sessionId.load(std::memory_order_acquire) == sid) {
        reqCopy             = m_req;
        sessionDetAudio     = m_sessionDetAudioUsed;
        sessionAudioOwned   = m_sessionAudioUsed && !m_sessionDetAudioUsed;
        sessionAudioTempMux = m_sessionAudioTempOwned;
    }
    if (m_sessionId.load(std::memory_order_acquire) != sid ||
        m_state.load(std::memory_order_acquire) != SessionState::Starting ||
        m_stopRequested.load(std::memory_order_acquire) ||
        m_shuttingDown.load(std::memory_order_acquire) ||
        m_modUnloading.load(std::memory_order_acquire))
    {
        alreadyCancelled = true;
    } else {
        if (act.needCamSeqHandshake) {
            m_camSeqController.ArmPendingSession(sid, m_req.cameraCtlJson, m_req.sequenceRangesJson);
        }
        hintCopy            = m_prewarmHint;
        observedHwnd        = m_lastObservedHwnd;
        activeRhi           = m_sessionRhi.load(std::memory_order_relaxed);
        liveW               = m_liveWidth.load(std::memory_order_relaxed);
        liveH               = m_liveHeight.load(std::memory_order_relaxed);
    }
    if (act.holdingHookArmScope) {
        m_camSeqController.EndHookArmScope();
        act.holdingHookArmScope = false;
    }
    ReleaseSRWLockExclusive(&m_ctrlLock);

    auto finishActivation = [&](bool signalWorker) {
        m_sessionActivateInFlight.store(false, std::memory_order_release);
        if (m_activateDoneEvt) SetEvent(m_activateDoneEvt);
        if (signalWorker && m_workerWakeEvt) SetEvent(m_workerWakeEvt);
    };

    if (alreadyCancelled) {
        bool needSelfCleanup = false;
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (m_sessionId.load(std::memory_order_acquire) == sid &&
            m_finalizedSessionId != sid &&
            ((m_deferredActivationCleanupSid == sid) ||
             (!m_workerRunning.load(std::memory_order_acquire) && m_shuttingDown.load(std::memory_order_acquire))))
        {
            needSelfCleanup                = true;
            m_finalizedSessionId           = sid;
            m_deferredActivationCleanupSid = 0;
        } else {
            // Worker is still alive and owns finalization; release in-flight lock while holding m_ctrlLock.
            m_sessionActivateInFlight.store(false, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);

        if (needSelfCleanup) {
            if (sessionDetAudio) {
                (void)DeterministicAudioManager::Instance().FinalizeSession(sid, 0, true, "shutdown_during_activation", 2000u);
            } else if (sessionAudioOwned) {
                m_audioRecorder.Stop(2000);
                if (sessionAudioTempMux && !reqCopy.audioWavPath.empty()) {
                    DeleteFileW(reqCopy.audioWavPath.c_str());
                }
            }
            m_camSeqController.CancelPendingSession(sid);
            m_gtController.ClearPendingWorkForSession(sid);
            BackgroundInputGuard::Instance().SetSessionUnfocusedGuard(false);
            AcquireSRWLockExclusive(&m_ctrlLock);
            if (m_sessionId.load(std::memory_order_acquire) == sid) {
                m_sessionAudioUsed      = false;
                m_sessionDetAudioUsed   = false;
                m_sessionAudioTempOwned = false;
                m_lastError             = "shutdown_during_activation";
                m_stopReason            = "shutdown";
                m_sourcePhase           = "failed";
                m_hostRestored.store(true, std::memory_order_release);
                m_state.store(SessionState::Failed, std::memory_order_release);
                if (m_doneEvt) SetEvent(m_doneEvt);
            }
            m_sessionActivateInFlight.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&m_ctrlLock);
        }
        if (m_activateDoneEvt) SetEvent(m_activateDoneEvt);
        if (m_workerWakeEvt) SetEvent(m_workerWakeEvt);
        if (m_deferredShutdownCleanupPending.load(std::memory_order_acquire)) {
            CompleteDeferredShutdown();
        }
        return true;
    }

    const bool wasStickyBefore  = m_windowGuard.IsStickyBottomActive();
    const bool hadWgSavedBefore = m_windowGuard.HasSavedState();
    const bool hadWgZOrderBefore= m_windowGuard.HasChangedZOrder();
    bool touchedWinGuardHere = false;
    bool addedStickyHere = false;
    auto rollbackActivationFailure = [&](const std::string& reason, const char* stopReason) {
        outErr = reason;
        if (sessionDetAudio) {
            (void)DeterministicAudioManager::Instance().FinalizeSession(sid, 0, true, outErr.c_str(), 2000u);
        } else if (sessionAudioOwned) {
            m_audioRecorder.Stop(2000);
            if (sessionAudioTempMux && !reqCopy.audioWavPath.empty()) {
                DeleteFileW(reqCopy.audioWavPath.c_str());
            }
        }
        m_camSeqController.CancelPendingSession(sid);
        bool hostRestoredOk = true;
        const WindowSessionSnapshot winSnapNow = m_windowSession.GetSnapshot();
        const bool winSessPendingNow = winSnapNow.restorePending || m_windowSession.HasActiveModification();
        if (winSessPendingNow) {
            hostRestoredOk = false;
        }
        if (touchedWinGuardHere) {
            if (reqCopy.restoreWindowOnStop || !hadWgSavedBefore) {
                if (reqCopy.restoreWindowOnStop || addedStickyHere || !wasStickyBefore) {
                    const WindowStatus rws = m_windowGuard.ApplyMode("restore", nullptr);
                    hostRestoredOk = hostRestoredOk && (!rws.found || rws.actionOk);
                }
            } else {
                // F-P2-07: Preserve pre-existing non-sticky WindowGuard snapshot (e.g. prior unocclude_noactivate).
                const bool undoZ = !hadWgZOrderBefore && m_windowGuard.HasChangedZOrder();
                const WindowStatus rws = m_windowGuard.RollbackSessionOverlay(addedStickyHere, undoZ);
                hostRestoredOk = hostRestoredOk && (!rws.found || rws.actionOk);
            }
        }
        BackgroundInputGuard::Instance().SetSessionUnfocusedGuard(false);
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (m_sessionId.load(std::memory_order_acquire) == sid) {
            m_sessionAudioUsed      = false;
            m_sessionDetAudioUsed   = false;
            m_sessionAudioTempOwned = false;
            m_finalizedSessionId    = sid;
            if (winSessPendingNow) {
                m_latchedWinSessionSnap    = winSnapNow;
                m_hasLatchedWinSessionSnap = true;
            }
            m_lastError             = outErr;
            m_stopReason            = stopReason;
            m_sourcePhase           = "failed";
            m_hostRestored.store(hostRestoredOk, std::memory_order_release);
            m_state.store(SessionState::Failed, std::memory_order_release);
            SetEvent(m_doneEvt);
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
        finishActivation(true);
        if (m_deferredShutdownCleanupPending.load(std::memory_order_acquire)) {
            CompleteDeferredShutdown();
        }
    };

    // 0. Pre-validate target window & explicit monitor BEFORE touching WindowGuard (`P2-05`).
    HWND targetWinHwnd = observedHwnd;
    if (act.needWindowSession) {
        if (!targetWinHwnd || !IsWindow(targetWinHwnd)) {
            targetWinHwnd = QueryTargetGameWindow();
        }
        std::string preErr;
        if (!CaptureWindowSession::PrevalidateMonitorTarget(targetWinHwnd, reqCopy.monitorTarget, preErr)) {
            rollbackActivationFailure(preErr.empty() ? "window_prevalidate_failed" : preErr, "window_resize_failed");
            return false;
        }
    }

    // 1. Arm session-scoped unfocused input/focus-steal guard & apply WindowGuard BEFORE window resize
    //    so resizing/recording while unfocused never steals focus or locks the user's mouse!
    //    (Intentionally armed for all sessions: foreground calls pass through; unfocused focus steals/cursor locks are blocked.)
    BackgroundInputGuard::Instance().SetSessionUnfocusedGuard(true);
    if (!reqCopy.windowMode.empty() && reqCopy.windowMode != "keep") {
        const WindowStatus ws = m_windowGuard.ApplyMode(
            reqCopy.windowMode, observedHwnd, false,
            reqCopy.windowMode == "unocclude_bottom");
        touchedWinGuardHere = ws.found && (ws.modifiedAny || ws.actionOk);
        addedStickyHere = ws.found && !wasStickyBefore && reqCopy.windowMode == "unocclude_bottom" &&
                          (ws.stickyBottom || ws.actionOk || ws.modifiedAny);
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (m_sessionId.load(std::memory_order_acquire) == sid) {
            m_wasStickyBeforeThisSession  = wasStickyBefore;
            m_addedStickyThisSession      = addedStickyHere;
            m_touchedWinGuardThisSession  = touchedWinGuardHere;
            m_hadWgSavedBeforeThisSession = hadWgSavedBefore;
            m_hadWgZOrderBeforeThisSession= hadWgZOrderBefore;
            if (ws.found && !ws.actionOk && m_pacingNote.empty()) {
                m_pacingNote = "window_guard_apply_incomplete";
            }
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
        if (ws.found && !ws.actionOk) {
            const bool requestedBgCloak = (reqCopy.windowMode == "unocclude_bottom" || reqCopy.windowMode == "unocclude_noactivate");
            if (requestedBgCloak && act.needWindowSession) {
                rollbackActivationFailure("window_guard_apply_incomplete", "window_guard_failed");
                return false;
            }
        }
    }

    // 2. Apply CaptureWindowSession (WM_GETMINMAXINFO relax + monitor routing + resize + size lock)
    //    BEFORE enqueueing Level-2 GT `r.SetRes` so Windows never clamps engine resize!
    if (act.needWindowSession) {
        HWND targetHwnd = targetWinHwnd;
        if (!targetHwnd || !IsWindow(targetHwnd)) {
            targetHwnd = QueryTargetGameWindow();
        }
        const bool isBg = m_windowGuard.IsStickyBottomActive() ||
                          reqCopy.windowMode == "unocclude_bottom" ||
                          reqCopy.windowMode == "unocclude_noactivate";
        const bool deferWindowResize = act.needEngineHandshake || act.needCamSeqHandshake || act.needWindowGtSnapshot;
        std::string winErr;
        if (!m_windowSession.BeginSession(
                targetHwnd, reqCopy.sourceWidth, reqCopy.sourceHeight, reqCopy.monitorTarget,
                isBg, liveW, liveH, winErr, deferWindowResize))
        {
            rollbackActivationFailure(winErr.empty() ? "window_resize_failed" : winErr, "window_resize_failed");
            return false;
        }
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (m_sessionId.load(std::memory_order_acquire) == sid) {
            m_sourceTargetHwnd = targetHwnd;
            ResetSourceStabilityLocked();
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }

    const bool waitGameThread = act.needEngineHandshake || act.needCamSeqHandshake || act.needWindowGtSnapshot || act.needAutoHdrProbe;
    const bool waitStartingGate = waitGameThread || act.needSourceSizeGate;

    D3D12SessionOptions dOpts{};
    dOpts.wantZeroCopy             = reqCopy.enableZeroCopy &&
                                     (reqCopy.encoder == "auto" || reqCopy.encoder == "nvenc" || reqCopy.encoder == "zerocopy");
    dOpts.allowUnprovenLateQueue   = reqCopy.allowLateQueueHeuristic;
    dOpts.disableDxgiWitness       = reqCopy.disableDxgiWitness;
    // Fast non-waiting sessions prewarm NVENC right here OUTSIDE `m_ctrlLock` (`PERF-11`)!
    // Waiting sessions prewarm on WorkerThreadProc right after GT/HDR/source_size settle and BEFORE Recording!
    dOpts.allowEagerPrewarm        = (reqCopy.skipInitialFrames == 0 && !reqCopy.triggerOnMotion && !waitStartingGate);
    dOpts.needTelemetry            = reqCopy.triggerOnMotion || (reqCopy.stopOnIdleFrames > 0);
    dOpts.lockedWidth              = reqCopy.outputWidth;
    dOpts.lockedHeight             = reqCopy.outputHeight;
    dOpts.requiredSourceWidth      = reqCopy.sourceWidth;
    dOpts.requiredSourceHeight     = reqCopy.sourceHeight;
    dOpts.downscaleFactor          = reqCopy.downscaleFactor;
    dOpts.hdrPaperWhiteNits        = reqCopy.hdrWhiteNits;
    dOpts.preserveHdr10Pq          = reqCopy.preserveHdr10Pq;
    dOpts.sourceColorSpaceOverride = reqCopy.sourceColorSpaceOverride;
    dOpts.modRoot                  = m_modRoot;

    dOpts.nvCfg.outputPath        = reqCopy.outputPath;
    dOpts.nvCfg.ffmpegPath        = reqCopy.ffmpegPath;
    dOpts.nvCfg.codec             = reqCopy.codec;
    dOpts.nvCfg.chroma            = reqCopy.chroma;
    dOpts.nvCfg.qualityMode       = reqCopy.qualityMode;
    dOpts.nvCfg.fps               = reqCopy.fps;
    dOpts.nvCfg.fpsNum            = reqCopy.fpsNum;
    dOpts.nvCfg.fpsDen            = reqCopy.fpsDen;
    dOpts.nvCfg.liveSubmitFps     = &m_boundSubmitFps;
    dOpts.nvCfg.qp                = reqCopy.qp;
    dOpts.nvCfg.allow10Bit        = reqCopy.allow10Bit;
    dOpts.nvCfg.realtimeTimeline  = (reqCopy.pacing == PacingMode::RealTimeDecimate);
    dOpts.nvCfg.lowVram           = reqCopy.lowVram;
    dOpts.nvCfg.crashSafeMp4      = reqCopy.crashSafeMp4;
    dOpts.nvCfg.faststartMp4      = reqCopy.faststartMp4;
    dOpts.nvCfg.presetOverride    = reqCopy.presetOverride;
    dOpts.nvCfg.rcOverride        = reqCopy.rcOverride;
    dOpts.nvCfg.bitrateKbps       = reqCopy.bitrateKbps;
    dOpts.nvCfg.maxrateKbps       = reqCopy.maxrateKbps;
    dOpts.nvCfg.multipassOverride = reqCopy.multipassOverride;
    dOpts.nvCfg.spatialAq         = reqCopy.spatialAq;
    dOpts.nvCfg.temporalAq        = reqCopy.temporalAq;
    dOpts.nvCfg.forceSplitStrips  = reqCopy.forceSplitStrips;

    // 3. Arm D3D backends (+ optional eager Zero-Copy prewarm) completely OUTSIDE `m_ctrlLock`!
    m_d3d12.BeginSession(dOpts, (activeRhi == 12 && hintCopy.dev12) ? &hintCopy : nullptr, m_sessionStopEvt);
    m_d3d11.BeginSession(dOpts, (activeRhi == 11 && hintCopy.dev11) ? &hintCopy : nullptr, m_sessionStopEvt);

    // Pre-warm FFmpeg MicroProbeCandidate cache off-lock BEFORE entering Recording on readback path (`P2-01`)!
    if (!waitStartingGate && (activeRhi == 11 || activeRhi == 12) &&
        hintCopy.width >= 64u && hintCopy.height >= 64u &&
        !(activeRhi == 12 ? m_d3d12.IsUsingZeroCopy() : m_d3d11.IsUsingZeroCopy()) &&
        !m_stopRequested.load(std::memory_order_acquire))
    {
        const RuntimeGpuCapabilities caps = (activeRhi == 12 && m_d3d12.HasCapabilities())
            ? m_d3d12.GetCapabilities()
            : (m_d3d11.HasCapabilities() ? m_d3d11.GetCapabilities() : RuntimeGpuCapabilities{});
        uint32_t pw = hintCopy.width & ~1u;
        uint32_t ph = hintCopy.height & ~1u;
        if (reqCopy.downscaleFactor == 2) { pw = (pw / 2u) & ~1u; ph = (ph / 2u) & ~1u; }
        if (reqCopy.outputWidth >= 16u && reqCopy.outputHeight >= 16u) { pw = reqCopy.outputWidth & ~1u; ph = reqCopy.outputHeight & ~1u; }
        const DXGI_COLOR_SPACE_TYPE effCs = ResolveEffectiveSourceColorSpace(
            reqCopy.sourceColorSpaceOverride, static_cast<DXGI_COLOR_SPACE_TYPE>(-1),
            hintCopy.colorSpace, hintCopy.colorSpaceExplicit);
        const bool want10 = reqCopy.allow10Bit && (reqCopy.codec != "h264");
        const auto cplan = simd::NegotiateColorPlan(hintCopy.format, effCs, want10, reqCopy.preserveHdr10Pq);
        EncoderConfig pcfg{};
        pcfg.ffmpegPath        = reqCopy.ffmpegPath;
        pcfg.encoder           = reqCopy.encoder;
        pcfg.codec             = reqCopy.codec;
        pcfg.chroma            = reqCopy.chroma;
        pcfg.qualityMode       = reqCopy.qualityMode;
        pcfg.width             = std::max<uint32_t>(16u, pw);
        pcfg.height            = std::max<uint32_t>(16u, ph);
        pcfg.fps               = reqCopy.fps;
        pcfg.fpsNum            = reqCopy.fpsNum;
        pcfg.fpsDen            = reqCopy.fpsDen;
        pcfg.qp                = reqCopy.qp;
        pcfg.lowVram           = reqCopy.lowVram;
        pcfg.crashSafeMp4      = reqCopy.crashSafeMp4;
        pcfg.faststartMp4      = reqCopy.faststartMp4;
        pcfg.presetOverride    = reqCopy.presetOverride;
        pcfg.rcOverride        = reqCopy.rcOverride;
        pcfg.bitrateKbps       = reqCopy.bitrateKbps;
        pcfg.maxrateKbps       = reqCopy.maxrateKbps;
        pcfg.multipassOverride = reqCopy.multipassOverride;
        pcfg.bframesOverride   = reqCopy.bframesOverride;
        pcfg.spatialAq         = reqCopy.spatialAq;
        pcfg.temporalAq        = reqCopy.temporalAq;
        pcfg.isHdr10Pq         = cplan.outputYuvSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
        pcfg.realtimeTimeline  = (reqCopy.pacing == PacingMode::RealTimeDecimate);
        pcfg.preferAv1Auto     = caps.supportsAv1;
        pcfg.pixFmt            = cplan.output10Bit ? simd::OutputPixFmt::P010LE : simd::OutputPixFmt::NV12;
        pcfg.adapterVendorId   = caps.vendorId;
        pcfg.adapterLuid       = caps.adapterLuid;
        EncoderPipe::WarmupProbeCache(pcfg, m_modRoot, 2500u, &m_stopRequested);
    }

    bool wakeWorker = false;
    bool enqueueGtApply = false;
    bool enqueueGtEmptyApply = false;
    bool enqueueGtProbe = false;
    AcquireSRWLockExclusive(&m_ctrlLock);
    const bool stillStarting =
        (m_sessionId.load(std::memory_order_acquire) == sid) &&
        (m_state.load(std::memory_order_acquire) == SessionState::Starting) &&
        !m_stopRequested.load(std::memory_order_acquire) &&
        !m_shuttingDown.load(std::memory_order_acquire) &&
        !m_modUnloading.load(std::memory_order_acquire);
    if (stillStarting) {
        if (activeRhi == 11 || activeRhi == 12) {
            const bool zc = activeRhi == 12 ? m_d3d12.IsUsingZeroCopy() : m_d3d11.IsUsingZeroCopy();
            if (zc || !(activeRhi == 12 ? m_d3d12.GetZeroCopyFallbackReason() : m_d3d11.GetZeroCopyFallbackReason()).empty())
                LatchBackendMetadataLocked(activeRhi, zc);
        }
        // Set m_hdrProbeOnly & m_gtDeadline AFTER D3D BeginSession and BEFORE enqueueing GT work
        // so an immediate 1-tick ProbeHdr/Apply ACK is never dropped for m_gtDeadline==0 or overwritten.
        m_hdrProbeOnly.store(act.needAutoHdrProbe, std::memory_order_release);
        const uint32_t gtWaitMs = act.needAutoHdrProbe
            ? std::min<uint32_t>(reqCopy.engineAckTimeoutMs, 1000u)
            : reqCopy.engineAckTimeoutMs;
        m_gtDeadline.store(waitStartingGate ? GetTickCount64() + gtWaitMs : 0, std::memory_order_release);
        if (!waitStartingGate) {
            m_tickAtStart                    = m_gameTickSeq.load(std::memory_order_acquire);
            m_lastCapturedTick               = m_tickAtStart;
            m_hasCapturedTickAnchor          = false;
            m_hasCommittedPresent            = false;
            m_hadTickRollbackSinceLastCommit = false;
            ResetTickSyncForSessionStartLocked();
            m_lastGameTickQpcUs.store(NowQpcUs(), std::memory_order_release);
            if (reqCopy.sourceWidth > 0) m_sourcePhase = "locked";
            MarkRecordingArmedLocked();
            m_state.store(SessionState::Recording, std::memory_order_release);
            if (m_camSeqController.HasActiveWork()) {
                m_camSeqController.NotifyCaptureStartedAsync(sid);
            }
        } else {
            if (act.needSourceSizeGate) {
                m_sourcePhase = "handshaking";
                if (m_sessionDetAudioUsed) {
                    m_pendingDetAudioArm = true;
                }
            }
            if (act.needEngineHandshake) {
                enqueueGtApply = true;
            } else if (act.needCamSeqHandshake || act.needWindowGtSnapshot) {
                enqueueGtEmptyApply = true;
            } else if (act.needAutoHdrProbe) {
                enqueueGtProbe = true;
            }
            wakeWorker = true;
        }
    } else {
        wakeWorker = true;
    }
    ReleaseSRWLockExclusive(&m_ctrlLock);
    if (enqueueGtApply) {
        EnqueueGtWorkItem(GtWorkItem::Action::Apply, sid, reqCopy.engineCaptureJson);
    } else if (enqueueGtEmptyApply) {
        EnqueueGtWorkItem(GtWorkItem::Action::Apply, sid, "{}");
    } else if (enqueueGtProbe) {
        EnqueueGtWorkItem(GtWorkItem::Action::ProbeHdr, sid);
    }
    finishActivation(wakeWorker);
    if (!stillStarting && m_shuttingDown.load(std::memory_order_acquire) && !m_workerRunning.load(std::memory_order_acquire) && m_doneEvt) {
        SetEvent(m_doneEvt);
    }
    return true;
}

void CaptureManager::RollbackFailedDetAudioStart(uint64_t sid, const std::string& err) {
    m_camSeqController.CancelPendingSession(sid);
    m_gtController.ClearPendingWorkForSession(sid);
    AcquireSRWLockExclusive(&m_ctrlLock);
    if (m_sessionId.load(std::memory_order_acquire) == sid) {
        m_sessionDetAudioUsed   = false;
        m_sessionAudioUsed      = false;
        m_sessionAudioTempOwned = false;
        m_finalizedSessionId    = sid;
        if (m_deferredActivationCleanupSid == sid) m_deferredActivationCleanupSid = 0;
        m_lastError             = err;
        m_stopReason          = "audio_start_failed";
        m_gtDeadline.store(0, std::memory_order_release);
        m_hostRestored.store(true, std::memory_order_release);
        m_state.store(SessionState::Failed, std::memory_order_release);
        ClearTickSyncActiveLocked();
        if (m_gtRestoreQueuedEvt) SetEvent(m_gtRestoreQueuedEvt);
        SetEvent(m_doneEvt);
    }
    m_detAudioBeginInFlight.store(false, std::memory_order_release);
    m_sessionActivateInFlight.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&m_ctrlLock);
    if (m_activateDoneEvt) SetEvent(m_activateDoneEvt);
    if (m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
    if (m_workerWakeEvt) SetEvent(m_workerWakeEvt);
    if (m_deferredShutdownCleanupPending.load(std::memory_order_acquire)) {
        CompleteDeferredShutdown();
    }
}

bool CaptureManager::WaitWorkerIdleHookSweepForTest(uint32_t timeoutMs) {
    if (!m_workerRunning.load(std::memory_order_acquire)) return false;
    const uint64_t startSeq = m_workerSweepSeq.load(std::memory_order_acquire);
    const uint64_t deadline = GetTickCount64() + timeoutMs;
    uint64_t lastSeq = startSeq;
    while (m_workerSweepSeq.load(std::memory_order_acquire) < startSeq + 2) {
        if (!m_workerRunning.load(std::memory_order_acquire) || m_shuttingDown.load(std::memory_order_acquire)) {
            return false;
        }
        const uint64_t curSeq = m_workerSweepSeq.load(std::memory_order_acquire);
        if (curSeq != lastSeq || curSeq == startSeq) {
            lastSeq = curSeq;
            if (m_workerWakeEvt) SetEvent(m_workerWakeEvt);
        }
        if (GetTickCount64() >= deadline) {
            return false;
        }
        Sleep(2);
    }
    return true;
}

namespace {

int64_t GcdI64(int64_t a, int64_t b) {
    uint64_t ua = (a < 0) ? (0ull - static_cast<uint64_t>(a)) : static_cast<uint64_t>(a);
    uint64_t ub = (b < 0) ? (0ull - static_cast<uint64_t>(b)) : static_cast<uint64_t>(b);
    while (ub != 0) {
        const uint64_t t = ua % ub;
        ua = ub;
        ub = t;
    }
    return static_cast<int64_t>(ua ? ua : 1ull);
}

bool RationalEq128(int64_t n1, int64_t d1, int64_t n2, int64_t d2) {
    if (d1 <= 0 || d2 <= 0) return false;
    const int64_t g1 = GcdI64(n1, d1);
    const int64_t g2 = GcdI64(n2, d2);
    n1 /= g1;
    d1 /= g1;
    n2 /= g2;
    d2 /= g2;
    int64_t hi1 = 0;
    int64_t hi2 = 0;
    const int64_t lo1 = _mul128(n1, d2, &hi1);
    const int64_t lo2 = _mul128(n2, d1, &hi2);
    return (lo1 == lo2) && (hi1 == hi2);
}

bool ScaledRationalEq128(int64_t v1, int64_t num1, int64_t den1, int64_t v2, int64_t num2, int64_t den2) {
    if (num1 <= 0 || den1 <= 0 || num2 <= 0 || den2 <= 0) return false;
    const int64_t gn1 = GcdI64(num1, den1);
    num1 /= gn1;
    den1 /= gn1;
    const int64_t gn2 = GcdI64(num2, den2);
    num2 /= gn2;
    den2 /= gn2;
    const int64_t gv1 = GcdI64(v1, den1);
    v1 /= gv1;
    den1 /= gv1;
    const int64_t gv2 = GcdI64(v2, den2);
    v2 /= gv2;
    den2 /= gv2;
    int64_t pHi1 = 0;
    int64_t pHi2 = 0;
    const int64_t pLo1 = _mul128(v1, num1, &pHi1);
    const int64_t pLo2 = _mul128(v2, num2, &pHi2);
    if (pHi1 != (pLo1 < 0 ? -1 : 0) || pHi2 != (pLo2 < 0 ? -1 : 0)) return false;
    return RationalEq128(pLo1, den1, pLo2, den2);
}

struct ProbedVideoTimeline {
    int64_t              tbNum       = 0;
    int64_t              tbDen       = 1;
    int64_t              streamDur   = 0;
    int64_t              effDurTs    = 0;
    int64_t              sumPktDurTs = 0;
    int64_t              lastDur     = 0;
    std::vector<int64_t> sortedPts;
};

bool ProbeVideoTimelineExact(
    const std::wstring&  ffprobeExe,
    const std::wstring&  mediaPath,
    ProbedVideoTimeline& outTl,
    std::string&         outErr)
{
    outTl = ProbedVideoTimeline{};
    outErr.clear();

    {
        std::wstring cmd = L"\"" + ffprobeExe + L"\" -v error -select_streams v:0 "
                           L"-show_entries stream=time_base,duration_ts -of default=noprint_wrappers=1 \"" + mediaPath + L"\"";
        DWORD rc = 1;
        if (!RunHiddenProcessStreamLines(ffprobeExe, cmd, 15000u, rc, [&](std::string_view line) {
                if (line.rfind("time_base=", 0) == 0) {
                    ParseFractionI64(std::string(line.substr(10)), outTl.tbNum, outTl.tbDen);
                } else if (line.rfind("duration_ts=", 0) == 0) {
                    std::string val(line.substr(12));
                    if (!val.empty() && val != "N/A") {
                        outTl.streamDur = std::strtoll(val.c_str(), nullptr, 10);
                    }
                }
            }) || rc != 0 || outTl.tbNum <= 0 || outTl.tbDen <= 0)
        {
            outErr = "video_stream_probe_failed";
            return false;
        }
    }

    std::vector<std::pair<int64_t, int64_t>> pkts;
    {
        std::wstring cmd = L"\"" + ffprobeExe + L"\" -v error -select_streams v:0 "
                           L"-show_entries packet=pts,duration -of csv=p=0 \"" + mediaPath + L"\"";
        DWORD rc = 1;
        if (!RunHiddenProcessStreamLines(ffprobeExe, cmd, 60000u, rc, [&](std::string_view line) {
                if (line.empty()) return;
                const size_t comma = line.find(',');
                std::string ptsStr(comma == std::string::npos ? line : line.substr(0, comma));
                if (ptsStr.empty() || ptsStr == "N/A") return;
                char* e1 = nullptr;
                int64_t pts = std::strtoll(ptsStr.c_str(), &e1, 10);
                if (e1 == ptsStr.c_str()) return;
                int64_t dur = 0;
                if (comma != std::string::npos) {
                    std::string durStr(line.substr(comma + 1));
                    if (!durStr.empty() && durStr != "N/A") {
                        dur = std::strtoll(durStr.c_str(), nullptr, 10);
                    }
                }
                pkts.emplace_back(pts, dur);
            }) || rc != 0 || pkts.empty())
        {
            outErr = "video_packet_probe_failed";
            return false;
        }
    }

    std::sort(pkts.begin(), pkts.end(), [](const std::pair<int64_t, int64_t>& a, const std::pair<int64_t, int64_t>& b) {
        return a.first < b.first;
    });
    outTl.sortedPts.reserve(pkts.size());
    int64_t sumDur = 0;
#pragma loop(no_vector)
    for (size_t k = 0; k < pkts.size(); ++k) {
        if (k > 0 && pkts[k].first <= pkts[k - 1].first) {
            outErr = "video_timeline_nonmonotonic_or_duplicate_pts";
            return false;
        }
        outTl.sortedPts.push_back(pkts[k].first);
        if (pkts[k].second > 0) sumDur += pkts[k].second;
    }
    outTl.sumPktDurTs = sumDur;
    outTl.lastDur     = std::max<int64_t>(0, pkts.back().second);
    // Container-invariant presentation duration: `(max_pts - min_pts) + last_pkt_dur` when packet duration is present
    // (avoids fragmented `empty_moov` DTS-sum vs standard MP4 `elst` presentation-duration metadata mismatch on VFR B-frames).
    const int64_t presDurTs = (outTl.sortedPts.back() - outTl.sortedPts.front()) + outTl.lastDur;
    outTl.effDurTs = (outTl.lastDur > 0)
        ? presDurTs
        : ((outTl.streamDur > 0) ? outTl.streamDur : presDurTs);
    if (outTl.effDurTs <= 0) {
        outErr = "video_timeline_invalid_duration";
        return false;
    }
    return true;
}

bool VideoTimelinesMatchExact(const ProbedVideoTimeline& beforeTl, const ProbedVideoTimeline& afterTl) {
    if (beforeTl.sortedPts.empty() || beforeTl.sortedPts.size() != afterTl.sortedPts.size()) {
        return false;
    }
    if (!ScaledRationalEq128(
            beforeTl.effDurTs, beforeTl.tbNum, beforeTl.tbDen,
            afterTl.effDurTs,  afterTl.tbNum,  afterTl.tbDen))
    {
        return false;
    }
    if (beforeTl.sumPktDurTs > 0 && afterTl.sumPktDurTs > 0 &&
        !ScaledRationalEq128(
            beforeTl.sumPktDurTs, beforeTl.tbNum, beforeTl.tbDen,
            afterTl.sumPktDurTs,  afterTl.tbNum,  afterTl.tbDen))
    {
        return false;
    }
#pragma loop(no_vector)
    for (size_t k = 0; k < beforeTl.sortedPts.size(); ++k) {
        if (!ScaledRationalEq128(
                beforeTl.sortedPts[k], beforeTl.tbNum, beforeTl.tbDen,
                afterTl.sortedPts[k],  afterTl.tbNum,  afterTl.tbDen))
        {
            return false;
        }
    }
    return true;
}

} // namespace

bool CaptureManager::RemuxVideoWithAudioNative(
    const std::wstring& videoPath,
    const std::wstring& wavPath,
    const std::string&  audioCodec,
    uint64_t            expectedFrames,
    bool                crashSafeMp4,
    bool                faststartMp4,
    std::string&        outErr)
{
    outErr.clear();
    const std::string codecLow = ToLowerAsciiStr(audioCodec);
    if (codecLow.empty() || codecLow == "copy") {
        outErr = "unsupported_audio_codec_copy_requires_explicit_encode_codec";
        return false;
    }
    const std::wstring ffExe = EncoderPipe::ResolveTrustedFfmpegExecutable(m_req.ffmpegPath, m_modRoot);
    if (ffExe.empty()) {
        outErr = "trusted_ffmpeg_not_found_for_audio_mux";
        return false;
    }

    std::wstring ffprobeExe = ffExe;
    const size_t ffSlash = ffprobeExe.find_last_of(L"\\/");
    if (ffSlash != std::wstring::npos) {
        ffprobeExe = ffprobeExe.substr(0, ffSlash + 1) + L"ffprobe.exe";
    }
    const bool hasFfprobe = (GetFileAttributesW(ffprobeExe.c_str()) != INVALID_FILE_ATTRIBUTES);

    ProbedVideoTimeline beforeTl{};
    bool hasBeforeTl = false;
    if (hasFfprobe) {
        std::string tlErr;
        if (!ProbeVideoTimelineExact(ffprobeExe, videoPath, beforeTl, tlErr)) {
            outErr = "native_audio_remux_" + tlErr;
            return false;
        }
        hasBeforeTl = true;
    }

    const size_t dot = videoPath.find_last_of(L'.');
    const size_t slash = videoPath.find_last_of(L"\\/");
    std::wstring ext = (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash))
        ? videoPath.substr(dot)
        : L".mp4";
    std::wstring stem = (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash))
        ? videoPath.substr(0, dot)
        : videoPath;
    std::wstring tmpPath = stem + L".avmux." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64()) + ext;

    const std::string extLow = ExtractLowerExtUtf8(videoPath);
    std::wstring cmd = L"\"" + ffExe + L"\" -y -hide_banner -loglevel error -copyts -i \"" + videoPath +
                       L"\" -i \"" + wavPath + L"\" -map 0:v:0 -map 1:a:0 -c:v copy";
    if (extLow == ".mp4" || extLow == ".m4v" || extLow == ".mov") {
        if (hasBeforeTl && beforeTl.tbDen > 0) {
            cmd += L" -video_track_timescale " + std::to_wstring(beforeTl.tbDen) + L" -movie_timescale 1000000";
        }
        // Post-capture remux writes to a temp file and atomically replaces `videoPath`; never emit
        // fragmented `+empty_moov` here because empty_moov drops `elst` and shifts B-frame video PTS!
        (void)crashSafeMp4;
        if (faststartMp4) {
            cmd += L" -movflags +faststart";
        }
    }
    cmd += L" -c:a " + Utf8ToW(codecLow);
    if (codecLow == "aac" || codecLow == "opus" || codecLow == "mp3") {
        cmd += L" -b:a 256k";
    }
    cmd += L" -avoid_negative_ts disabled \"" + tmpPath + L"\"";

    DWORD exitCode = 1;
    std::string ffOut;
    if (!RunHiddenProcessCaptureStdout(ffExe, cmd, 180000u, exitCode, ffOut) || exitCode != 0) {
        DeleteFileW(tmpPath.c_str());
        outErr = "native_audio_remux_ffmpeg_failed (code=" + std::to_string(exitCode) + "): " + ffOut;
        return false;
    }

    // Verify video frame parity untouched AND audio stream present before atomic replace!
    std::string remuxVerifyErr;
    if (expectedFrames > 0 && !m_encoder.VerifyDecodedCount(ffExe, tmpPath, expectedFrames, &remuxVerifyErr)) {
        DeleteFileW(tmpPath.c_str());
        outErr = remuxVerifyErr.empty()
            ? "native_audio_remux_video_frame_parity_failed"
            : ("native_audio_remux_video_frame_parity_failed: " + remuxVerifyErr);
        return false;
    }

    if (hasFfprobe) {
        std::wstring probeCmd = L"\"" + ffprobeExe + L"\" -v error -select_streams a:0 -count_packets "
                                L"-show_entries stream=nb_read_packets -of csv=p=0 \"" + tmpPath + L"\"";
        DWORD probeRc = 1;
        std::string probeOut;
        if (!RunHiddenProcessCaptureStdout(ffprobeExe, probeCmd, 30000u, probeRc, probeOut) ||
            probeRc != 0 || std::strtoull(probeOut.c_str(), nullptr, 10) == 0)
        {
            DeleteFileW(tmpPath.c_str());
            outErr = "native_audio_remux_audio_stream_verification_failed";
            return false;
        }
        ProbedVideoTimeline afterTl{};
        std::string afterErr;
        if (!ProbeVideoTimelineExact(ffprobeExe, tmpPath, afterTl, afterErr) ||
            !VideoTimelinesMatchExact(beforeTl, afterTl))
        {
            DeleteFileW(tmpPath.c_str());
            outErr = "native_audio_remux_video_timeline_mismatch";
            return false;
        }
    }

    if (!MoveFileExW(tmpPath.c_str(), videoPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        outErr = "native_audio_remux_atomic_replace_failed_" + std::to_string(GetLastError());
        return false;
    }
    return true;
}

bool CaptureManager::RemuxVideoWithQpcAlignedAudioNative(
    const std::wstring& videoPath,
    const std::wstring& wavPath,
    const std::string&  audioCodec,
    uint64_t            expectedFrames,
    uint64_t            firstVideoQpcUs,
    uint64_t            audioStartQpcUs,
    uint64_t            reportedFramesWritten,
    bool                crashSafeMp4,
    bool                faststartMp4,
    std::string&        outErr)
{
    outErr.clear();
    const std::string codecLow = ToLowerAsciiStr(audioCodec);
    if (codecLow.empty() || codecLow == "copy") {
        outErr = "unsupported_audio_codec_copy_requires_explicit_encode_codec";
        return false;
    }
    if (reportedFramesWritten == 0 || wavPath.empty() || GetFileAttributesW(wavPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        outErr = "qpc_audio_remux_missing_or_empty_wav";
        return false;
    }
    const std::wstring ffExe = EncoderPipe::ResolveTrustedFfmpegExecutable(m_req.ffmpegPath, m_modRoot);
    if (ffExe.empty()) {
        outErr = "trusted_ffmpeg_not_found_for_audio_mux";
        return false;
    }
    std::wstring ffprobeExe = ffExe;
    const size_t ffSlash = ffprobeExe.find_last_of(L"\\/");
    if (ffSlash != std::wstring::npos) {
        ffprobeExe = ffprobeExe.substr(0, ffSlash + 1) + L"ffprobe.exe";
    }
    if (GetFileAttributesW(ffprobeExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        outErr = "trusted_ffprobe_not_found_for_qpc_audio_mux";
        return false;
    }

    // 1. Probe WAV stream sample_rate / duration_ts / time_base
    int64_t sampleRate = 0;
    int64_t audDurTs   = 0;
    int64_t audTbNum   = 0;
    int64_t audTbDen   = 1;
    {
        std::wstring cmd = L"\"" + ffprobeExe + L"\" -v error -select_streams a:0 "
                           L"-show_entries stream=sample_rate,duration_ts,time_base -of default=noprint_wrappers=1 \"" + wavPath + L"\"";
        DWORD rc = 1;
        if (!RunHiddenProcessStreamLines(ffprobeExe, cmd, 15000u, rc, [&](std::string_view line) {
                if (line.rfind("sample_rate=", 0) == 0) {
                    sampleRate = std::strtoll(std::string(line.substr(12)).c_str(), nullptr, 10);
                } else if (line.rfind("duration_ts=", 0) == 0) {
                    audDurTs = std::strtoll(std::string(line.substr(12)).c_str(), nullptr, 10);
                } else if (line.rfind("time_base=", 0) == 0) {
                    ParseFractionI64(std::string(line.substr(10)), audTbNum, audTbDen);
                }
            }) || rc != 0 || sampleRate <= 0)
        {
            outErr = "qpc_audio_remux_wav_probe_failed";
            return false;
        }
    }
    uint64_t wavSamples = 0;
    if (audDurTs > 0 && audTbNum > 0 && audTbDen > 0) {
        const double sec = (static_cast<double>(audDurTs) * static_cast<double>(audTbNum)) / static_cast<double>(audTbDen);
        wavSamples = static_cast<uint64_t>(std::max<int64_t>(0, std::llround(sec * static_cast<double>(sampleRate))));
    }
    const uint64_t effectiveSamples = (wavSamples > 0) ? std::min(reportedFramesWritten, wavSamples) : reportedFramesWritten;
    if (effectiveSamples == 0) {
        outErr = "qpc_audio_remux_zero_effective_samples";
        return false;
    }

    // 2. Probe exact pre-mux video timeline (stream time_base, effective duration, strictly monotonic packet PTS)
    ProbedVideoTimeline beforeTl{};
    {
        std::string tlErr;
        if (!ProbeVideoTimelineExact(ffprobeExe, videoPath, beforeTl, tlErr)) {
            outErr = "qpc_audio_remux_" + tlErr;
            return false;
        }
    }

    const int64_t vidTbNum = beforeTl.tbNum;
    const int64_t vidTbDen = beforeTl.tbDen;
    const int64_t minPts   = beforeTl.sortedPts.front();
    const int64_t maxPts   = beforeTl.sortedPts.back();
    const double tickSec = static_cast<double>(vidTbNum) / static_cast<double>(vidTbDen);
    const double durationSec = static_cast<double>(beforeTl.effDurTs) * tickSec;
    const double lastFrameSpanSec = static_cast<double>(maxPts - minPts) * tickSec;
    if (durationSec <= 0.0) {
        outErr = "qpc_audio_remux_invalid_video_duration";
        return false;
    }

    // 3. Enforce identical head <= 0.5s and tail coverage guardrails as host `mux_qpc_aligned_audio`
    const int64_t deltaUs = (firstVideoQpcUs > 0 && audioStartQpcUs > 0)
        ? (static_cast<int64_t>(audioStartQpcUs) - static_cast<int64_t>(firstVideoQpcUs))
        : 0;
    const int64_t samples = static_cast<int64_t>(std::llround(
        (static_cast<double>(deltaUs) * static_cast<double>(sampleRate)) / 1000000.0));
    const int64_t targetEndSamples = static_cast<int64_t>(std::llround(durationSec * static_cast<double>(sampleRate)));
    const int64_t lastFrameSamples = static_cast<int64_t>(std::llround(lastFrameSpanSec * static_cast<double>(sampleRate)));
    const int64_t alignedEndSamples = samples + static_cast<int64_t>(effectiveSamples);
    const int64_t maxHeadDelay = static_cast<int64_t>(std::llround(0.5 * static_cast<double>(sampleRate)));
    const int64_t maxTailPad = std::max<int64_t>(
        maxHeadDelay,
        (targetEndSamples - lastFrameSamples) + static_cast<int64_t>(std::llround(0.1 * static_cast<double>(sampleRate))));
    if (samples > maxHeadDelay) {
        outErr = "qpc_audio_remux_head_gap_exceeds_500ms";
        return false;
    }
    if (targetEndSamples <= 0 || alignedEndSamples <= std::max<int64_t>(0, samples) ||
        (alignedEndSamples + maxTailPad < targetEndSamples))
    {
        outErr = "qpc_audio_remux_tail_coverage_insufficient";
        return false;
    }

    const int64_t firstPtsNum = minPts * vidTbNum;
    const int64_t firstPtsDen = vidTbDen;
    std::ostringstream af;
    if (samples < 0) {
        af << "atrim=start_sample=" << (-samples) << ",asetpts=PTS-STARTPTS";
    } else {
        af << "adelay=" << samples << "S:all=1";
    }
    af << ",apad,atrim=end_sample=" << targetEndSamples
       << ",asetpts=PTS-STARTPTS+(" << firstPtsNum << "/" << firstPtsDen << ")/TB";

    const size_t dot = videoPath.find_last_of(L'.');
    const size_t slash = videoPath.find_last_of(L"\\/");
    const std::wstring ext = (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash))
        ? videoPath.substr(dot)
        : L".mp4";
    const std::wstring stem = (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash))
        ? videoPath.substr(0, dot)
        : videoPath;
    const std::wstring tmpPath = stem + L".avmux." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64()) + ext;

    const std::string extLow = ExtractLowerExtUtf8(videoPath);
    std::wstring cmd = L"\"" + ffExe + L"\" -y -hide_banner -loglevel error -copyts -i \"" + videoPath +
                       L"\" -i \"" + wavPath + L"\" -map 0:v:0 -map 1:a:0 -c:v copy";
    if (extLow == ".mp4" || extLow == ".m4v" || extLow == ".mov") {
        cmd += L" -video_track_timescale " + std::to_wstring(vidTbDen) + L" -movie_timescale 1000000";
        (void)crashSafeMp4;
        if (faststartMp4) {
            cmd += L" -movflags +faststart";
        }
    }
    cmd += L" -af \"" + Utf8ToW(af.str()) + L"\" -c:a " + Utf8ToW(codecLow);
    if (codecLow == "aac" || codecLow == "opus" || codecLow == "mp3") {
        cmd += L" -b:a 256k";
    }
    cmd += L" -avoid_negative_ts disabled \"" + tmpPath + L"\"";

    DWORD exitCode = 1;
    std::string ffOut;
    if (!RunHiddenProcessCaptureStdout(ffExe, cmd, 180000u, exitCode, ffOut) || exitCode != 0) {
        DeleteFileW(tmpPath.c_str());
        outErr = "qpc_audio_remux_ffmpeg_failed (code=" + std::to_string(exitCode) + "): " + ffOut;
        return false;
    }
    std::string qpcVerifyErr;
    if (expectedFrames > 0 && !m_encoder.VerifyDecodedCount(ffExe, tmpPath, expectedFrames, &qpcVerifyErr)) {
        DeleteFileW(tmpPath.c_str());
        outErr = qpcVerifyErr.empty()
            ? "qpc_audio_remux_video_frame_parity_failed"
            : ("qpc_audio_remux_video_frame_parity_failed: " + qpcVerifyErr);
        return false;
    }
    {
        std::wstring probeCmd = L"\"" + ffprobeExe + L"\" -v error -select_streams a:0 -count_packets "
                                L"-show_entries stream=nb_read_packets -of csv=p=0 \"" + tmpPath + L"\"";
        DWORD probeRc = 1;
        std::string probeOut;
        if (!RunHiddenProcessCaptureStdout(ffprobeExe, probeCmd, 30000u, probeRc, probeOut) ||
            probeRc != 0 || std::strtoull(probeOut.c_str(), nullptr, 10) == 0)
        {
            DeleteFileW(tmpPath.c_str());
            outErr = "qpc_audio_remux_audio_stream_verification_failed";
            return false;
        }
    }
    {
        ProbedVideoTimeline afterTl{};
        std::string afterErr;
        if (!ProbeVideoTimelineExact(ffprobeExe, tmpPath, afterTl, afterErr) ||
            !VideoTimelinesMatchExact(beforeTl, afterTl))
        {
            DeleteFileW(tmpPath.c_str());
            outErr = "qpc_audio_remux_video_timeline_mismatch";
            return false;
        }
    }
    if (!MoveFileExW(tmpPath.c_str(), videoPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        outErr = "qpc_audio_remux_atomic_replace_failed_" + std::to_string(GetLastError());
        return false;
    }
    return true;
}

int64_t CaptureManager::MediaPts(uint64_t qpc) const {
    const uint64_t first = m_firstDeliveredQpcUs.load();
    if (m_req.pacing == PacingMode::RealTimeDecimate) return first && qpc > first ? int64_t(qpc - first) : 0;
    uint32_t fn = m_req.fpsNum, fd = m_req.fpsDen;
    if (fn == 0u || fd == 0u) NormalizeFpsToRational(m_req.fps, fn, fd);
    return static_cast<int64_t>(ComputeRationalSampleTarget(m_acceptedFrames.load(), 1000000u, fn, fd));
}

uint64_t CaptureManager::ExpectedFrames() const {
    AcquireSRWLockShared(&m_ctrlLock);
    auto count = m_submittedToRing.load(std::memory_order_acquire);
    const auto last = m_stopBoundaryIdx.load(std::memory_order_acquire);
    if (last != UINT64_MAX) count = std::min(count, last + 1);
    uint64_t excluded = m_excludedFrames.load(std::memory_order_acquire);
    const auto end = std::lower_bound(m_cancelledFrameIndices.begin(), m_cancelledFrameIndices.end(), count);
    excluded += m_retiredCancellationCount + static_cast<uint64_t>(end - m_cancelledFrameIndices.begin());
    ReleaseSRWLockShared(&m_ctrlLock);
    return count - std::min(count, excluded);
}

bool CaptureManager::EffectiveBackpressure() const {
    return m_req.strictNoDrop || (m_req.pacing == PacingMode::OnePerGameTick && !m_req.allowFrameDrop);
}

bool CaptureManager::EffectiveFailOnDrop() const {
    if (m_req.strictNoDrop) {
        return true;
    }
    if (m_req.pacing == PacingMode::OnePerGameTick) {
        // Under deterministic `game_tick` pacing, lossy completion is permitted ONLY when BOTH
        // `allow_frame_drop: true` AND `fail_on_drop: false` are explicitly specified together!
        return !(m_req.allowFrameDrop && m_req.failOnDropOverride == 0);
    }
    if (m_req.failOnDropOverride >= 0) {
        return m_req.failOnDropOverride != 0;
    }
    return false;
}

void CaptureManager::CheckAutoStopAfterCommit(uint64_t sourceFrameIdx, int64_t ptsUs) {
    const uint64_t committed = m_acceptedFrames.load(std::memory_order_relaxed);
    if (m_req.maxFrames > 0 && committed >= m_req.maxFrames) {
        RequestStopInternal("max_frames_reached", sourceFrameIdx);
        return;
    }
    if (m_req.maxDurationSec > 0.0) {
        double durSec = 0.0;
        if (m_req.pacing == PacingMode::RealTimeDecimate) {
            durSec = static_cast<double>(ptsUs) / 1000000.0;
        } else {
            uint32_t fn = m_req.fpsNum, fd = m_req.fpsDen;
            if (fn == 0u || fd == 0u) NormalizeFpsToRational(m_req.fps, fn, fd);
            durSec = (static_cast<double>(committed) * static_cast<double>(fd)) / static_cast<double>(fn);
        }
        if (durSec >= m_req.maxDurationSec) {
            RequestStopInternal("max_duration_reached", sourceFrameIdx);
            return;
        }
    }
    if (m_req.stopOnIdleFrames > 0 && m_consecutiveIdle >= m_req.stopOnIdleFrames) {
        RequestStopInternal("auto_idle_detected", sourceFrameIdx);
    }
}

// The ring and chroma plan are known before the first frame eligible for encoding.
void CaptureManager::LatchBackendMetadataLocked(int rhi, bool zeroCopy) {
    m_sessionActiveRingSlots = rhi == 12 ? m_d3d12.GetActiveSlotCount() : m_d3d11.GetActiveSlotCount();
    if (zeroCopy) {
        m_effectiveChroma = rhi == 12 ? m_d3d12.GetZeroCopyEffectiveChroma() : m_d3d11.GetZeroCopyEffectiveChroma();
        m_chromaFallbackReason = rhi == 12 ? m_d3d12.GetZeroCopyChromaFallbackReason() : m_d3d11.GetZeroCopyChromaFallbackReason();
    } else {
        m_effectiveChroma = "420";
        m_chromaFallbackReason = (m_req.chroma == "422" || m_req.chroma == "444")
            ? "readback_semiplanar_420_only" : "";
    }
}

void CaptureManager::ProcessZeroCopyFrame(const ZeroCopyReadyFrame& zf, int rhi) {
    if (zf.frameIndex > m_stopBoundaryIdx.load(std::memory_order_acquire) ||
        !AwaitFrameCommitted(m_sessionId.load(std::memory_order_acquire), zf.frameIndex, true) ||
        zf.frameIndex > m_stopBoundaryIdx.load(std::memory_order_acquire))
    {
        if (rhi == 12) m_d3d12.DiscardZeroCopySlot(zf);
        else           m_d3d11.DiscardZeroCopySlot(zf);
        return;
    }

    if (m_harvestedCount.load(std::memory_order_relaxed) == 0) {
        AcquireSRWLockExclusive(&m_ctrlLock);
        LatchBackendMetadataLocked(rhi, true);
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }
    const uint64_t hCount = m_harvestedCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (m_req.triggerOnMotion && hCount <= m_req.skipInitialFrames) {
        ++m_excludedFrames;
        if (m_sessionDetAudioUsed) {
            DeterministicAudioManager::Instance().NotifyCandidateFrameExcluded(
                m_sessionId.load(std::memory_order_acquire), zf.frameIndex);
        }
        if (rhi == 12) m_d3d12.DiscardZeroCopySlot(zf);
        else           m_d3d11.DiscardZeroCopySlot(zf);
        return;
    }

    if (!m_encoderOpened) {
        const uint32_t zcW = (rhi == 12) ? m_d3d12.GetZeroCopyWidth()  : m_d3d11.GetZeroCopyWidth();
        const uint32_t zcH = (rhi == 12) ? m_d3d12.GetZeroCopyHeight() : m_d3d11.GetZeroCopyHeight();
        const bool hasExplicitOut = (m_req.outputWidth >= 16u && m_req.outputHeight >= 16u);
        const bool strictUnscaled = (!hasExplicitOut && m_req.downscaleFactor <= 1 &&
                                     m_req.sourceWidth >= 64u && m_req.sourceHeight >= 64u);
        const bool unexpectedZcDim =
            (hasExplicitOut && (zcW != (m_req.outputWidth & ~1u) || zcH != (m_req.outputHeight & ~1u))) ||
            (strictUnscaled && (zcW != (m_req.sourceWidth & ~1u) || zcH != (m_req.sourceHeight & ~1u)));
        if (unexpectedZcDim) {
            if (rhi == 12) m_d3d12.DiscardZeroCopySlot(zf);
            else           m_d3d11.DiscardZeroCopySlot(zf);
            AcquireSRWLockExclusive(&m_ctrlLock);
            ++m_unexpectedScalingCount;
            if (m_lastError.empty()) {
                m_lastError = "unexpected_output_dimensions: zerocopy locked " + std::to_string(zcW) + "x" + std::to_string(zcH);
            }
            m_stopReason = "source_size_mismatch";
            ReleaseSRWLockExclusive(&m_ctrlLock);
            m_abortDrain.store(true, std::memory_order_release);
            RequestStopInternal("source_size_mismatch", zf.frameIndex);
            return;
        }
        AcquireSRWLockExclusive(&m_ctrlLock);
        m_activeEncoder = (rhi == 12) ? m_d3d12.GetZeroCopyEncoderSummary() : m_d3d11.GetZeroCopyEncoderSummary();
        m_lockedOutW    = zcW;
        m_lockedOutH    = zcH;
        const bool tenBit = m_activeEncoder.find("_10bit_") != std::string::npos;
        m_lockedPixFmt = tenBit ? simd::OutputPixFmt::P010LE : simd::OutputPixFmt::NV12;
        m_encoderOpened = true;
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }

    simd::FrameTelemetry tel = zf.telemetry;
    if (tel.valid) {
        if (tel.hasSampleGrid) {
            // Advance motion baseline here (strictly after verdict commit and skip_initial_frames)
            // so Zero-Copy matches the readback path semantics and ignores cancelled Presents.
            double diffSum = 0.0;
            for (int k = 0; k < 64; ++k) {
                if (m_hasPrevSample) {
                    diffSum += std::abs(static_cast<int>(tel.sampleGrid[k]) - static_cast<int>(m_prevSampleGrid[k]));
                }
                m_prevSampleGrid[k] = tel.sampleGrid[k];
            }
            tel.motionMad     = m_hasPrevSample ? (diffSum / 64.0) : 0.0;
            tel.isFrozenFrame = m_hasPrevSample && (tel.motionMad < 0.15);
            m_hasPrevSample   = true;
        }
        m_telemetryValid.store(true, std::memory_order_relaxed);
        m_lastLumaMean.store(tel.lumaMean, std::memory_order_relaxed);
        m_lastMotionMad.store(tel.motionMad, std::memory_order_relaxed);

        if (!m_motionTriggered) {
            if (tel.motionMad >= m_req.motionThreshold) {
                m_motionTriggered = true;
            } else {
                ++m_excludedFrames;
                if (m_sessionDetAudioUsed) {
                    DeterministicAudioManager::Instance().NotifyCandidateFrameExcluded(
                        m_sessionId.load(std::memory_order_acquire), zf.frameIndex);
                }
                if (rhi == 12) m_d3d12.DiscardZeroCopySlot(zf);
                else           m_d3d11.DiscardZeroCopySlot(zf);
                return;
            }
        }

        if (tel.isBlackFrame)  m_blackFrames.fetch_add(1, std::memory_order_relaxed);
        if (tel.isFrozenFrame) m_frozenFrames.fetch_add(1, std::memory_order_relaxed);
        if (tel.motionMad > m_peakMotionMad.load(std::memory_order_relaxed)) {
            m_peakMotionMad.store(tel.motionMad, std::memory_order_relaxed);
            m_peakMotionFrame.store(m_acceptedFrames.load(std::memory_order_relaxed), std::memory_order_relaxed);
        }
        if (tel.motionMad < 0.25 && m_acceptedFrames.load(std::memory_order_relaxed) > 15) {
            ++m_consecutiveIdle;
        } else {
            m_consecutiveIdle = 0;
        }
    } else if (m_req.triggerOnMotion || m_req.stopOnIdleFrames > 0) {
        // Never silently run motion-trigger or idle-stop blind without telemetry (`Correctness #2`)!
        if (rhi == 12) m_d3d12.DiscardZeroCopySlot(zf);
        else           m_d3d11.DiscardZeroCopySlot(zf);
        AcquireSRWLockExclusive(&m_ctrlLock);
        m_lastError  = "Telemetry required by trigger_on_motion/stop_on_idle but unavailable on Zero-Copy path";
        m_stopReason = "telemetry_unavailable";
        ReleaseSRWLockExclusive(&m_ctrlLock);
        m_abortDrain.store(true, std::memory_order_release);
        RequestStopInternal("telemetry_unavailable", zf.frameIndex);
        return;
    }

    const int64_t mediaPts = MediaPts(zf.captureQpcUs);
    std::string encErr;
    bool ok = (rhi == 12)
        ? m_d3d12.EncodeAndReleaseZeroCopySlot(zf, mediaPts, encErr)
        : m_d3d11.EncodeAndReleaseZeroCopySlot(zf, mediaPts, encErr);

    if (!ok) {
        AcquireSRWLockExclusive(&m_ctrlLock);
        m_lastError  = encErr;
        m_stopReason = "zerocopy_encode_error";
        ReleaseSRWLockExclusive(&m_ctrlLock);
        m_abortDrain.store(true, std::memory_order_release);
        RequestStopInternal("zerocopy_encode_error", zf.frameIndex);
        return;
    }

    if (!m_firstDeliveredQpcUs.load(std::memory_order_acquire)) {
        m_firstDeliveredQpcUs.store(zf.captureQpcUs, std::memory_order_release);
        if (m_sessionDetAudioUsed) {
            DeterministicAudioManager::Instance().NotifyFirstFrameCommitted(
                m_sessionId.load(std::memory_order_acquire), zf.frameIndex, zf.captureQpcUs);
        }
    } else {
        const uint64_t prevUs = m_lastDeliveredQpcUs.load(std::memory_order_relaxed);
        if (!m_secondDeliveredQpcUs.load(std::memory_order_relaxed)) {
            m_secondDeliveredQpcUs.store(zf.captureQpcUs, std::memory_order_release);
        }
        const uint32_t gapIdx = m_first10GapSamples.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (gapIdx < 10u && prevUs > 0 && zf.captureQpcUs > 0 && static_cast<uint64_t>(zf.captureQpcUs) > prevUs) {
            const uint64_t gapUs = static_cast<uint64_t>(zf.captureQpcUs) - prevUs;
            if (gapUs > m_first10MaxGapUs.load(std::memory_order_relaxed)) {
                m_first10MaxGapUs.store(gapUs, std::memory_order_relaxed);
                m_first10MaxGapFrame.store(gapIdx, std::memory_order_relaxed);
            }
        }
    }
    m_lastDeliveredQpcUs.store(zf.captureQpcUs, std::memory_order_release);
    m_acceptedFrames.fetch_add(1, std::memory_order_relaxed);
    m_encodedFrames.store((rhi == 12) ? m_d3d12.GetZeroCopyMuxedPackets() : m_d3d11.GetZeroCopyMuxedPackets(), std::memory_order_relaxed);
    CheckAutoStopAfterCommit(zf.frameIndex, mediaPts);
}

void CaptureManager::ProcessHarvestedFrame(const MappedReadbackFrame& rf) {
    if (rf.frameIndex > m_stopBoundaryIdx.load(std::memory_order_acquire) ||
        !AwaitFrameCommitted(m_sessionId.load(std::memory_order_acquire), rf.frameIndex, true) ||
        rf.frameIndex > m_stopBoundaryIdx.load(std::memory_order_acquire))
    {
        return;
    }

    if (m_harvestedCount.load(std::memory_order_relaxed) == 0) {
        AcquireSRWLockExclusive(&m_ctrlLock);
        LatchBackendMetadataLocked(m_sessionRhi.load(std::memory_order_acquire), false);
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }
    const uint64_t hCount = m_harvestedCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (m_req.triggerOnMotion && hCount <= m_req.skipInitialFrames) {
        ++m_excludedFrames;
        if (m_sessionDetAudioUsed) {
            DeterministicAudioManager::Instance().NotifyCandidateFrameExcluded(
                m_sessionId.load(std::memory_order_acquire), rf.frameIndex);
        }
        return;
    }

    const bool srcIsGpuSemiPlanar = (rf.format == DXGI_FORMAT_NV12 || rf.format == DXGI_FORMAT_P010);
    // When `srcIsGpuSemiPlanar` is true, the GPU compute pass ALREADY consumed `sourceColorSpaceOverride` on the source
    // backbuffer and stamped `rf.colorSpace` with the post-conversion semi-planar color space (BT.709 SDR if tonemapped,
    // or G2084 PQ if `preserveHdr10Pq` was active). Re-applying `sourceColorSpaceOverride` here would double-tonemap!
    const DXGI_COLOR_SPACE_TYPE effSrcCs =
        (!srcIsGpuSemiPlanar && m_req.sourceColorSpaceOverride != static_cast<DXGI_COLOR_SPACE_TYPE>(-1))
            ? m_req.sourceColorSpaceOverride
            : rf.colorSpace;

    if (!m_encoderOpened) {
        uint32_t baseW = rf.width & ~1u;
        uint32_t baseH = rf.height & ~1u;
        if (!srcIsGpuSemiPlanar) {
            if (m_req.downscaleFactor == 2) {
                baseW = (baseW / 2) & ~1u;
                baseH = (baseH / 2) & ~1u;
            }
            if (m_req.outputWidth >= 16 && m_req.outputHeight >= 16) {
                baseW = m_req.outputWidth & ~1u;
                baseH = m_req.outputHeight & ~1u;
            }
        }
        const uint32_t lockedW = std::max<uint32_t>(64u, baseW);
        const uint32_t lockedH = std::max<uint32_t>(64u, baseH);
        const bool hasExplicitOut = (m_req.outputWidth >= 16u && m_req.outputHeight >= 16u);
        const bool strictUnscaled = (!hasExplicitOut && m_req.downscaleFactor <= 1 &&
                                     m_req.sourceWidth >= 64u && m_req.sourceHeight >= 64u);
        const bool unexpectedOutDim =
            (hasExplicitOut && (lockedW != (m_req.outputWidth & ~1u) || lockedH != (m_req.outputHeight & ~1u))) ||
            (strictUnscaled && (lockedW != (m_req.sourceWidth & ~1u) || lockedH != (m_req.sourceHeight & ~1u)));
        if (unexpectedOutDim) {
            AcquireSRWLockExclusive(&m_ctrlLock);
            ++m_unexpectedScalingCount;
            if (m_lastError.empty()) {
                m_lastError = "unexpected_output_dimensions: locked " + std::to_string(lockedW) + "x" + std::to_string(lockedH);
            }
            m_stopReason = "source_size_mismatch";
            ReleaseSRWLockExclusive(&m_ctrlLock);
            m_abortDrain.store(true, std::memory_order_release);
            RequestStopInternal("source_size_mismatch", rf.frameIndex);
            return;
        }
        AcquireSRWLockExclusive(&m_ctrlLock);
        m_lockedOutW = lockedW;
        m_lockedOutH = lockedH;

        const bool want10Bit = m_req.allow10Bit && (m_req.codec != "h264");
        m_lockedColorPlan = simd::NegotiateColorPlan(rf.format, effSrcCs, want10Bit, m_req.preserveHdr10Pq);
        m_lockedPixFmt = m_lockedColorPlan.output10Bit ? simd::OutputPixFmt::P010LE : simd::OutputPixFmt::NV12;
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }

    const size_t outFrameBytes = simd::CalcOutputFrameBytes(m_lockedPixFmt, m_lockedOutW, m_lockedOutH);

    // Acquire a slot in the async Encoder Write Queue (capped to 3 slots in `low_vram` mode to avoid
    // pinning 338-796 MiB of 5K/8K packed frames under tight system memory).
    uint32_t qSlotIdx = 0;
    bool acquiredSlot = false;
    bool encQueueOom  = false;
    while (!m_shuttingDown.load(std::memory_order_acquire) && !m_abortDrain.load(std::memory_order_acquire)) {
        AcquireSRWLockExclusive(&m_encQueueLock);
        const uint32_t activeSlots = std::clamp<uint32_t>(m_activeEncQueueSlots, 1u, kEncQueueSlots);
        if (m_encReadyCount < activeSlots) {
            qSlotIdx = m_encWriteIdx;
            if (m_encQueue[qSlotIdx].data.size() < outFrameBytes) {
                try {
                    m_encQueue[qSlotIdx].data.resize(outFrameBytes);
                } catch (const std::bad_alloc&) {
                    encQueueOom = true;
                    ReleaseSRWLockExclusive(&m_encQueueLock);
                    break;
                }
            }
            acquiredSlot = true;
            ReleaseSRWLockExclusive(&m_encQueueLock);
            break;
        }
        ReleaseSRWLockExclusive(&m_encQueueLock);
        if (!EffectiveBackpressure()) {
            m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
            m_excludedFrames.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
        HANDLE waits[] = {m_cancelEvt, m_shutdownEvt, m_encSpaceEvt};
        if (WaitForMultipleObjects(3, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 2) break;
    }
    if (encQueueOom) {
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (m_lastError.empty()) {
            m_lastError = "Encoder queue buffer allocation failed (" +
                          std::to_string((outFrameBytes + (1024ULL * 1024ULL - 1ULL)) >> 20) +
                          " MiB, out of system memory)";
        }
        m_stopReason = "encoder_oom";
        ReleaseSRWLockExclusive(&m_ctrlLock);
        m_abortDrain.store(true, std::memory_order_release);
        RequestStopInternal("encoder_oom", rf.frameIndex);
        return;
    }
    if (!acquiredSlot) {
        return;
    }

    simd::FrameTelemetry tel{};
    size_t packed = simd::PackAndAnalyzeFrame(
        rf.data,
        rf.dataCapacity,
        rf.width,
        rf.height,
        rf.rowPitch,
        rf.format,
        effSrcCs,
        m_lockedColorPlan,
        m_lockedPixFmt,
        m_lockedOutW,
        m_lockedOutH,
        m_req.hdrWhiteNits,
        m_encQueue[qSlotIdx].data.data(),
        m_encQueue[qSlotIdx].data.size(),
        m_prevSampleGrid,
        m_hasPrevSample,
        tel);
    if (packed == 0) {
        AcquireSRWLockExclusive(&m_ctrlLock);
        m_lastError  = "PackAndAnalyzeFrame rejected out-of-bounds or unsupported frame";
        m_stopReason = "pack_bounds_error";
        ReleaseSRWLockExclusive(&m_ctrlLock);
        m_abortDrain.store(true, std::memory_order_release);
        RequestStopInternal("pack_bounds_error", rf.frameIndex);
        return;
    }
    m_hasPrevSample = true;

    if (tel.valid) {
        m_telemetryValid.store(true, std::memory_order_relaxed);
        m_lastLumaMean.store(tel.lumaMean, std::memory_order_relaxed);
        m_lastMotionMad.store(tel.motionMad, std::memory_order_relaxed);
    }

    if (!m_motionTriggered) {
        if (tel.motionMad >= m_req.motionThreshold) {
            m_motionTriggered = true;
        } else {
            ++m_excludedFrames;
            if (m_sessionDetAudioUsed) {
                DeterministicAudioManager::Instance().NotifyCandidateFrameExcluded(
                    m_sessionId.load(std::memory_order_acquire), rf.frameIndex);
            }
            return;
        }
    }

    const int64_t mediaPts = MediaPts(rf.captureQpcUs);
    // Real-Resolution & Format Frame-0 Cascade (`Perf #2`):
    // Spawns candidate encoder at ACTUAL `(m_lockedOutW, m_lockedOutH, m_lockedPixFmt, adapterLuid)` and feeds Frame 0!
    if (!m_encoderOpened) {
        RuntimeGpuCapabilities caps = (m_sessionRhi == 12 && m_d3d12.HasCapabilities())
            ? m_d3d12.GetCapabilities()
            : (m_d3d11.HasCapabilities() ? m_d3d11.GetCapabilities() : RuntimeGpuCapabilities{});

        EncoderConfig ecfg{};
        ecfg.outputPath        = m_req.outputPath;
        ecfg.ffmpegPath        = m_req.ffmpegPath;
        ecfg.encoder           = m_req.encoder;
        ecfg.codec             = m_req.codec;
        ecfg.chroma            = m_req.chroma;
        ecfg.qualityMode       = m_req.qualityMode;
        ecfg.width             = m_lockedOutW;
        ecfg.height            = m_lockedOutH;
        ecfg.fps               = m_req.fps;
        ecfg.fpsNum            = m_req.fpsNum;
        ecfg.fpsDen            = m_req.fpsDen;
        ecfg.qp                = m_req.qp;
        ecfg.lowVram           = m_req.lowVram;
        ecfg.crashSafeMp4      = m_req.crashSafeMp4;
        ecfg.faststartMp4      = m_req.faststartMp4;
        ecfg.presetOverride    = m_req.presetOverride;
        ecfg.rcOverride        = m_req.rcOverride;
        ecfg.bitrateKbps       = m_req.bitrateKbps;
        ecfg.maxrateKbps       = m_req.maxrateKbps;
        ecfg.multipassOverride = m_req.multipassOverride;
        ecfg.bframesOverride   = m_req.bframesOverride;
        ecfg.spatialAq         = m_req.spatialAq;
        ecfg.temporalAq        = m_req.temporalAq;
        ecfg.isHdr10Pq         = m_lockedColorPlan.outputYuvSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
        ecfg.realtimeTimeline  = (m_req.pacing == PacingMode::RealTimeDecimate);
        ecfg.preferAv1Auto     = caps.supportsAv1;
        ecfg.pixFmt            = m_lockedPixFmt;
        ecfg.adapterVendorId   = rf.vendorId;
        ecfg.adapterLuid       = rf.adapterLuid;

        std::string selectedEnc, startErr;
        const bool canFallbackNv12 = (m_lockedPixFmt == simd::OutputPixFmt::P010LE || m_lockedPixFmt == simd::OutputPixFmt::X2BGR10LE);
        bool downgraded10BitToNv12 = false;
        const ULONGLONG cascadeT0 = GetTickCount64();
        constexpr uint32_t kTotalHandshakeBudgetMs = 16000u;
        const uint32_t primaryBudgetMs = canFallbackNv12 ? 10000u : 12000u;
        bool startedWithFirstFrame = m_encoder.StartAndWriteFirstFrame(
            ecfg, m_modRoot, m_encQueue[qSlotIdx].data.data(), packed, mediaPts, selectedEnc, startErr, primaryBudgetMs);

        if (!startedWithFirstFrame && canFallbackNv12) {
            const ULONGLONG preRepackElapsed = GetTickCount64() - cascadeT0;
            if (preRepackElapsed + 2000u <= kTotalHandshakeBudgetMs) {
                AcquireSRWLockExclusive(&m_ctrlLock);
                m_lockedPixFmt = simd::OutputPixFmt::NV12;
                ReleaseSRWLockExclusive(&m_ctrlLock);
                ecfg.pixFmt    = m_lockedPixFmt;
                ecfg.isHdr10Pq = false;
                m_lockedColorPlan = simd::NegotiateColorPlan(rf.format, effSrcCs, false, false);
                simd::FrameTelemetry dummyTel{};
                uint8_t dummyGrid[64]{};
                packed = simd::PackAndAnalyzeFrame(
                    rf.data, rf.dataCapacity, rf.width, rf.height, rf.rowPitch, rf.format, effSrcCs,
                    m_lockedColorPlan, m_lockedPixFmt, m_lockedOutW, m_lockedOutH, m_req.hdrWhiteNits,
                    m_encQueue[qSlotIdx].data.data(), m_encQueue[qSlotIdx].data.size(), dummyGrid, false, dummyTel);
                if (packed > 0) {
                    const ULONGLONG elapsed = GetTickCount64() - cascadeT0;
                    const uint32_t rem = (elapsed < kTotalHandshakeBudgetMs)
                        ? static_cast<uint32_t>(kTotalHandshakeBudgetMs - elapsed)
                        : 0u;
                    if (rem >= 2000u) {
                        startedWithFirstFrame = m_encoder.StartAndWriteFirstFrame(
                            ecfg, m_modRoot, m_encQueue[qSlotIdx].data.data(), packed, mediaPts, selectedEnc, startErr, rem);
                        if (startedWithFirstFrame) downgraded10BitToNv12 = true;
                    }
                }
            }
        }

        if (!startedWithFirstFrame) {
            AcquireSRWLockExclusive(&m_ctrlLock);
            if (m_lastError.empty()) m_lastError = startErr;
            m_stopReason = "encoder_error";
            ReleaseSRWLockExclusive(&m_ctrlLock);
            m_abortDrain.store(true, std::memory_order_release);
            RequestStopInternal("encoder_error", rf.frameIndex);
            return;
        }

        std::string encFbReason;
        const std::string& reqEnc = m_req.encoder;
        const bool isExplicitMf = (reqEnc == "mf" || reqEnc == "h264_mf" || reqEnc == "hevc_mf" || reqEnc == "av1_mf");
        const bool isExplicitHw =
            isExplicitMf ||
            reqEnc == "nvenc" || reqEnc == "zerocopy" || reqEnc == "h264_nvenc" || reqEnc == "hevc_nvenc" || reqEnc == "av1_nvenc" ||
            reqEnc == "amf"   || reqEnc == "h264_amf" || reqEnc == "hevc_amf"   || reqEnc == "av1_amf" ||
            reqEnc == "qsv"   || reqEnc == "h264_qsv" || reqEnc == "hevc_qsv"   || reqEnc == "av1_qsv";
        const bool pickedCpu = (selectedEnc == "libx264" || selectedEnc == "libx265");
        if (isExplicitHw && pickedCpu) {
            encFbReason = "explicit_" + reqEnc + "_fallback_to_" + selectedEnc +
                          (downgraded10BitToNv12 ? "_after_nv12_downgrade" : "");
        } else if (downgraded10BitToNv12) {
            encFbReason = isExplicitMf ? "explicit_mf_10bit_downgraded_to_nv12" : "10bit_fallback_to_nv12";
        }

        AcquireSRWLockExclusive(&m_ctrlLock);
        m_activeEncoder         = selectedEnc;
        m_encoderFallbackReason = std::move(encFbReason);
        m_encoderOpened         = true;
        ReleaseSRWLockExclusive(&m_ctrlLock);

        if (tel.isBlackFrame)  m_blackFrames.fetch_add(1, std::memory_order_relaxed);
        if (tel.isFrozenFrame) m_frozenFrames.fetch_add(1, std::memory_order_relaxed);
        if (tel.motionMad > m_peakMotionMad.load(std::memory_order_relaxed)) {
            m_peakMotionMad.store(tel.motionMad, std::memory_order_relaxed);
            m_peakMotionFrame.store(0, std::memory_order_relaxed);
        }

        m_firstDeliveredQpcUs.store(rf.captureQpcUs, std::memory_order_release);
        m_lastDeliveredQpcUs.store(rf.captureQpcUs, std::memory_order_release);
        if (m_sessionDetAudioUsed) {
            DeterministicAudioManager::Instance().NotifyFirstFrameCommitted(
                m_sessionId.load(std::memory_order_acquire), rf.frameIndex, rf.captureQpcUs);
        }
        m_acceptedFrames.store(1, std::memory_order_relaxed);
        m_encodedFrames.store(m_encoder.GetFramesWritten(), std::memory_order_relaxed);
        CheckAutoStopAfterCommit(rf.frameIndex, mediaPts);
        return;
    }

    if (tel.isBlackFrame)  m_blackFrames.fetch_add(1, std::memory_order_relaxed);
    if (tel.isFrozenFrame) m_frozenFrames.fetch_add(1, std::memory_order_relaxed);
    if (tel.motionMad > m_peakMotionMad.load(std::memory_order_relaxed)) {
        m_peakMotionMad.store(tel.motionMad, std::memory_order_relaxed);
        m_peakMotionFrame.store(m_acceptedFrames.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    if (tel.motionMad < 0.25 && m_acceptedFrames.load(std::memory_order_relaxed) > 15) {
        ++m_consecutiveIdle;
    } else {
        m_consecutiveIdle = 0;
    }

    AcquireSRWLockExclusive(&m_encQueueLock);
    m_encQueue[qSlotIdx].size = packed;
    m_encQueue[qSlotIdx].ptsUs = mediaPts;
    m_encQueue[qSlotIdx].ready = true;
    const uint32_t activeSlots = std::clamp<uint32_t>(m_activeEncQueueSlots, 1u, kEncQueueSlots);
    m_encWriteIdx = (m_encWriteIdx + 1) % activeSlots;
    ++m_encReadyCount;
    ReleaseSRWLockExclusive(&m_encQueueLock);
    SetEvent(m_encWakeEvt);

    {
        const uint64_t prevUs = m_lastDeliveredQpcUs.load(std::memory_order_relaxed);
        if (prevUs > 0) {
            if (!m_secondDeliveredQpcUs.load(std::memory_order_relaxed)) {
                m_secondDeliveredQpcUs.store(rf.captureQpcUs, std::memory_order_release);
            }
            const uint32_t gapIdx = m_first10GapSamples.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (gapIdx < 10u && rf.captureQpcUs > 0 && static_cast<uint64_t>(rf.captureQpcUs) > prevUs) {
                const uint64_t gapUs = static_cast<uint64_t>(rf.captureQpcUs) - prevUs;
                if (gapUs > m_first10MaxGapUs.load(std::memory_order_relaxed)) {
                    m_first10MaxGapUs.store(gapUs, std::memory_order_relaxed);
                    m_first10MaxGapFrame.store(gapIdx, std::memory_order_relaxed);
                }
            }
        }
    }
    m_lastDeliveredQpcUs.store(rf.captureQpcUs, std::memory_order_release);
    m_acceptedFrames.fetch_add(1, std::memory_order_relaxed);
    CheckAutoStopAfterCommit(rf.frameIndex, mediaPts);
}

void CaptureManager::FinalizeRecordingOnWorker(const char* fallbackReason) {
    bool enteredRec = false;
    bool addedSticky = false;
    bool touchedWg = false;
    bool wasStickyBefore = false;
    bool hadWgSavedBefore = false;
    bool hadWgZOrderBefore = false;
    {
        AcquireSRWLockExclusive(&m_ctrlLock);
        const uint64_t sid = m_sessionId.load(std::memory_order_acquire);
        const SessionState st = m_state.load(std::memory_order_acquire);
        if (st == SessionState::Idle || st == SessionState::Completed || st == SessionState::Failed ||
            m_finalizedSessionId == sid)
        {
            ReleaseSRWLockExclusive(&m_ctrlLock);
            return;
        }
        m_finalizedSessionId = sid;
        m_state.store(SessionState::Draining, std::memory_order_release);
        enteredRec        = m_enteredRecordingThisSession;
        addedSticky       = m_addedStickyThisSession;
        touchedWg         = m_touchedWinGuardThisSession;
        wasStickyBefore   = m_wasStickyBeforeThisSession;
        hadWgSavedBefore  = m_hadWgSavedBeforeThisSession;
        hadWgZOrderBefore = m_hadWgZOrderBeforeThisSession;
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }
    m_stopEnterQpcUs.store(NowQpcUs(), std::memory_order_release);
    ClearTickSyncActiveLocked();
    if (m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);

    uint64_t submitted = m_submittedToRing.load(std::memory_order_acquire);
    if (submitted > 0) {
        uint64_t maxIdx = submitted - 1;
        uint64_t curBound = m_stopBoundaryIdx.load(std::memory_order_relaxed);
        while (maxIdx < curBound) {
            if (m_stopBoundaryIdx.compare_exchange_weak(curBound, maxIdx, std::memory_order_acq_rel)) break;
        }
    }

    const int rhi = (m_sessionRhi.load() != 0) ? m_sessionRhi.load() : m_liveRhi.load(std::memory_order_acquire);

    auto rbCb = [this](const MappedReadbackFrame& rf) {
        if (!m_abortDrain.load(std::memory_order_acquire) &&
            (m_req.maxFrames == 0 || m_acceptedFrames.load(std::memory_order_relaxed) < m_req.maxFrames))
        {
            ProcessHarvestedFrame(rf);
        }
    };
    auto zcCb = [this, rhi](const ZeroCopyReadyFrame& zf) {
        if (!m_abortDrain.load(std::memory_order_acquire) &&
            (m_req.maxFrames == 0 || m_acceptedFrames.load(std::memory_order_relaxed) < m_req.maxFrames))
        {
            ProcessZeroCopyFrame(zf, rhi);
        } else {
            if (rhi == 12) m_d3d12.DiscardZeroCopySlot(zf);
            else           m_d3d11.DiscardZeroCopySlot(zf);
        }
    };

    bool tailDelivered = true;
    bool backendClean = true;
    if (rhi == 12) {
        tailDelivered = m_d3d12.HarvestCompletedFrames(true, rbCb, zcCb);
        const std::string d12HarvestErr = tailDelivered ? std::string() : m_d3d12.GetLastHarvestError();
        if (!d12HarvestErr.empty()) {
            AcquireSRWLockExclusive(&m_ctrlLock);
            if (m_lastError.empty()) m_lastError = d12HarvestErr;
            ReleaseSRWLockExclusive(&m_ctrlLock);
        }
        const bool wasZc12       = m_d3d12.IsUsingZeroCopy();
        const bool wasCq12       = m_d3d12.IsUsingCopyQueue();
        const bool wasSp12       = m_d3d12.IsUsingGpuSemiPlanar();
        const std::string fb12   = m_d3d12.GetZeroCopyFallbackReason();
        const uint32_t slots12   = m_d3d12.GetActiveSlotCount();
        IUnknown* sessSc = nullptr;
        AcquireSRWLockShared(&m_ctrlLock);
        sessSc = m_sessionScIdentity.load(std::memory_order_acquire);
        ReleaseSRWLockShared(&m_ctrlLock);
        const std::string qProof = sessSc ? m_d3d12.GetQueueProofModeByIdentity(sessSc) : std::string("unproven");
        backendClean = m_d3d12.EndSession(true) && backendClean;
        AcquireSRWLockExclusive(&m_ctrlLock);
        m_sessionZeroCopyUsed     = wasZc12;
        m_sessionCopyQueueUsed    = wasCq12;
        m_sessionSemiPlanarUsed   = wasSp12;
        m_sessionZcFallbackReason = fb12;
        m_sessionActiveRingSlots  = slots12;
        if (wasZc12) {
            m_sessionSplitReconfigAttempts   = m_d3d12.GetSplitReconfigAttempts();
            m_sessionSplitReconfigSuccesses  = m_d3d12.GetSplitReconfigSuccesses();
            m_sessionSplitReconfigLastStatus = m_d3d12.GetSplitReconfigLastStatus();
            m_sessionMuxQueueHighWatermark   = m_d3d12.GetZeroCopyMuxQueueHighWatermark();
        }
        m_sessionRingWaitTotalUs = m_d3d12.GetRingWaitTotalUs();
        m_sessionRingWaitMaxUs   = m_d3d12.GetRingWaitMaxUs();
        if (m_sessionQueueProofMode.empty()) m_sessionQueueProofMode = qProof;
        ReleaseSRWLockExclusive(&m_ctrlLock);
        if (wasZc12) {
            m_encodedFrames.store(m_d3d12.GetZeroCopyMuxedPackets(), std::memory_order_release);
        }
    } else if (rhi == 11) {
        tailDelivered = m_d3d11.ConsumeFrames(true, rbCb, zcCb);
        const std::string d11HarvestErr = tailDelivered ? std::string() : m_d3d11.GetLastHarvestError();
        if (!d11HarvestErr.empty()) {
            AcquireSRWLockExclusive(&m_ctrlLock);
            if (m_lastError.empty()) m_lastError = d11HarvestErr;
            ReleaseSRWLockExclusive(&m_ctrlLock);
        }
        const bool wasZc11     = m_d3d11.IsUsingZeroCopy();
        const std::string fb11 = m_d3d11.GetZeroCopyFallbackReason();
        const uint32_t slots11 = m_d3d11.GetActiveSlotCount();
        backendClean = m_d3d11.EndSession(true) && backendClean;
        AcquireSRWLockExclusive(&m_ctrlLock);
        m_sessionZeroCopyUsed     = wasZc11;
        m_sessionCopyQueueUsed    = false;
        m_sessionSemiPlanarUsed   = false;
        m_sessionZcFallbackReason = fb11;
        m_sessionActiveRingSlots  = slots11;
        if (wasZc11) {
            m_sessionSplitReconfigAttempts   = m_d3d11.GetSplitReconfigAttempts();
            m_sessionSplitReconfigSuccesses  = m_d3d11.GetSplitReconfigSuccesses();
            m_sessionSplitReconfigLastStatus = m_d3d11.GetSplitReconfigLastStatus();
            m_sessionMuxQueueHighWatermark   = m_d3d11.GetZeroCopyMuxQueueHighWatermark();
        }
        m_sessionRingWaitTotalUs = m_d3d11.GetRingWaitTotalUs();
        m_sessionRingWaitMaxUs   = m_d3d11.GetRingWaitMaxUs();
        m_sessionQueueProofMode   = "d3d11_immediate";
        ReleaseSRWLockExclusive(&m_ctrlLock);
        if (wasZc11) {
            m_encodedFrames.store(m_d3d11.GetZeroCopyMuxedPackets(), std::memory_order_release);
        }
    }

    if (rhi != 12) backendClean = m_d3d12.EndSession(true) && backendClean;
    if (rhi != 11) backendClean = m_d3d11.EndSession(true) && backendClean;

    // 2. Bounded event-driven drain of `EncoderWriteThreadProc` (`Safety #7` + `PERF-09`: if FFmpeg stops reading stdin,
    //    force-terminate child FIRST so `WriteFile` unblocks with `ERROR_BROKEN_PIPE` and `m_encReadyCount` reaches 0!)
    SetEvent(m_encWakeEvt);
    bool encQueueDrained = false;
    const ULONGLONG encDrainDeadline = GetTickCount64() + 12000;
    while (true) {
        AcquireSRWLockShared(&m_encQueueLock);
        uint32_t rem = m_encReadyCount;
        ReleaseSRWLockShared(&m_encQueueLock);
        if (rem == 0) {
            encQueueDrained = true;
            break;
        }
        if (m_abortDrain.load(std::memory_order_acquire)) {
            break;
        }
        if (m_encThread && WaitForSingleObject(m_encThread, 0) == WAIT_OBJECT_0) {
            AcquireSRWLockShared(&m_encQueueLock);
            rem = m_encReadyCount;
            ReleaseSRWLockShared(&m_encQueueLock);
            encQueueDrained = (rem == 0);
            break;
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= encDrainDeadline) {
            break;
        }
        SetEvent(m_encWakeEvt);
        HANDLE drainWaits[4]{};
        DWORD drainWaitCnt = 0;
        if (m_encSpaceEvt) drainWaits[drainWaitCnt++] = m_encSpaceEvt;
        if (m_cancelEvt)   drainWaits[drainWaitCnt++] = m_cancelEvt;
        if (m_shutdownEvt) drainWaits[drainWaitCnt++] = m_shutdownEvt;
        if (m_encThread)   drainWaits[drainWaitCnt++] = m_encThread;
        const DWORD sliceMs = std::min<DWORD>(static_cast<DWORD>(encDrainDeadline - now), 50u);
        if (drainWaitCnt > 0) {
            WaitForMultipleObjects(drainWaitCnt, drainWaits, FALSE, sliceMs);
        } else {
            Sleep(std::min<DWORD>(sliceMs, 10u));
        }
    }
    if (!encQueueDrained) {
        m_encoder.ForceTerminateChild();
        SetEvent(m_encWakeEvt);
        while (true) {
            AcquireSRWLockShared(&m_encQueueLock);
            uint32_t rem = m_encReadyCount;
            ReleaseSRWLockShared(&m_encQueueLock);
            if (!rem || WaitForSingleObject(m_encThread, 0) == WAIT_OBJECT_0) break;
            WaitForSingleObject(m_encSpaceEvt, 10);
        }
    }

    // 3. Finalize FFmpeg MP4 trailer & read-share flush barrier (`Correctness #5`)!
    bool pipeClean = true;
    if (m_encoderOpened && m_encoder.IsRunning()) {
        pipeClean = m_encoder.Stop(15000);
        m_encodedFrames.store(m_encoder.GetFramesWritten(), std::memory_order_release);
    } else {
        pipeClean = m_encoder.Stop(2000);
    }
    m_encoderOpened = false;
    {
        AcquireSRWLockExclusive(&m_encQueueLock);
        if (m_encReadyCount == 0) {
            for (uint32_t i = 0; i < kEncQueueSlots; ++i) {
                if (m_req.lowVram || m_encQueue[i].data.capacity() > (8u << 20)) {
                    std::vector<uint8_t>().swap(m_encQueue[i].data);
                } else {
                    m_encQueue[i].data.clear();
                }
                m_encQueue[i].size = 0;
                m_encQueue[i].ready = false;
            }
            m_encWriteIdx = m_encReadIdx = 0;
        }
        ReleaseSRWLockExclusive(&m_encQueueLock);
    }
    if (tailDelivered && backendClean && pipeClean && encQueueDrained) {
        m_videoMuxFinalized.store(true, std::memory_order_release);
    }

    // 4. Stage 2 & 3: Finalize Audio + Optional Explicit Native Remux + Strict LIFO Host Restore (OUTSIDE m_ctrlLock!)
    const uint64_t sidStop = m_sessionId.load(std::memory_order_acquire);
    const uint64_t deliveredBeforeAudio = m_encodedFrames.load(std::memory_order_acquire);
    bool audioClean = true;
    std::string audioErrMsg;
    bool audioMuxedClean = false;

    if (m_sessionDetAudioUsed) {
        const bool abortedNow = m_abortDrain.load(std::memory_order_acquire);
        DetAudioGtRhiSyncTelemetry syncTel{};
        syncTel.waits        = m_gtRhiSyncWaits.load(std::memory_order_relaxed);
        syncTel.waitTotalUs  = m_gtRhiSyncWaitTotalUs.load(std::memory_order_relaxed);
        syncTel.waitMaxUs    = m_gtRhiSyncWaitMaxUs.load(std::memory_order_relaxed);
        syncTel.waitTimeouts = m_gtRhiSyncWaitTimeouts.load(std::memory_order_relaxed);
        DetAudioSessionSummary detSum = DeterministicAudioManager::Instance().FinalizeSession(
            sidStop,
            deliveredBeforeAudio,
            abortedNow,
            abortedNow ? (fallbackReason ? fallbackReason : "aborted") : nullptr,
            5000u,
            &syncTel);
        audioClean = detSum.ok;
        audioErrMsg = detSum.lastError;

        // Explicit container mux (`audio_delivery == "mux" || "both"`): ONLY when caller explicitly chose an audio_codec!
        if (audioClean && !abortedNow && (m_req.audioDelivery == "mux" || m_req.audioDelivery == "both") &&
            detSum.backend != "video_only")
        {
            bool muxSidecarWriteFailed = false;
            const bool multiTrackWithoutMix = (detSum.tracks.size() >= 2 && !detSum.explicitMixGenerated);
            if (!detSum.filmSyncVerified && !m_req.allowUnverifiedAudioMux) {
                audioClean = false;
                audioErrMsg = "refused_mux_of_unverified_audio_tier (" + detSum.tier + "): " + detSum.tierReason;
            } else if (multiTrackWithoutMix) {
                audioClean = false;
                audioErrMsg = "multi_track_audio_requires_explicit_mix_policy_for_single_track_mux";
            } else {
                const std::wstring muxSrcWav = detSum.masterWavPath;
                std::string muxErr;
                if (RemuxVideoWithAudioNative(
                        m_req.outputPath,
                        muxSrcWav,
                        m_req.audioCodec,
                        deliveredBeforeAudio,
                        m_req.crashSafeMp4,
                        m_req.faststartMp4,
                        muxErr))
                {
                    audioMuxedClean = true;
                    if (m_req.audioDelivery == "mux") {
                        if (!muxSrcWav.empty()) {
                            DeleteFileW(muxSrcWav.c_str());
                        }
                        for (auto& t : detSum.tracks) {
                            if (!t.wavPath.empty() && t.wavPath != muxSrcWav) {
                                DeleteFileW(t.wavPath.c_str());
                            }
                            t.wavPath.clear();
                        }
                        detSum.masterWavPath.clear();
                        if (!detSum.sidecarJsonPath.empty()) {
                            std::string scErr;
                            if (!WriteAudioEvidenceSidecarAtomic(detSum.sidecarJsonPath,
                                    DeterministicAudioManager::BuildEvidenceJson(detSum), scErr))
                            {
                                muxSidecarWriteFailed = true;
                                audioClean = false;
                                audioErrMsg = "sidecar_write_failed: " + scErr;
                            }
                        }
                    }
                } else {
                    audioClean = false;
                    audioErrMsg = muxErr;
                }
            }
            if (!audioClean) {
                detSum.ok        = false;
                detSum.lastError = audioErrMsg;
                if (m_req.audioDelivery == "mux") {
                    if (!detSum.masterWavPath.empty()) {
                        DeleteFileW(detSum.masterWavPath.c_str());
                    }
                    for (auto& t : detSum.tracks) {
                        if (!t.wavPath.empty() && t.wavPath != detSum.masterWavPath) {
                            DeleteFileW(t.wavPath.c_str());
                        }
                        t.wavPath.clear();
                    }
                    detSum.masterWavPath.clear();
                }
                if (!detSum.sidecarJsonPath.empty() && !muxSidecarWriteFailed) {
                    std::string scErr;
                    if (!WriteAudioEvidenceSidecarAtomic(detSum.sidecarJsonPath,
                            DeterministicAudioManager::BuildEvidenceJson(detSum), scErr)) {
                        if (!detSum.lastError.empty()) detSum.lastError += "; ";
                        detSum.lastError += "sidecar_write_failed: " + scErr;
                        audioErrMsg = detSum.lastError;
                    }
                }
            }
        }

        AcquireSRWLockExclusive(&m_ctrlLock);
        m_latchedDetAudioSummary = std::move(detSum);
        m_sessionAudioMuxed      = audioMuxedClean;
        ReleaseSRWLockExclusive(&m_ctrlLock);
        m_audioFinalized.store(audioClean, std::memory_order_release);
    } else if (m_sessionAudioUsed) {
        const bool stopStoppedClean = m_audioRecorder.Stop(5000);
        AudioCaptureStats stAud = m_audioRecorder.GetStats();
        const uint64_t lastSubQpc = m_lastSubmitQpcUs.load(std::memory_order_acquire);
        if (stopStoppedClean && stAud.ok &&
            m_submittedToRing.load(std::memory_order_acquire) > 0 &&
            lastSubQpc > 0 &&
            stAud.endQpcUs + 500000ULL < lastSubQpc)
        {
            stAud.ok        = false;
            stAud.lastError = "Audio capture ended prematurely before video completion";
        }
        audioClean = stopStoppedClean && stAud.ok;
        audioErrMsg = stAud.lastError;
        const bool abortedNow = m_abortDrain.load(std::memory_order_acquire);
        if (audioClean && !abortedNow && (m_req.audioDelivery == "mux" || m_req.audioDelivery == "both")) {
            if (!m_req.allowUnverifiedAudioMux) {
                audioClean  = false;
                audioErrMsg = "refused_mux_of_unverified_audio_tier (tier3_wallclock_reference): wallclock_process_tree_loopback";
                stAud.ok    = false;
                stAud.lastError = audioErrMsg;
            } else {
                std::string muxErr;
                if (RemuxVideoWithQpcAlignedAudioNative(
                        m_req.outputPath,
                        stAud.outputPath,
                        m_req.audioCodec,
                        deliveredBeforeAudio,
                        m_firstDeliveredQpcUs.load(std::memory_order_acquire),
                        stAud.startQpcUs,
                        stAud.framesWritten,
                        m_req.crashSafeMp4,
                        m_req.faststartMp4,
                        muxErr))
                {
                    audioMuxedClean = true;
                    if (m_req.audioDelivery == "mux" && !stAud.outputPath.empty()) {
                        DeleteFileW(stAud.outputPath.c_str());
                        stAud.outputPath.clear();
                    }
                } else {
                    audioClean      = false;
                    audioErrMsg     = muxErr;
                    stAud.ok        = false;
                    stAud.lastError = muxErr;
                }
            }
        }
        if (abortedNow) {
            audioClean = false;
            if (audioErrMsg.empty()) audioErrMsg = (fallbackReason ? fallbackReason : "aborted");
            stAud.ok = false;
            if (stAud.lastError.empty()) stAud.lastError = audioErrMsg;
        }
        if (m_req.audioDelivery == "mux" && !audioMuxedClean && !stAud.outputPath.empty()) {
            DeleteFileW(stAud.outputPath.c_str());
            stAud.outputPath.clear();
        }
        m_audioRecorder.OverrideFinalStats(audioClean && stAud.ok, stAud.lastError, stAud.outputPath);
        // Write persistent `.audio.json` sidecar for loopback Tier-3 sessions too!
        if (!m_req.outputPath.empty()) {
            DetAudioSessionSummary lbSum{};
            lbSum.ok              = audioClean;
            lbSum.sessionId       = sidStop;
            lbSum.backend         = "process_loopback";
            lbSum.tier            = "tier3_wallclock_reference";
            lbSum.tierReason      = "wallclock_process_tree_loopback";
            lbSum.stepBindingMode = "qpc_wallclock_reference";
            lbSum.filmSyncVerified= false;
            lbSum.formatProven    = true;
            lbSum.deliveredVideoFrames = deliveredBeforeAudio;
            lbSum.framesWritten   = stAud.framesWritten;
            lbSum.durationSec     = stAud.durationSec;
            lbSum.peakDb          = stAud.peakDb;
            lbSum.rmsDb           = stAud.rmsDb;
            lbSum.startQpcUs      = stAud.startQpcUs;
            lbSum.endQpcUs        = stAud.endQpcUs;
            lbSum.audioDelivery   = m_req.audioDelivery;
            lbSum.audioCodec      = m_req.audioCodec;
            lbSum.masterWavPath   = stAud.outputPath;
            lbSum.sidecarJsonPath = m_req.outputPath + L".audio.json";
            lbSum.lastError       = stAud.lastError;
            lbSum.gtRhiSyncWaits        = m_gtRhiSyncWaits.load(std::memory_order_relaxed);
            lbSum.gtRhiSyncWaitTotalUs  = m_gtRhiSyncWaitTotalUs.load(std::memory_order_relaxed);
            lbSum.gtRhiSyncWaitMaxUs    = m_gtRhiSyncWaitMaxUs.load(std::memory_order_relaxed);
            lbSum.gtRhiSyncWaitTimeouts = m_gtRhiSyncWaitTimeouts.load(std::memory_order_relaxed);
            std::string scErr;
            if (!WriteAudioEvidenceSidecarAtomic(lbSum.sidecarJsonPath, DeterministicAudioManager::BuildEvidenceJson(lbSum), scErr)) {
                audioClean = false;
                stAud.ok = false;
                if (!stAud.lastError.empty()) stAud.lastError += "; ";
                stAud.lastError += "sidecar_write_failed: " + scErr;
                audioErrMsg = stAud.lastError;
                m_audioRecorder.OverrideFinalStats(false, stAud.lastError, stAud.outputPath);
            }
        }
        AcquireSRWLockExclusive(&m_ctrlLock);
        m_latchedAudioStats = std::move(stAud);
        m_sessionAudioMuxed = audioMuxedClean;
        ReleaseSRWLockExclusive(&m_ctrlLock);
        m_audioFinalized.store(audioClean, std::memory_order_release);
    } else {
        m_audioFinalized.store(true, std::memory_order_release);
    }

    // Strict Cross-Module LIFO Host Restore (OUTSIDE m_ctrlLock, `§4.2`):
    // 1. Disarm window size lock FIRST so Engine/GUS restore can resize freely.
    // 2. Restore CamSeq -> EngineGT.
    // 3. Unconditionally restore CaptureWindowSession (style/geometry/subclass) while STILL cloaked.
    // 4. Release WindowGuard cloak/Sticky LAST (if requested).
    const uint64_t restoreStartMs = GetTickCount64();
    m_windowSession.DisarmSizeLock();
    bool camSeqRestoredClean = true;
    {
        m_camSeqController.CancelPendingSession(sidStop);
        if (!m_req.cameraCtlJson.empty() || !m_req.sequenceRangesJson.empty()) {
            camSeqRestoredClean = m_camSeqController.RequestRestoreScopeSync(
                CameraSequencerController::UndoScope::Session, sidStop, 2500);
        }
    }
    const bool needGtRestore = !m_req.engineCaptureJson.empty() || m_gtController.HasSavedOrDeferredState();
    if (needGtRestore) {
        auto gtSig = m_gtController.ArmRestoreIdleSignal();
        EnqueueGtWorkItem(GtWorkItem::Action::Restore, sidStop);
        if (m_gtRestoreQueuedEvt) SetEvent(m_gtRestoreQueuedEvt);
        if (!m_modUnloading.load(std::memory_order_acquire) &&
            m_gtController.HasSavedOrDeferredState() &&
            gtSig && gtSig->hEvt)
        {
            const uint64_t elapsedMs = GetTickCount64() - restoreStartMs;
            const bool engineApplyAlreadyAborted =
                m_abortDrain.load(std::memory_order_acquire) && (m_stopReason == "engine_options_failed");
            const uint32_t gtBudgetMs = engineApplyAlreadyAborted
                ? 50u
                : (elapsedMs < 1800u ? static_cast<uint32_t>(1800u - elapsedMs) : 250u);
            HANDLE gtWaits[2] = { static_cast<HANDLE>(gtSig->hEvt), m_shutdownEvt };
            WaitForMultipleObjects(m_shutdownEvt ? 2u : 1u, gtWaits, FALSE, gtBudgetMs);
        }
        m_gtController.ClearRestoreIdleSignal(gtSig);
    } else {
        if (m_gtRestoreQueuedEvt) SetEvent(m_gtRestoreQueuedEvt);
    }
    const WindowSessionSnapshot preRestoreWinSnap = m_windowSession.GetSnapshot();
    bool usedTakeover = false;
    const bool winSessionRestored = RestoreWindowSessionWithTakeover(sidStop, &usedTakeover);
    // If the window was resized/moved and the GameThread guard is armed, run one post-EndSession
    // sweep so an immediate `WM_CLOSE` -> `UGameEngine::PreExit()->SaveSettings()` cannot flush any
    // delayed `UGameEngine::OnViewportResized` write triggered by restoring the HWND.
    bool gusSyncTimedOut = false;
    if (preRestoreWinSnap.modified &&
        m_gtBridgeActive.load(std::memory_order_acquire) &&
        m_bridgeLevel.load(std::memory_order_acquire) >= 2 &&
        m_gtController.HasPostRestoreGusGuard() &&
        !m_modUnloading.load(std::memory_order_acquire) &&
        !m_shuttingDown.load(std::memory_order_acquire))
    {
        auto syncSig = std::make_shared<RestoreIdleSignal>();
        if (syncSig && syncSig->hEvt) {
            GtWorkItem syncItem{};
            syncItem.action     = GtWorkItem::Action::SyncGusDisplay;
            syncItem.sessionId  = sidStop;
            syncItem.worldGen   = m_gtController.GetCurrentWorldGeneration();
            syncItem.doneSignal = syncSig;
            m_gtController.EnqueueWork(std::move(syncItem));
            HANDLE syncWaits[2] = { static_cast<HANDLE>(syncSig->hEvt), m_shutdownEvt };
            const DWORD syncWaitRc = WaitForMultipleObjects(m_shutdownEvt ? 2u : 1u, syncWaits, FALSE, 3000u);
            if (syncWaitRc != WAIT_OBJECT_0) {
                gusSyncTimedOut = true;
            }
        }
    }
    {
        AcquireSRWLockExclusive(&m_ctrlLock);
        m_latchedWinSessionSnap = preRestoreWinSnap;
        m_latchedWinSessionSnap.active         = false;
        m_latchedWinSessionSnap.lockArmed      = false;
        m_latchedWinSessionSnap.restorePending = !winSessionRestored;
        m_hasLatchedWinSessionSnap = true;
        if (usedTakeover && winSessionRestored) {
            m_sourcePhase = "user_takeover";
        } else if (m_sourcePhase == "locked" && winSessionRestored) {
            m_sourcePhase = "restored";
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
    }
    bool wgRestoredOk = true;
    if (m_req.restoreWindowOnStop) {
        const WindowStatus rws = m_windowGuard.ApplyMode("restore", nullptr);
        wgRestoredOk = !rws.found || rws.actionOk;
    } else if (touchedWg && !enteredRec) {
        if (!hadWgSavedBefore) {
            if (addedSticky || !wasStickyBefore) {
                const WindowStatus rws = m_windowGuard.ApplyMode("restore", nullptr);
                wgRestoredOk = !rws.found || rws.actionOk;
            }
        } else {
            // F-P2-07: Do NOT consume a pre-existing non-sticky WindowGuard snapshot on pre-Recording failure.
            const bool undoZ = !hadWgZOrderBefore && m_windowGuard.HasChangedZOrder();
            const WindowStatus rws = m_windowGuard.RollbackSessionOverlay(addedSticky, undoZ);
            wgRestoredOk = !rws.found || rws.actionOk;
        }
    }
    const bool windowRestoredClean = winSessionRestored && wgRestoredOk;
    BackgroundInputGuard::Instance().SetSessionUnfocusedGuard(false);
    const bool gtRestoredClean = !gusSyncTimedOut && !m_gtController.HasSavedOrDeferredState();
    const bool hostRestoredClean = windowRestoredClean && camSeqRestoredClean && gtRestoredClean;
    m_hostRestored.store(hostRestoredClean, std::memory_order_release);

    {
        const uint64_t settledSubmitted = m_submittedToRing.load(std::memory_order_acquire);
        const uint64_t settledStopBnd   = m_stopBoundaryIdx.load(std::memory_order_acquire);
        const uint64_t settledCount     = (settledStopBnd != UINT64_MAX)
                                              ? std::min(settledSubmitted, settledStopBnd + 1)
                                              : settledSubmitted;
        if (settledCount > 0 && !m_abortDrain.load(std::memory_order_acquire)) {
            // Ensure any in-flight `origPresent` for the last boundary frame has written its verdict & retry state!
            (void)AwaitFrameCommitted(m_sessionId.load(std::memory_order_acquire), settledCount - 1);
        }
    }

    AcquireSRWLockExclusive(&m_ctrlLock);
    m_sessionEndUs = NowQpcUs();
    {
        const uint64_t finalSubmitted = m_submittedToRing.load(std::memory_order_acquire);
        const uint64_t finalStopBnd   = m_stopBoundaryIdx.load(std::memory_order_acquire);
        const uint64_t finalCount     = (finalStopBnd != UINT64_MAX)
                                            ? std::min(finalSubmitted, finalStopBnd + 1)
                                            : finalSubmitted;
        if (m_pendingCancelledTickRetry) {
            m_pendingCancelledTickRetry = false;
            if (m_unretriedCancelledFrameIndices.size() < 4096) {
                m_unretriedCancelledFrameIndices.push_back(m_cancelledTickFrameIdx);
            } else {
                ++m_unretriedOverflowCount;
            }
        }
        uint64_t unretriedWithinBoundary = m_unretriedOverflowCount;
#pragma loop(no_vector)
        for (size_t i = 0; i < m_unretriedCancelledFrameIndices.size(); ++i) {
            if (m_unretriedCancelledFrameIndices[i] < finalCount) {
                ++unretriedWithinBoundary;
            }
        }
        m_unretriedCancelledFrameIndices.clear();
        m_unretriedOverflowCount = 0;
        if (unretriedWithinBoundary > 0) {
            m_droppedFrames.fetch_add(unretriedWithinBoundary, std::memory_order_release);
            if (EffectiveFailOnDrop() && m_lastError.empty()) {
                m_lastError = "Rejected Present was not retried within capture boundary";
            }
        }
    }
    ReleaseSRWLockExclusive(&m_ctrlLock);

    const uint64_t skips       = (rhi == 12) ? m_d3d12.GetRingSkips() : m_d3d11.GetRingSkips();
    const uint64_t drops       = m_droppedFrames.load(std::memory_order_acquire);
    const HRESULT  devHr       = (rhi == 12) ? m_d3d12.GetLastDeviceRemovedReason() : m_d3d11.GetLastDeviceRemovedReason();
    const uint64_t expectedCnt = ExpectedFrames();
    const uint64_t actualCnt   = m_encodedFrames.load(std::memory_order_acquire);
    const bool     countMismatch = (expectedCnt != actualCnt);
    const bool     enforceIntegrity = EffectiveFailOnDrop();

    m_drainDoneQpcUs.store(NowQpcUs(), std::memory_order_release);
    std::string verifyFailReason;
    const bool decodedClean = !enforceIntegrity || (!m_abortDrain.load() && actualCnt && !countMismatch &&
        m_encoder.VerifyDecodedCount(EncoderPipe::ResolveTrustedFfmpegExecutable(m_req.ffmpegPath, m_modRoot), m_req.outputPath, expectedCnt, &verifyFailReason));
    m_verifyDoneQpcUs.store(NowQpcUs(), std::memory_order_release);
    m_videoFinalized.store(tailDelivered && backendClean && pipeClean && encQueueDrained && decodedClean, std::memory_order_release);
    AcquireSRWLockExclusive(&m_ctrlLock);
    if (!tailDelivered && m_lastError.empty()) {
        m_lastError = "GPU tail drain failed before all admitted frames were delivered";
        m_stopReason = "tail_drain_failed";
    }
    if (!backendClean && m_lastError.empty()) {
        m_lastError  = "Zero-Copy encoder/muxer or GPU fence failed during session stop";
        m_stopReason = "zerocopy_stop_error";
    }
    if (!pipeClean && m_lastError.empty()) {
        m_lastError  = "FFmpeg muxer/encoder exited non-zero (" + std::to_string(m_encoder.GetLastExitCode()) + "): " + m_encoder.GetLastStderrTail();
        m_stopReason = "mux_error";
    }
    if (!encQueueDrained && m_lastError.empty()) {
        m_lastError  = "Encoder write queue failed to drain within stop timeout";
        m_stopReason = "write_queue_timeout";
    }
    if (!audioClean && m_lastError.empty()) {
        m_lastError  = !audioErrMsg.empty()
                           ? audioErrMsg
                           : (m_latchedAudioStats.lastError.empty()
                                  ? "Session audio failed to finalize cleanly on stop"
                                  : ("Session audio failed: " + m_latchedAudioStats.lastError));
        m_stopReason = "audio_stop_error";
    }
    if (!windowRestoredClean && !m_modUnloading.load(std::memory_order_acquire) && m_lastError.empty()) {
        m_lastError = "Window restore failed, retry window_ctl restore";
        m_stopReason = "window_restore_failed";
    }
    if (!camSeqRestoredClean && !m_modUnloading.load(std::memory_order_acquire) && m_lastError.empty()) {
        m_lastError  = "Camera/sequencer session restore timed out or failed";
        m_stopReason = "camseq_restore_failed";
    }
    if (!gtRestoredClean && !m_modUnloading.load(std::memory_order_acquire) && m_lastError.empty()) {
        m_lastError  = "engine_restore_pending: GameThread did not complete engine state restore before stop timeout";
        m_stopReason = "engine_restore_pending";
    }
    if (FAILED(devHr) && m_lastError.empty()) {
        char hbuf[64]{};
        std::snprintf(hbuf, sizeof(hbuf), "GPU DeviceRemoved 0x%08X", static_cast<unsigned>(devHr));
        m_lastError  = hbuf;
        m_stopReason = "device_removed";
    }
    if (actualCnt == 0 && m_lastError.empty()) {
        if (m_pacingNote == "game_tick_stalled_no_ticks") {
            m_lastError  = "game_tick_stalled_no_ticks: zero GameThread ticks arrived";
            m_stopReason = "game_tick_stalled_no_ticks";
        } else {
            m_lastError  = "Zero frames captured during recording session";
            m_stopReason = "zero_frames_captured";
        }
    }
    if (enforceIntegrity && (drops > 0 || skips > 0)) {
        if (m_lastError.empty()) {
            m_lastError = "Frames dropped during capture (dropped_frames=" + std::to_string(drops) + ", ring_skips=" + std::to_string(skips) + ")";
        }
        if (m_stopReason.empty() || m_stopReason == "recording" || m_stopReason == "manual_stop" ||
            m_stopReason == "max_frames_reached" || m_stopReason == "max_duration_reached" || m_stopReason == "auto_idle_detected")
        {
            m_stopReason = "frames_dropped";
        }
    }
    if (enforceIntegrity && countMismatch && m_lastError.empty()) {
        m_lastError  = "Delivered frame count (" + std::to_string(actualCnt) + ") != accepted frames (" + std::to_string(expectedCnt) + ")";
        m_stopReason = "frame_count_mismatch";
    }
    if (m_stopReason == "recording" && fallbackReason) {
        m_stopReason = fallbackReason;
    }
    if (!decodedClean && m_lastError.empty()) {
        m_stopReason = verifyFailReason.empty() ? "decoded_frame_count_mismatch" : verifyFailReason;
        m_lastError  = "Strict final-file decoded frame count verification failed (" + m_stopReason + ")";
    }
    const bool hasFatalError = !m_lastError.empty() ||
                               actualCnt == 0 ||
                               m_abortDrain.load(std::memory_order_relaxed) ||
                               !tailDelivered ||
                               !backendClean ||
                               !pipeClean ||
                               !encQueueDrained ||
                               !audioClean ||
                               (!hostRestoredClean && !m_modUnloading.load(std::memory_order_acquire)) ||
                               FAILED(devHr) ||
                               (enforceIntegrity && (skips > 0 || drops > 0 || countMismatch));
    if (!hasFatalError) {
        m_muxFinalized.store(true, std::memory_order_release);
        m_deliverableReady.store(true, std::memory_order_release);
    }
    m_deliveryDoneQpcUs.store(NowQpcUs(), std::memory_order_release);
    m_state.store(hasFatalError ? SessionState::Failed : SessionState::Completed, std::memory_order_release);
    ClearTickSyncActiveLocked();
    SetEvent(m_doneEvt);
    ReleaseSRWLockExclusive(&m_ctrlLock);
    if (m_presentTickAckEvt) SetEvent(m_presentTickAckEvt);
    WriteStatusSnapshotFile();
}

void CaptureManager::TryCompleteStartingGateOnWorker() {
    uint64_t sid = 0;
    int activeRhi = 0;
    bool needPrewarm = false;
    bool needDetArm  = false;
    bool detLagVer   = false;
    bool needSrcGate = false;
    uint32_t reqSrcW = 0, reqSrcH = 0;
    IUnknown* stableScId = nullptr;
    uint64_t stableGen = 0;
    PrewarmSwapChainHint hintCopy{};

    AcquireSRWLockExclusive(&m_ctrlLock);
    if (m_state.load(std::memory_order_acquire) != SessionState::Starting ||
        m_stopRequested.load(std::memory_order_acquire) ||
        m_shuttingDown.load(std::memory_order_acquire) ||
        m_modUnloading.load(std::memory_order_acquire))
    {
        ReleaseSRWLockExclusive(&m_ctrlLock);
        return;
    }
    const bool readyToProceed =
        m_engineHandshakeDone &&
        (!m_needSourceSizeGate || m_sourceStablePresents >= 3u) &&
        (m_needSourceSizeGate || m_pendingOffLockPrewarm || m_pendingReadbackProbeWarmup);
    if (!readyToProceed) {
        ReleaseSRWLockExclusive(&m_ctrlLock);
        return;
    }
    sid         = m_sessionId.load(std::memory_order_acquire);
    activeRhi   = m_liveRhi.load(std::memory_order_acquire);
    if (activeRhi == 0) activeRhi = m_sessionRhi.load(std::memory_order_relaxed);
    needSrcGate = m_needSourceSizeGate;
    reqSrcW     = m_req.sourceWidth;
    reqSrcH     = m_req.sourceHeight;
    stableScId  = m_sourceStableScId;
    stableGen   = m_sourceStableResizeGen;
    const int stableRhi = m_sourceStableRhi;
    IUnknown* const stableDev = m_sourceStableDev;
    const DXGI_FORMAT stableFmt = m_sourceStableFormat;
    const DXGI_COLOR_SPACE_TYPE stableCs = m_sourceStableCs;
    const bool stableCsExplicit = m_sourceStableCsExplicit;
    const DXGI_COLOR_SPACE_TYPE engineCsSnap = m_sessionEngineDetectedCs;
    if (needSrcGate && stableRhi != 0) activeRhi = stableRhi;
    hintCopy    = m_prewarmHint;
    if (needSrcGate && reqSrcW >= 64u && reqSrcH >= 64u) {
        hintCopy.width              = reqSrcW;
        hintCopy.height             = reqSrcH;
        if (stableFmt != DXGI_FORMAT_UNKNOWN) hintCopy.format = stableFmt;
        hintCopy.colorSpace         = stableCs;
        hintCopy.colorSpaceExplicit = stableCsExplicit;
    }
    const bool hintDevMatches = !needSrcGate ||
        (activeRhi == 12 ? (static_cast<IUnknown*>(hintCopy.dev12.Get()) == stableDev)
                         : (activeRhi == 11 ? (static_cast<IUnknown*>(hintCopy.dev11.Get()) == stableDev) : true));
    const SessionRequest reqSnapForProbe = m_req;
    const uint64_t gtDlSnap = m_gtDeadline.load(std::memory_order_acquire);
    needPrewarm = hintDevMatches && m_req.enableZeroCopy &&
                  (m_req.encoder == "auto" || m_req.encoder == "nvenc" || m_req.encoder == "zerocopy") &&
                  m_req.skipInitialFrames == 0 && !m_req.triggerOnMotion &&
                  hintCopy.canPrewarmEncoder && hintCopy.width >= 64u && hintCopy.height >= 64u;
    needDetArm  = m_pendingDetAudioArm;
    detLagVer   = m_pendingDetAudioLagVer;
    m_sourcePhase = "prewarming";
    ReleaseSRWLockExclusive(&m_ctrlLock);

    // Stage 2 off-lock NVENC prewarm (`PERF-11`): executes completely outside `m_ctrlLock` and `OnPresent`!
    if (needPrewarm) {
        if (activeRhi == 12 && hintCopy.dev12) {
            m_d3d12.PrepareZeroCopyEncoder(hintCopy);
        } else if (activeRhi == 11 && hintCopy.dev11) {
            m_d3d11.PrepareZeroCopyEncoder(hintCopy);
        }
    }
    // Pre-warm FFmpeg MicroProbeCandidate cache off-lock BEFORE Recording if readback will be used (`P2-01`).
    if ((activeRhi == 11 || activeRhi == 12) && hintCopy.width >= 64u && hintCopy.height >= 64u &&
        !(activeRhi == 12 ? m_d3d12.IsUsingZeroCopy() : m_d3d11.IsUsingZeroCopy()) &&
        !m_stopRequested.load(std::memory_order_acquire) &&
        !m_shuttingDown.load(std::memory_order_acquire))
    {
        uint32_t probeBudget = 2500u;
        if (gtDlSnap > 0) {
            const ULONGLONG now = GetTickCount64();
            if (now + 500u >= gtDlSnap) probeBudget = 0u;
            else probeBudget = static_cast<uint32_t>(std::min<ULONGLONG>(2500u, gtDlSnap - now - 500u));
        }
        if (probeBudget >= 500u) {
            const RuntimeGpuCapabilities caps = (activeRhi == 12 && m_d3d12.HasCapabilities())
                ? m_d3d12.GetCapabilities()
                : (m_d3d11.HasCapabilities() ? m_d3d11.GetCapabilities() : RuntimeGpuCapabilities{});
            uint32_t pw = hintCopy.width & ~1u;
            uint32_t ph = hintCopy.height & ~1u;
            if (reqSnapForProbe.downscaleFactor == 2) { pw = (pw / 2u) & ~1u; ph = (ph / 2u) & ~1u; }
            if (reqSnapForProbe.outputWidth >= 16u && reqSnapForProbe.outputHeight >= 16u) {
                pw = reqSnapForProbe.outputWidth & ~1u;
                ph = reqSnapForProbe.outputHeight & ~1u;
            }
            const DXGI_COLOR_SPACE_TYPE effCs = ResolveEffectiveSourceColorSpace(
                reqSnapForProbe.sourceColorSpaceOverride, engineCsSnap,
                hintCopy.colorSpace, hintCopy.colorSpaceExplicit);
            const bool want10 = reqSnapForProbe.allow10Bit && (reqSnapForProbe.codec != "h264");
            const auto cplan = simd::NegotiateColorPlan(hintCopy.format, effCs, want10, reqSnapForProbe.preserveHdr10Pq);
            EncoderConfig pcfg{};
            pcfg.width             = std::max<uint32_t>(16u, pw);
            pcfg.height            = std::max<uint32_t>(16u, ph);
            pcfg.ffmpegPath        = reqSnapForProbe.ffmpegPath;
            pcfg.encoder           = reqSnapForProbe.encoder;
            pcfg.codec             = reqSnapForProbe.codec;
            pcfg.chroma            = reqSnapForProbe.chroma;
            pcfg.qualityMode       = reqSnapForProbe.qualityMode;
            pcfg.fps               = reqSnapForProbe.fps;
            pcfg.fpsNum            = reqSnapForProbe.fpsNum;
            pcfg.fpsDen            = reqSnapForProbe.fpsDen;
            pcfg.qp                = reqSnapForProbe.qp;
            pcfg.lowVram           = reqSnapForProbe.lowVram;
            pcfg.crashSafeMp4      = reqSnapForProbe.crashSafeMp4;
            pcfg.faststartMp4      = reqSnapForProbe.faststartMp4;
            pcfg.presetOverride    = reqSnapForProbe.presetOverride;
            pcfg.rcOverride        = reqSnapForProbe.rcOverride;
            pcfg.bitrateKbps       = reqSnapForProbe.bitrateKbps;
            pcfg.maxrateKbps       = reqSnapForProbe.maxrateKbps;
            pcfg.multipassOverride = reqSnapForProbe.multipassOverride;
            pcfg.bframesOverride   = reqSnapForProbe.bframesOverride;
            pcfg.spatialAq         = reqSnapForProbe.spatialAq;
            pcfg.temporalAq        = reqSnapForProbe.temporalAq;
            pcfg.pixFmt            = cplan.output10Bit ? simd::OutputPixFmt::P010LE : simd::OutputPixFmt::NV12;
            pcfg.isHdr10Pq         = cplan.outputYuvSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
            pcfg.realtimeTimeline  = (reqSnapForProbe.pacing == PacingMode::RealTimeDecimate);
            pcfg.preferAv1Auto     = caps.supportsAv1;
            pcfg.adapterVendorId   = caps.vendorId;
            pcfg.adapterLuid       = caps.adapterLuid;
            EncoderPipe::WarmupProbeCache(pcfg, m_modRoot, probeBudget, &m_stopRequested);
        }
    }

    auto queryBackendStillMatches = [&]() -> bool {
        if (!needSrcGate) return true;
        if (stableRhi == 12 && stableScId) {
            uint64_t liveGenNow = 0;
            DXGI_COLOR_SPACE_TYPE liveCsNow = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            bool liveCsExpNow = false;
            bool liveResizingNow = false;
            if (!m_d3d12.QuerySwapChainStateByIdentity(stableScId, liveGenNow, liveCsNow, liveCsExpNow, liveResizingNow)) {
                return false;
            }
            return !liveResizingNow && liveGenNow == stableGen &&
                   liveCsNow == stableCs && liveCsExpNow == stableCsExplicit;
        }
        if (stableRhi == 11) {
            return !m_d3d11.IsResizing() && m_d3d11.GetResizeGeneration() == stableGen;
        }
        return true;
    };
    auto resetPrewarmIfIdle = [&]() {
        if (activeRhi == 12) m_d3d12.ResetPrewarmedZeroCopyIfIdle();
        else if (activeRhi == 11) m_d3d11.ResetPrewarmedZeroCopyIfIdle();
    };
    bool backendStillMatches = queryBackendStillMatches();

    AcquireSRWLockExclusive(&m_ctrlLock);
    auto isStillStartingLocked = [&]() -> bool {
        const uint64_t dl = m_gtDeadline.load(std::memory_order_acquire);
        const bool dlExpired = (dl != 0 && !m_hdrProbeOnly.load(std::memory_order_acquire) && GetTickCount64() >= dl);
        return !dlExpired &&
               (m_state.load(std::memory_order_acquire) == SessionState::Starting) &&
               (m_sessionId.load(std::memory_order_acquire) == sid) &&
               !m_stopRequested.load(std::memory_order_acquire) &&
               !m_shuttingDown.load(std::memory_order_acquire) &&
               !m_modUnloading.load(std::memory_order_acquire);
    };
    auto isSourceStableLocked = [&]() -> bool {
        return !needSrcGate ||
               (hintDevMatches && backendStillMatches &&
                m_liveWidth.load(std::memory_order_relaxed) == reqSrcW &&
                m_liveHeight.load(std::memory_order_relaxed) == reqSrcH &&
                m_sourceStablePresents >= 3u &&
                m_sourceStableScId == stableScId &&
                m_sourceStableResizeGen == stableGen &&
                m_sourceStableRhi == stableRhi &&
                m_sourceStableDev == stableDev &&
                m_sourceStableFormat == stableFmt &&
                m_sourceStableCs == stableCs &&
                m_sourceStableCsExplicit == stableCsExplicit);
    };
    if (isStillStartingLocked()) {
        // Re-verify target source stability BEFORE activating deterministic audio virtualization or Recording!
        if (!isSourceStableLocked()) {
            ResetSourceStabilityLocked();
            m_sourcePhase = "handshaking";
            ReleaseSRWLockExclusive(&m_ctrlLock);
            resetPrewarmIfIdle();
            return;
        }
        if (needDetArm && m_pendingDetAudioArm) {
            m_pendingDetAudioArm = false;
            ReleaseSRWLockExclusive(&m_ctrlLock);
            DeterministicAudioManager::Instance().SetOneFrameThreadLagZeroVerified(sid, detLagVer);
            DeterministicAudioManager::Instance().ActivateSessionVirtualization(sid);
            backendStillMatches = queryBackendStillMatches();
            AcquireSRWLockExclusive(&m_ctrlLock);
            if (!isStillStartingLocked()) {
                ReleaseSRWLockExclusive(&m_ctrlLock);
                resetPrewarmIfIdle();
                return;
            }
            if (!isSourceStableLocked()) {
                ResetSourceStabilityLocked();
                m_sourcePhase = "handshaking";
                ReleaseSRWLockExclusive(&m_ctrlLock);
                resetPrewarmIfIdle();
                return;
            }
        }
        if (needSrcGate && stableScId) {
            // Bind exact verified SwapChain BEFORE Entering Recording (`§2.2`: prevents dual-SwapChain race!).
            m_sessionScIdentity.store(stableScId, std::memory_order_release);
            m_sessionRhi = activeRhi;
        }
        if (activeRhi == 11 || activeRhi == 12) {
            const bool zc = (activeRhi == 12) ? m_d3d12.IsUsingZeroCopy() : m_d3d11.IsUsingZeroCopy();
            if (zc || !(activeRhi == 12 ? m_d3d12.GetZeroCopyFallbackReason() : m_d3d11.GetZeroCopyFallbackReason()).empty()) {
                LatchBackendMetadataLocked(activeRhi, zc);
            }
        }
        m_gtDeadline.store(0, std::memory_order_release);
        m_pendingOffLockPrewarm          = false;
        m_pendingReadbackProbeWarmup     = false;
        m_pendingDetAudioArm             = false;
        m_tickAtStart                    = m_gameTickSeq.load(std::memory_order_acquire);
        m_lastCapturedTick               = m_tickAtStart;
        m_hasCapturedTickAnchor          = false;
        m_hasCommittedPresent            = false;
        m_hadTickRollbackSinceLastCommit = false;
        ResetTickSyncForSessionStartLocked();
        m_lastGameTickQpcUs.store(NowQpcUs(), std::memory_order_release);
        m_sourcePhase = needSrcGate ? "locked" : "idle";
        MarkRecordingArmedLocked();
        m_state.store(SessionState::Recording, std::memory_order_release);
        if (m_camSeqController.HasActiveWork()) {
            m_camSeqController.NotifyCaptureStartedAsync(sid);
        }
    }
    ReleaseSRWLockExclusive(&m_ctrlLock);
}

DWORD WINAPI CaptureManager::WorkerThreadProc(LPVOID param) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    auto* self = static_cast<CaptureManager*>(param);
    self->m_workerThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    self->m_workerRunning.store(true, std::memory_order_release);
    self->m_windowGuard.UpdateEventHookOnWorker();

    HANDLE waits[2] = { self->m_workerWakeEvt, self->m_shutdownEvt };

    while (!self->m_shuttingDown.load(std::memory_order_acquire)) {
        WaitForMultipleObjects(2, waits, FALSE, 25);
        if (Ue4ssBridge::Instance().HasFallbackTeardowns()) {
            Ue4ssBridge::Instance().DrainReadyFallbackTeardownsOnWorker();
        }
        if (self->m_shuttingDown.load(std::memory_order_acquire)) break;

        self->m_windowGuard.UpdateEventHookOnWorker();
        if (self->m_windowGuard.IsStickyBottomActive()) {
            const bool forceNow = self->m_stickyWindowCheckPending.exchange(false, std::memory_order_acq_rel);
            HWND hwndHint = nullptr;
            AcquireSRWLockShared(&self->m_ctrlLock);
            hwndHint = self->m_lastObservedHwnd;
            ReleaseSRWLockShared(&self->m_ctrlLock);
            self->m_windowGuard.MaintainStickyBottom(hwndHint, forceNow);
        }

        // Post-Unreal-init OR transient-drain retry late-attach safety fallback:
        // retries cleanly once any prior draining probe exits, and NEVER latches done on transient rejection.
        if (!self->m_postInitLateFallbackDone.load(std::memory_order_acquire)) {
            const uint64_t nowMs    = GetTickCount64();
            const bool retryNeed    = self->m_lateFallbackRetryNeeded.load(std::memory_order_acquire);
            const uint64_t initMs   = self->m_ue4ssUnrealInitTickMs.load(std::memory_order_acquire);
            const uint32_t delayMs  = self->m_postInitLateFallbackDelayMs.load(std::memory_order_acquire);
            const bool postInitDue  = (initMs != 0 && nowMs - initMs >= delayMs);
            if (retryNeed || postInitDue) {
                if (EarlyObserver::Instance().HasObservedFirstGraphicsCreation() || EarlyObserver::Instance().HasSwapChainHooks()) {
                    self->m_postInitLateFallbackDone.store(true, std::memory_order_release);
                    self->m_lateFallbackRetryNeeded.store(false, std::memory_order_release);
                } else if (!EarlyObserver::Instance().IsLateProbeDraining() && (nowMs - self->m_lastLateRetryTickMs >= 50)) {
                    self->m_lastLateRetryTickMs = nowMs;
                    const bool markAud = retryNeed ? self->m_lateFallbackRetryMarkAudio.load(std::memory_order_acquire) : true;
                    std::string lateDiag;
                    const bool lateOk = EarlyObserver::Instance().RunIsolatedLateAttachFallback(self, markAud, lateDiag);
                    const bool transientReject =
                        (lateDiag == "late_attach_probe_previous_still_draining") ||
                        (lateDiag == "late_attach_probe_timeout") ||
                        (lateDiag == "late_attach_probe_cancelled");
                    if (!transientReject) {
                        self->m_postInitLateFallbackDone.store(true, std::memory_order_release);
                        self->m_lateFallbackRetryNeeded.store(false, std::memory_order_release);
                    } else {
                        self->m_lateFallbackRetryNeeded.store(true, std::memory_order_release);
                    }
                    if (lateOk) {
                        self->m_hooksInstalled.store(true, std::memory_order_release);
                        AcquireSRWLockExclusive(&self->m_ctrlLock);
                        self->m_hookDiag += " " + lateDiag;
                        ReleaseSRWLockExclusive(&self->m_ctrlLock);
                    }
                }
            }
        }

        if (!self->m_detAudioBeginInFlight.load(std::memory_order_acquire) &&
            !self->m_sessionActivateInFlight.load(std::memory_order_acquire))
        {
            if (self->m_state.load(std::memory_order_acquire) == SessionState::Starting) {
                self->TryCompleteStartingGateOnWorker();
            }
            const auto state = self->m_state.load();
            if (state == SessionState::Starting && self->m_gtDeadline.load() && GetTickCount64() >= self->m_gtDeadline.load()) {
                bool needActivateHdrDetAudio = false;
                uint64_t hdrFallbackSid = 0;
                AcquireSRWLockExclusive(&self->m_ctrlLock);
                if (self->m_state.load() == SessionState::Starting && self->m_gtDeadline.load() &&
                    GetTickCount64() >= self->m_gtDeadline.load()) {
                    self->m_gtDeadline.store(0);
                    if (self->m_hdrProbeOnly.load(std::memory_order_acquire)) {
                        // Best-effort HDR probe when no GameThread tick arrived in time: fall back to DXGI color space!
                        self->m_hdrProbeOnly.store(false, std::memory_order_release);
                        hdrFallbackSid = self->m_sessionId.load(std::memory_order_acquire);
                        self->m_gtController.ClearPendingWorkForSession(hdrFallbackSid);
                        self->m_engineHandshakeDone = true;
                        const int hdrRhi = (self->m_liveRhi.load(std::memory_order_acquire) != 0)
                            ? self->m_liveRhi.load(std::memory_order_acquire)
                            : self->m_sessionRhi.load(std::memory_order_relaxed);
                        const bool hdrAlreadyZc = (hdrRhi == 12) ? self->m_d3d12.IsUsingZeroCopy()
                            : (hdrRhi == 11 ? self->m_d3d11.IsUsingZeroCopy() : false);
                        const bool hdrWantZc =
                            self->m_req.enableZeroCopy &&
                            (self->m_req.encoder == "auto" || self->m_req.encoder == "nvenc" || self->m_req.encoder == "zerocopy") &&
                            self->m_req.skipInitialFrames == 0 && !self->m_req.triggerOnMotion &&
                            self->m_prewarmHint.canPrewarmEncoder &&
                            self->m_prewarmHint.width >= 64u && self->m_prewarmHint.height >= 64u &&
                            !hdrAlreadyZc;
                        const bool hdrWantRbProbe =
                            !hdrWantZc &&
                            (hdrRhi == 11 || hdrRhi == 12) &&
                            self->m_prewarmHint.width >= 64u && self->m_prewarmHint.height >= 64u &&
                            !hdrAlreadyZc;
                        if (self->m_needSourceSizeGate) {
                            const uint32_t remMs = (self->m_req.engineAckTimeoutMs > 1000u)
                                ? (self->m_req.engineAckTimeoutMs - 1000u)
                                : self->m_req.engineAckTimeoutMs;
                            self->m_gtDeadline.store(GetTickCount64() + remMs, std::memory_order_release);
                        } else if (hdrWantZc || hdrWantRbProbe) {
                            self->m_pendingOffLockPrewarm      = hdrWantZc;
                            self->m_pendingReadbackProbeWarmup = hdrWantRbProbe;
                            if (self->m_sessionDetAudioUsed) {
                                self->m_pendingDetAudioArm = true;
                            }
                            self->m_sourcePhase = "prewarming";
                            if (self->m_workerWakeEvt) SetEvent(self->m_workerWakeEvt);
                        } else if (self->m_sessionDetAudioUsed) {
                            needActivateHdrDetAudio = true;
                        } else {
                            self->m_tickAtStart                    = self->m_gameTickSeq.load(std::memory_order_acquire);
                            self->m_lastCapturedTick               = self->m_tickAtStart;
                            self->m_hasCapturedTickAnchor          = false;
                            self->m_hasCommittedPresent            = false;
                            self->m_hadTickRollbackSinceLastCommit = false;
                            self->ResetTickSyncForSessionStartLocked();
                            self->m_lastGameTickQpcUs.store(NowQpcUs(), std::memory_order_release);
                            self->MarkRecordingArmedLocked();
                            self->m_state.store(SessionState::Recording, std::memory_order_release);
                            if (self->m_camSeqController.HasActiveWork()) {
                                self->m_camSeqController.NotifyCaptureStartedAsync(hdrFallbackSid);
                            }
                        }
                    } else {
                        const uint64_t timedOutSid = self->m_sessionId.load(std::memory_order_acquire);
                        self->m_gtController.ClearPendingWorkForSession(timedOutSid);
                        self->m_camSeqController.CancelPendingSession(timedOutSid);
                        const bool isSourceTimeout = self->m_needSourceSizeGate && self->m_engineHandshakeDone;
                        self->m_lastError = isSourceTimeout
                            ? ("source_size_timeout: SwapChain did not stabilize at " +
                               std::to_string(self->m_req.sourceWidth) + "x" + std::to_string(self->m_req.sourceHeight) +
                               " (live=" + std::to_string(self->m_liveWidth.load(std::memory_order_relaxed)) + "x" +
                               std::to_string(self->m_liveHeight.load(std::memory_order_relaxed)) + ")")
                            : "engine_ack_timeout";
                        self->m_stopReason = isSourceTimeout ? "source_size_timeout" : "engine_ack_timeout";
                        self->m_abortDrain.store(true);
                        self->m_state.store(SessionState::Draining);
                        self->m_stopRequested.store(true);
                        self->ClearTickSyncActiveLocked();
                        self->m_stopBoundaryIdx.store(0);
                    }
                }
                ReleaseSRWLockExclusive(&self->m_ctrlLock);
                if (self->m_stopRequested.load(std::memory_order_acquire) && self->m_presentTickAckEvt) {
                    SetEvent(self->m_presentTickAckEvt);
                }
                if (needActivateHdrDetAudio) {
                    DeterministicAudioManager::Instance().ActivateSessionVirtualization(hdrFallbackSid);
                    AcquireSRWLockExclusive(&self->m_ctrlLock);
                    if (self->m_state.load(std::memory_order_acquire) == SessionState::Starting &&
                        self->m_sessionId.load(std::memory_order_acquire) == hdrFallbackSid &&
                        !self->m_stopRequested.load(std::memory_order_acquire) &&
                        !self->m_shuttingDown.load(std::memory_order_acquire) &&
                        !self->m_modUnloading.load(std::memory_order_acquire))
                    {
                        self->m_tickAtStart                    = self->m_gameTickSeq.load(std::memory_order_acquire);
                        self->m_lastCapturedTick               = self->m_tickAtStart;
                        self->m_hasCapturedTickAnchor          = false;
                        self->m_hasCommittedPresent            = false;
                        self->m_hadTickRollbackSinceLastCommit = false;
                        self->ResetTickSyncForSessionStartLocked();
                        self->m_lastGameTickQpcUs.store(NowQpcUs(), std::memory_order_release);
                        self->MarkRecordingArmedLocked();
                        self->m_state.store(SessionState::Recording, std::memory_order_release);
                        if (self->m_camSeqController.HasActiveWork()) {
                            self->m_camSeqController.NotifyCaptureStartedAsync(hdrFallbackSid);
                        }
                    }
                    ReleaseSRWLockExclusive(&self->m_ctrlLock);
                }
            }
            if (state == SessionState::Recording && self->m_req.pacing == PacingMode::OnePerGameTick) {
                const uint64_t lastTickUs = self->m_lastGameTickQpcUs.load(std::memory_order_acquire);
                const uint64_t nowUs      = NowQpcUs();
                uint64_t effStallMs       = self->m_req.gameTickStallTimeoutMs;
                if (self->m_sessionDetAudioUsed &&
                    DeterministicAudioManager::Instance().HasInFlightStepWait(self->m_sessionId.load(std::memory_order_acquire)))
                {
                    effStallMs = std::max<uint64_t>(effStallMs, 2000ull + 2ull * self->m_req.audioStepProgressTimeoutMs);
                }
                const uint64_t timeoutUs  = effStallMs * 1000ULL;
                if (lastTickUs > 0 && nowUs >= lastTickUs && (nowUs - lastTickUs) >= timeoutUs) {
                    AcquireSRWLockExclusive(&self->m_ctrlLock);
                    if (self->m_state.load(std::memory_order_acquire) == SessionState::Recording &&
                        self->m_req.pacing == PacingMode::OnePerGameTick &&
                        !self->m_pacingDegraded)
                    {
                        const uint64_t latestTickUs = self->m_lastGameTickQpcUs.load(std::memory_order_acquire);
                        if (latestTickUs > 0 && nowUs >= latestTickUs && (nowUs - latestTickUs) >= timeoutUs) {
                            if (self->m_req.allowPresentFallback) {
                                self->m_pacingDegraded = true;
                                self->m_pacingDegradedAtomic.store(true, std::memory_order_release);
                                if (self->m_presentTickAckEvt) SetEvent(self->m_presentTickAckEvt);
                                if (self->m_sessionDetAudioUsed) {
                                    DeterministicAudioManager::Instance().SetPacingDegraded(self->m_sessionId.load(std::memory_order_acquire), true);
                                }
                                if (self->m_pacingNote.empty()) {
                                    self->m_pacingNote = "game_tick_degraded_to_present_opt_in";
                                }
                            } else {
                                self->m_pacingNote = "game_tick_stalled_no_ticks";
                                if (self->m_lastError.empty()) {
                                    self->m_lastError = "game_tick_stalled_no_ticks: GameThread tick timeout exceeded";
                                }
                                self->m_stopReason = "game_tick_stalled_no_ticks";
                                self->m_abortDrain.store(true, std::memory_order_release);
                                const auto reg = self->m_submittedToRing.load(std::memory_order_acquire);
                                const auto bnd = reg ? reg - 1 : 0;
                                self->m_stopBoundaryIdx.store(std::min(self->m_stopBoundaryIdx.load(), bnd), std::memory_order_release);
                                self->m_state.store(SessionState::Draining, std::memory_order_release);
                                self->m_stopRequested.store(true, std::memory_order_release);
                                self->ClearTickSyncActiveLocked();
                                if (self->m_sessionStopEvt)    SetEvent(self->m_sessionStopEvt);
                                if (self->m_presentTickAckEvt) SetEvent(self->m_presentTickAckEvt);
                                if (self->m_verdictEvt)        SetEvent(self->m_verdictEvt);
                            }
                        }
                    }
                    ReleaseSRWLockExclusive(&self->m_ctrlLock);
                }
            }
            const auto liveState = self->m_state.load(std::memory_order_acquire);
            if (liveState == SessionState::Recording || liveState == SessionState::Draining) {
                const int rhi = (self->m_sessionRhi.load() != 0) ? self->m_sessionRhi.load() : self->m_liveRhi.load(std::memory_order_acquire);

                auto rbCb = [self](const MappedReadbackFrame& rf) {
                    if (!self->m_abortDrain.load(std::memory_order_acquire) &&
                        (self->m_req.maxFrames == 0 || self->m_acceptedFrames.load(std::memory_order_relaxed) < self->m_req.maxFrames))
                    {
                        self->ProcessHarvestedFrame(rf);
                    }
                };
                auto zcCb = [self, rhi](const ZeroCopyReadyFrame& zf) {
                    if (!self->m_abortDrain.load(std::memory_order_acquire) &&
                        (self->m_req.maxFrames == 0 || self->m_acceptedFrames.load(std::memory_order_relaxed) < self->m_req.maxFrames))
                    {
                        self->ProcessZeroCopyFrame(zf, rhi);
                    } else {
                        if (rhi == 12) self->m_d3d12.DiscardZeroCopySlot(zf);
                        else           self->m_d3d11.DiscardZeroCopySlot(zf);
                    }
                };

                if (rhi == 12) {
                    if (!self->m_d3d12.HarvestCompletedFrames(false, rbCb, zcCb)) {
                        const std::string herr = self->m_d3d12.GetLastHarvestError();
                        AcquireSRWLockExclusive(&self->m_ctrlLock);
                        if (!herr.empty() && self->m_lastError.empty()) self->m_lastError = herr;
                        self->m_stopReason = "harvest_failed";
                        ReleaseSRWLockExclusive(&self->m_ctrlLock);
                        self->m_abortDrain.store(true, std::memory_order_release);
                        self->RequestStopInternal("harvest_failed");
                    }
                } else if (rhi == 11) {
                    if (!self->m_d3d11.ConsumeFrames(false, rbCb, zcCb)) {
                        const std::string herr = self->m_d3d11.GetLastHarvestError();
                        if (!herr.empty()) {
                            AcquireSRWLockExclusive(&self->m_ctrlLock);
                            if (self->m_lastError.empty()) self->m_lastError = herr;
                            self->m_stopReason = "harvest_failed";
                            ReleaseSRWLockExclusive(&self->m_ctrlLock);
                        }
                        self->m_abortDrain.store(true, std::memory_order_release);
                        self->RequestStopInternal("harvest_failed");
                    }
                }

                if (self->m_stopRequested.load(std::memory_order_acquire) && !self->m_publishing.load()) {
                    self->FinalizeRecordingOnWorker("stopped");
                }
            }
        }
        if (!self->m_camSeqController.WantsPeHooks() && self->m_ue4ssHostLoaded.load(std::memory_order_acquire)) {
            if (Ue4ssBridge::Instance().AreCamSeqHooksRegistered()) {
                Ue4ssBridge::Instance().SetCamSeqHooksEnabled(false);
            }
        }
        self->m_workerSweepSeq.fetch_add(1, std::memory_order_release);
    }

    if (self->m_state.load() == SessionState::Recording || self->m_state.load() == SessionState::Draining || self->m_state.load() == SessionState::Starting) {
        const ULONGLONG shutWaitEnd = GetTickCount64() + 10000u;
        while (self->m_publishing.load(std::memory_order_acquire) ||
               self->m_sessionActivateInFlight.load(std::memory_order_acquire) ||
               self->m_detAudioBeginInFlight.load(std::memory_order_acquire))
        {
            const ULONGLONG now = GetTickCount64();
            if (now >= shutWaitEnd) break;
            if (self->m_activateDoneEvt && (self->m_sessionActivateInFlight.load(std::memory_order_acquire) ||
                                            self->m_detAudioBeginInFlight.load(std::memory_order_acquire))) {
                WaitForSingleObject(self->m_activateDoneEvt, static_cast<DWORD>(std::min<ULONGLONG>(10u, shutWaitEnd - now)));
            } else {
                Sleep(1);
            }
        }
        bool workerCanFinalize = false;
        AcquireSRWLockExclusive(&self->m_ctrlLock);
        if (!self->m_publishing.load(std::memory_order_acquire) &&
            !self->m_sessionActivateInFlight.load(std::memory_order_acquire) &&
            !self->m_detAudioBeginInFlight.load(std::memory_order_acquire))
        {
            workerCanFinalize = true;
        } else {
            // F-P2-06: Delegate finalization ownership atomically to the late-returning activation thread.
            self->m_deferredActivationCleanupSid = self->m_sessionId.load(std::memory_order_acquire);
        }
        ReleaseSRWLockExclusive(&self->m_ctrlLock);
        if (workerCanFinalize) {
            self->FinalizeRecordingOnWorker("shutdown");
        }
    }
    if (Ue4ssBridge::Instance().HasFallbackTeardowns()) {
        Ue4ssBridge::Instance().DrainReadyFallbackTeardownsOnWorker();
    }
    self->m_windowGuard.UpdateEventHookOnWorker(true);
    self->m_workerRunning.store(false, std::memory_order_seq_cst);
    self->m_workerThreadId.store(0, std::memory_order_release);
    if (self->m_deferredShutdownCleanupPending.load(std::memory_order_seq_cst)) {
        self->CompleteDeferredShutdown();
    }
    return 0;
}

DWORD WINAPI CaptureManager::EncoderWriteThreadProc(LPVOID param) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    auto* self = static_cast<CaptureManager*>(param);
    self->m_encThreadId.store(GetCurrentThreadId(), std::memory_order_release);

    HANDLE waits[2] = { self->m_encWakeEvt, self->m_shutdownEvt };

    while (!self->m_shuttingDown.load(std::memory_order_acquire)) {
        WaitForMultipleObjects(2, waits, FALSE, 25);
        if (self->m_shuttingDown.load(std::memory_order_acquire)) break;

        while (true) {
            AcquireSRWLockExclusive(&self->m_encQueueLock);
            if (self->m_encReadyCount == 0) {
                ReleaseSRWLockExclusive(&self->m_encQueueLock);
                break;
            }
            uint32_t rIdx = self->m_encReadIdx;
            if (!self->m_encQueue[rIdx].ready) {
                ReleaseSRWLockExclusive(&self->m_encQueueLock);
                break;
            }
            const uint8_t* ptr         = self->m_encQueue[rIdx].data.data();
            const size_t   sz          = self->m_encQueue[rIdx].size;
            const int64_t  ptsUs       = self->m_encQueue[rIdx].ptsUs;
            ReleaseSRWLockExclusive(&self->m_encQueueLock);

            std::string wrErr;
            if (self->m_encoder.IsRunning()) {
                bool writeOk = self->m_encoder.WriteFrame(ptr, sz, ptsUs, wrErr);
                if (writeOk) self->m_encodedFrames.store(self->m_encoder.GetFramesWritten());
                if (!writeOk) {
                    AcquireSRWLockExclusive(&self->m_ctrlLock);
                    if (self->m_lastError.empty()) self->m_lastError = wrErr;
                    self->m_stopReason = "pipe_write_error";
                    ReleaseSRWLockExclusive(&self->m_ctrlLock);
                    self->m_abortDrain.store(true, std::memory_order_release);
                    self->RequestStopInternal("pipe_write_error");
                }
            }

            AcquireSRWLockExclusive(&self->m_encQueueLock);
            self->m_encQueue[rIdx].ready       = false;


            const uint32_t activeSlots = std::clamp<uint32_t>(self->m_activeEncQueueSlots, 1u, kEncQueueSlots);
            self->m_encReadIdx = (self->m_encReadIdx + 1) % activeSlots;
            if (self->m_encReadyCount > 0) --self->m_encReadyCount;
            ReleaseSRWLockExclusive(&self->m_encQueueLock);
            SetEvent(self->m_encSpaceEvt);
        }
    }
    self->m_encThreadRunning.store(false, std::memory_order_seq_cst);
    self->m_encThreadId.store(0, std::memory_order_release);
    if (self->m_deferredShutdownCleanupPending.load(std::memory_order_seq_cst)) {
        self->CompleteDeferredShutdown();
    }
    return 0;
}

DWORD WINAPI CaptureManager::PipeServerThreadProc(LPVOID param) {
    auto* self = static_cast<CaptureManager*>(param);
    self->m_pipeThreadId.store(GetCurrentThreadId(), std::memory_order_release);

    // Local-Only Current-Owner + Administrators + System DACL (`S6`)!
    PSECURITY_DESCRIPTOR pSD = nullptr;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OW)",
        SDDL_REVISION_1, &pSD, nullptr);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength              = sizeof(sa);
    sa.lpSecurityDescriptor = pSD;
    sa.bInheritHandle       = FALSE;

    HANDLE ioEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    while (!self->m_shuttingDown.load(std::memory_order_acquire)) {
        HANDLE hPipe = CreateNamedPipeW(
            self->m_pipeName.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            4,
            64 * 1024,
            64 * 1024,
            200,
            pSD ? &sa : nullptr);

        if (hPipe == INVALID_HANDLE_VALUE) {
            if (WaitForSingleObject(self->m_shutdownEvt, 100) == WAIT_OBJECT_0) break;
            continue;
        }

        ResetEvent(ioEvt);
        OVERLAPPED ovConn{};
        ovConn.hEvent = ioEvt;
        BOOL connected = ConnectNamedPipe(hPipe, &ovConn);
        if (!connected) {
            DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            } else if (err == ERROR_IO_PENDING) {
                DWORD dummy = 0;
                connected = OverlappedWaitWithTimeout(hPipe, ovConn, self->m_shutdownEvt, INFINITE, dummy) ? TRUE : FALSE;
            }
        }

        if (connected && !self->m_shuttingDown.load(std::memory_order_acquire)) {
            // Bounded overlapped ReadFile (max 64 KB, 3000 ms deadline — hung clients NEVER block RPC! `S6`)
            std::string req;
            char buf[8192];
            bool readOk = false;
            while (req.size() <= 64 * 1024) {
                ResetEvent(ioEvt);
                OVERLAPPED ovRd{};
                ovRd.hEvent = ioEvt;
                DWORD nRead = 0;
                BOOL ok = ReadFile(hPipe, buf, sizeof(buf), &nRead, &ovRd);
                DWORD err = ok ? ERROR_SUCCESS : GetLastError();
                if (!ok && err == ERROR_IO_PENDING) {
                    HANDLE hWait[2] = { ioEvt, self->m_shutdownEvt };
                    DWORD w = WaitForMultipleObjects(2, hWait, FALSE, 3000);
                    if (w == WAIT_OBJECT_0) {
                        ok  = GetOverlappedResult(hPipe, &ovRd, &nRead, FALSE);
                        err = ok ? ERROR_SUCCESS : GetLastError();
                    } else {
                        CancelIoEx(hPipe, &ovRd);
                        GetOverlappedResult(hPipe, &ovRd, &nRead, TRUE);
                        break;
                    }
                }
                if (ok) {
                    req.append(buf, nRead);
                    readOk = true;
                    break;
                }
                if (err == ERROR_MORE_DATA) {
                    req.append(buf, nRead);
                    continue;
                }
                break;
            }

            if (readOk && !req.empty()) {
                std::string resp = self->HandleJsonCommand(req);
                ResetEvent(ioEvt);
                OVERLAPPED ovWr{};
                ovWr.hEvent = ioEvt;
                DWORD nWritten = 0;
                bool wroteOk = WriteFile(hPipe, resp.data(), static_cast<DWORD>(resp.size()), &nWritten, &ovWr) != 0;
                if (!wroteOk && GetLastError() == ERROR_IO_PENDING) {
                    wroteOk = OverlappedWaitWithTimeout(hPipe, ovWr, self->m_shutdownEvt, 3000, nWritten);
                }
                // Wait up to 500ms for client to drain the reply and close its pipe handle (`ERROR_BROKEN_PIPE`) BEFORE
                // calling `DisconnectNamedPipe`, which would otherwise discard unread kernel pipe bytes (`Correctness #5`)!
                if (wroteOk) {
                    ResetEvent(ioEvt);
                    OVERLAPPED ovAck{};
                    ovAck.hEvent = ioEvt;
                    char ackByte = 0;
                    DWORD nAck   = 0;
                    if (!ReadFile(hPipe, &ackByte, 1, &nAck, &ovAck) && GetLastError() == ERROR_IO_PENDING) {
                        OverlappedWaitWithTimeout(hPipe, ovAck, self->m_shutdownEvt, 500, nAck);
                    }
                }
            }
        }
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
    }

    if (ioEvt) CloseHandle(ioEvt);
    if (pSD) LocalFree(pSD);
    self->m_pipeThreadRunning.store(false, std::memory_order_seq_cst);
    self->m_pipeThreadId.store(0, std::memory_order_release);
    if (self->m_deferredShutdownCleanupPending.load(std::memory_order_seq_cst)) {
        self->CompleteDeferredShutdown();
    }
    return 0;
}

std::string CaptureManager::HandleJsonCommand(const std::string& jsonReq) {
    if (jsonReq.size() > 64 * 1024) {
        return "{\"ok\":false,\"error\":\"RPC request exceeds 64KB limit\"}";
    }

    std::string op = "status";
    bool invalidKey = false;
    const auto opPos = FindMemberValue(jsonReq, "op", &invalidKey);
    if (invalidKey) return R"({"ok":false,"error":"invalid_top_level_json_key"})";
    if (opPos != std::string::npos && !DecodeJsonStringAt(jsonReq, opPos, op)) {
        return "{\"ok\":false,\"error\":\"invalid_op_json_string\"}";
    }

    if (op == "ping") {
        return std::string("{\"ok\":true,\"pid\":") + std::to_string(GetCurrentProcessId()) +
               ",\"pipe\":\"" + JsonEscape(WToUtf8(m_pipeName)) + "\"}";
    }

    if (op == "monitors") {
        return CaptureWindowSession::BuildMonitorsJson();
    }

    if (op == "self_test") {
        float maxErr = 0.0f, minStep = 0.0f;
        bool srgbOk = simd::VerifyAvx2SrgbMonotonicAndAccurate(maxErr, minStep);
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
            "{\"ok\":%s,\"avx2\":%s,\"srgb_monotonic_ok\":%s,\"srgb_max_abs_err\":%.8f,\"srgb_min_step\":%.8f}",
            srgbOk ? "true" : "false",
            simd::CpuSupportsAvx2F16cFma() ? "true" : "false",
            srgbOk ? "true" : "false",
            maxErr, minStep);
        return buf;
    }

    if (op == "probe_encoders") {
        int rhi = m_liveRhi.load(std::memory_order_acquire);
        bool hasCaps = false;
        RuntimeGpuCapabilities caps{};
        if (rhi == 12 && m_d3d12.HasCapabilities()) {
            caps    = m_d3d12.GetCapabilities();
            hasCaps = true;
        } else if (m_d3d11.HasCapabilities()) {
            caps    = m_d3d11.GetCapabilities();
            hasCaps = true;
        } else if (m_d3d12.HasCapabilities()) {
            caps    = m_d3d12.GetCapabilities();
            hasCaps = true;
        } else {
            // Cold-start probe before first SwapChain Present: inspect primary DXGI hardware adapter safely via temp D3D11 device
            HMODULE hD11 = hook::LoadSystem32Module(L"d3d11.dll");
            auto pCreate11 = hD11 ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(hD11, "D3D11CreateDevice")) : nullptr;
            if (pCreate11) {
                ID3D11Device* tmpDev = nullptr;
                D3D_FEATURE_LEVEL fl{};
                if (SUCCEEDED(pCreate11(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &tmpDev, &fl, nullptr)) && tmpDev) {
                    caps    = ProbeD3D11GpuCapabilities(tmpDev, nullptr);
                    hasCaps = (caps.vendorId != 0);
                    tmpDev->Release();
                }
            }
        }
        std::wstring ff = EncoderPipe::ResolveFfmpegExecutable(L"", m_modRoot);
        auto encs = EncoderPipe::ProbeAvailableEncoders(ff, caps.vendorId, caps.adapterLuid);
        std::ostringstream oss;
        oss << "{\"ok\":true,\"ffmpeg_path\":\"" << JsonEscape(WToUtf8(ff)) << "\",\"vendor_id\":" << caps.vendorId
            << ",\"cpu_avx2\":" << (simd::CpuSupportsAvx2F16cFma() ? "true" : "false")
            << ",\"encoders\":[";
        bool first = true;
        if (caps.supportsD3D12ZeroCopy) {
            oss << "\"nvenc_d3d12_zerocopy\"";
            first = false;
        }
        if (caps.supportsD3D11ZeroCopy) {
            if (!first) oss << ",";
            oss << "\"nvenc_d3d11_zerocopy\"";
            first = false;
        }
        for (size_t i = 0; i < encs.size(); ++i) {
            if (!first) oss << ",";
            first = false;
            oss << "\"" << JsonEscape(encs[i]) << "\"";
        }
        oss << "]";
        if (hasCaps) {
            oss << ",\"gpu_capabilities\":" << CapabilitiesToJson(caps);
        }
        oss << "}";
        return oss.str();
    }

    if (op == "window_ctl") {
        std::string mode = "query";
        bool forceFg = false;
        bool stickyArg = false;
        const bool hasStickyArg = ExtractJsonBool(jsonReq, "sticky", stickyArg);
        bool unfocusedGuardArg = false;
        const bool hasUnfocusedGuardArg = ExtractJsonBool(jsonReq, "unfocused_guard", unfocusedGuardArg);
        bool includeSiblings = false;
        ExtractJsonBool(jsonReq, "include_siblings", includeSiblings);
        double restoreFgNum = 0.0;
        HWND restoreFgHwnd = nullptr;
        if (ExtractJsonNumber(jsonReq, "restore_fg_hwnd", restoreFgNum) &&
            std::isfinite(restoreFgNum) && restoreFgNum > 0.0) {
            restoreFgHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(static_cast<uint64_t>(restoreFgNum)));
        }
        ExtractJsonString(jsonReq, "mode", mode);
        ExtractJsonBool(jsonReq, "force_if_foreground", forceFg);
        if (hasUnfocusedGuardArg) {
            BackgroundInputGuard::Instance().SetUnfocusedGuard(unfocusedGuardArg);
        }
        const bool enableSticky = hasStickyArg ? stickyArg : (mode == "unocclude_bottom" && forceFg);
        const bool disarmOnKeep = (mode == "keep") && hasStickyArg && !stickyArg;
        HWND hwndHint = nullptr;
        AcquireSRWLockShared(&m_ctrlLock);
        hwndHint = m_lastObservedHwnd;
        ReleaseSRWLockShared(&m_ctrlLock);
        auto retryWinRestore = [&]() -> bool {
            if (!m_windowSession.HasActiveModification()) return true;
            bool usedTakeover = false;
            const bool ok = RestoreWindowSessionWithTakeover(m_sessionId.load(std::memory_order_acquire), &usedTakeover);
            AcquireSRWLockExclusive(&m_ctrlLock);
            if (m_hasLatchedWinSessionSnap) {
                m_latchedWinSessionSnap.restorePending = !ok;
                if (ok) {
                    m_latchedWinSessionSnap.active    = false;
                    m_latchedWinSessionSnap.lockArmed = false;
                    if (usedTakeover) m_sourcePhase = "user_takeover";
                    else if (m_sourcePhase == "locked") m_sourcePhase = "restored";
                }
            }
            ReleaseSRWLockExclusive(&m_ctrlLock);
            return ok;
        };
        const bool winSessRestored = (mode == "restore") ? retryWinRestore() : true;
        WindowStatus ws = (mode == "query")
            ? m_windowGuard.Query(hwndHint)
            : m_windowGuard.ApplyMode(mode, hwndHint, forceFg, enableSticky, restoreFgHwnd, includeSiblings, disarmOnKeep);
        if (ws.stickyBottom && mode != "query") {
            m_stickyWindowCheckPending.store(true, std::memory_order_release);
            WakeWorker();
        }
        const bool rpcOk = ws.found && ws.actionOk && winSessRestored;
        std::ostringstream oss;
        oss << "{\"ok\":" << (rpcOk ? "true" : "false")
            << ",\"found\":" << (ws.found ? "true" : "false")
            << ",\"zorder_applied\":" << (ws.zorderApplied ? "true" : "false")
            << ",\"sticky_bottom\":" << (ws.stickyBottom ? "true" : "false")
            << ",\"unfocused_guard\":" << (BackgroundInputGuard::Instance().IsUnfocusedGuardActive() ? "true" : "false")
            << ",\"unfocused_guard_persistent\":" << (BackgroundInputGuard::Instance().IsPersistentUnfocusedGuardActive() ? "true" : "false")
            << ",\"cloaked\":" << (ws.cloaked ? "true" : "false")
            << ",\"hwnd\":" << ws.hwnd
            << ",\"visible\":" << (ws.visible ? "true" : "false")
            << ",\"iconic\":" << (ws.iconic ? "true" : "false")
            << ",\"foreground\":" << (ws.foreground ? "true" : "false")
            << ",\"width\":" << ws.width << ",\"height\":" << ws.height
            << ",\"mode\":\"" << JsonEscape(ws.appliedMode) << "\""
            << ",\"class_name\":\"" << JsonEscape(ws.className) << "\"";
    if (!winSessRestored) {
            oss << ",\"window_session_restore_pending\":true,\"error\":\"window_session_restore_pending\"";
        }
        oss << ",\"title\":\"" << JsonEscape(ws.title) << "\"}";
        return oss.str();
    }

    if (op == "audio_start") {
        std::string outP;
        double maxSec = 3600.0;
        double pidNum = 0.0;
        ExtractJsonString(jsonReq, "output_path", outP);
        ExtractJsonNumber(jsonReq, "duration_sec", maxSec);
        ExtractJsonNumber(jsonReq, "target_pid", pidNum);
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (m_modUnloading.load(std::memory_order_acquire)) {
            ReleaseSRWLockExclusive(&m_ctrlLock);
            return R"({"ok":false,"error":"mod_unloading"})";
        }
        auto state = m_state.load();
        if (m_sessionAudioUsed && (state == SessionState::Starting || state == SessionState::Recording || state == SessionState::Draining)) {
            ReleaseSRWLockExclusive(&m_ctrlLock);
            return R"({"ok":false,"capture_audio_active":true,"error":"video_session_owns_audio"})";
        }
        std::string err;
        bool ok = m_audioRecorder.Start(static_cast<uint32_t>(pidNum > 0 ? pidNum : 0), Utf8ToW(outP), maxSec, err);
        AudioCaptureStats as = m_audioRecorder.GetStats();
        const bool audBusyNow = m_audioRecorder.IsActive();
        ReleaseSRWLockExclusive(&m_ctrlLock);
        if (!ok) {
            return std::string("{\"ok\":false,\"capture_audio_active\":") +
                   (audBusyNow ? "true" : "false") +
                   ",\"error\":\"" + JsonEscape(err) + "\"}";
        }
        return std::string("{\"ok\":true,\"active\":true,\"start_qpc_us\":") + std::to_string(as.startQpcUs) +
               ",\"output_path\":\"" + JsonEscape(WToUtf8(as.outputPath)) + "\"}";
    }

    if (op == "audio_stop" || op == "audio_status") {
        AcquireSRWLockExclusive(&m_ctrlLock);
        const auto curState = m_state.load(std::memory_order_acquire);
        const bool videoOwnsAudio =
            (m_sessionAudioUsed || m_sessionDetAudioUsed) &&
            (curState == SessionState::Starting || curState == SessionState::Recording || curState == SessionState::Draining);
        if (op == "audio_stop" && videoOwnsAudio) {
            ReleaseSRWLockExclusive(&m_ctrlLock);
            return R"({"ok":false,"active":true,"capture_audio_active":true,"error":"video_session_owns_audio"})";
        }
        if (op == "audio_status" && m_sessionDetAudioUsed &&
            (curState == SessionState::Starting || curState == SessionState::Recording || curState == SessionState::Draining))
        {
            ReleaseSRWLockExclusive(&m_ctrlLock);
            DetAudioSessionSummary liveAud = DeterministicAudioManager::Instance().GetSummarySnapshot();
            liveAud.gtRhiSyncWaits        = m_gtRhiSyncWaits.load(std::memory_order_relaxed);
            liveAud.gtRhiSyncWaitTotalUs  = m_gtRhiSyncWaitTotalUs.load(std::memory_order_relaxed);
            liveAud.gtRhiSyncWaitMaxUs    = m_gtRhiSyncWaitMaxUs.load(std::memory_order_relaxed);
            liveAud.gtRhiSyncWaitTimeouts = m_gtRhiSyncWaitTimeouts.load(std::memory_order_relaxed);
            return DeterministicAudioManager::BuildEvidenceJson(liveAud);
        }
        bool stopOk = true;
        if (op == "audio_stop") {
            double tms = 5000.0;
            ExtractJsonNumber(jsonReq, "timeout_ms", tms);
            stopOk = m_audioRecorder.Stop(static_cast<uint32_t>(std::clamp(tms, 200.0, 30000.0)));
        }
        AudioCaptureStats as = m_audioRecorder.GetStats();
        ReleaseSRWLockExclusive(&m_ctrlLock);
        char abuf[512]{};
        std::snprintf(
            abuf, sizeof(abuf),
            "{\"ok\":%s,\"active\":%s,\"target_pid\":%u,\"start_qpc_us\":%llu,\"first_nonzero_qpc_us\":%llu,"
            "\"end_qpc_us\":%llu,\"frames_written\":%llu,\"duration_sec\":%.4f,\"peak_db\":%.2f,\"rms_db\":%.2f",
            (stopOk && (as.ok || as.active)) ? "true" : "false",
            as.active ? "true" : "false",
            as.targetPid,
            static_cast<unsigned long long>(as.startQpcUs),
            static_cast<unsigned long long>(as.firstNonZeroQpcUs),
            static_cast<unsigned long long>(as.endQpcUs),
            static_cast<unsigned long long>(as.framesWritten),
            as.durationSec, as.peakDb, as.rmsDb);
        return std::string(abuf) + ",\"first_packet_qpc_us\":" + std::to_string(as.firstPacketQpcUs) +
               ",\"first_device_position\":" + std::to_string(as.firstDevicePosition) + ",\"output_path\":\"" + JsonEscape(WToUtf8(as.outputPath)) +
               "\",\"last_error\":\"" + JsonEscape(as.lastError) + "\"}";
    }

    if (op == "engine_ack") {
        if (!m_allowExternalEngineAckForTest.load(std::memory_order_acquire)) {
            return R"({"ok":false,"error":"external_engine_ack_disabled"})";
        }
        double sid = 0;
        bool applied = false;
        std::string error, detectedCs;
        ExtractJsonString(jsonReq, "error", error);
        ExtractJsonString(jsonReq, "detected_source_color_space", detectedCs);
        if (!ExtractJsonNumber(jsonReq, "session_id", sid) || !ExtractJsonBool(jsonReq, "applied", applied))
            return R"({"ok":false,"error":"invalid_engine_ack"})";
        const bool current = ApplyEngineAckInternal(static_cast<uint64_t>(sid), applied, error, detectedCs, true);
        return current ? R"({"ok":true})" : R"({"ok":false,"error":"stale_engine_ack"})";
    }

    auto retryWinSessionRestoreRpc = [&]() -> bool {
        if (!m_windowSession.HasActiveModification()) return true;
        bool usedTakeover = false;
        const bool ok = RestoreWindowSessionWithTakeover(m_sessionId.load(std::memory_order_acquire), &usedTakeover);
        AcquireSRWLockExclusive(&m_ctrlLock);
        if (m_hasLatchedWinSessionSnap) {
            m_latchedWinSessionSnap.restorePending = !ok;
            if (ok) {
                m_latchedWinSessionSnap.active    = false;
                m_latchedWinSessionSnap.lockArmed = false;
                if (usedTakeover) m_sourcePhase = "user_takeover";
                else if (m_sourcePhase == "locked") m_sourcePhase = "restored";
            }
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
        return ok;
    };

    if (op == "restore_engine") {
        const bool winSessOk = retryWinSessionRestoreRpc();
        EnqueueGtWorkItem(GtWorkItem::Action::Restore, 0);
        return winSessOk
            ? R"({"ok":true,"queued_restore":true})"
            : R"({"ok":false,"queued_restore":true,"error":"window_session_restore_pending"})";
    }

    if (op == "camera_ctl" || op == "sequence_ctl" || op == "trigger_timeline" ||
        op == "camera_status" || op == "restore_camera" || op == "restore_all")
    {
        if (m_modUnloading.load(std::memory_order_acquire) && op != "camera_status") {
            return R"({"ok":false,"error":"mod_unloading"})";
        }
        const bool winSessOk = (op == "restore_all") ? retryWinSessionRestoreRpc() : true;
        std::string resp = m_camSeqController.HandleRpcCommand(op, jsonReq);
        if (op == "restore_all" && !m_gtBridgeActive.load(std::memory_order_acquire)) {
            EnqueueGtWorkItem(GtWorkItem::Action::Restore, 0);
        }
        if (op == "restore_all" && !winSessOk) {
            if (resp.rfind("{\"ok\":true,", 0) == 0) {
                resp.replace(0, 11, "{\"ok\":false,\"error\":\"window_session_restore_pending\",");
            } else if (resp == "{\"ok\":true}") {
                resp = R"({"ok":false,"error":"window_session_restore_pending"})";
            }
        }
        return resp;
    }

    if (op == "start") {
        AcquireSRWLockShared(&m_ctrlLock);
        const uint64_t startGen = m_lifecycleGen;
        const bool unloading = m_modUnloading.load(std::memory_order_acquire);
        const bool sealed = m_startSealed;
        ReleaseSRWLockShared(&m_ctrlLock);
        if (unloading) return R"({"ok":false,"recording":false,"error":"mod_unloading"})";
        if (sealed) return R"({"ok":false,"recording":false,"error":"capture is shutting down"})";
        SessionRequest sreq{};
        std::string sVal;
        double dVal = 0.0;
        bool bVal = false;

        if (FindMemberValue(jsonReq, "request_id") != std::string::npos) {
            if (!ExtractJsonString(jsonReq, "request_id", sVal)) {
                return R"({"ok":false,"recording":false,"error":"invalid_request_id_json_string"})";
            }
            if (!sVal.empty()) sreq.requestId = sVal;
        }
        if (FindMemberValue(jsonReq, "client_request_id") != std::string::npos) {
            if (!ExtractJsonString(jsonReq, "client_request_id", sVal)) {
                return R"({"ok":false,"recording":false,"error":"invalid_client_request_id_json_string"})";
            }
            if (!sVal.empty() && sreq.requestId.empty()) sreq.requestId = sVal;
        }
        if (FindMemberValue(jsonReq, "output_path") != std::string::npos) {
            if (!ExtractJsonString(jsonReq, "output_path", sVal)) {
                return R"({"ok":false,"recording":false,"error":"invalid_output_path_json_string"})";
            }
            sreq.outputPath = Utf8ToW(sVal);
        }
        if (FindMemberValue(jsonReq, "ffmpeg_path") != std::string::npos) {
            if (!ExtractJsonString(jsonReq, "ffmpeg_path", sVal)) {
                return R"({"ok":false,"recording":false,"error":"invalid_ffmpeg_path_json_string"})";
            }
            sreq.ffmpegPath = Utf8ToW(sVal);
        }
        if (ExtractJsonString(jsonReq, "encoder", sVal))      sreq.encoder     = ToLowerAsciiStr(sVal);
        if (ExtractJsonString(jsonReq, "codec", sVal))        sreq.codec       = sVal;
        if (ExtractJsonString(jsonReq, "chroma", sVal))       sreq.chroma      = sVal;
        if (ExtractJsonString(jsonReq, "quality_mode", sVal)) sreq.qualityMode = sVal;
        if (ExtractJsonBool  (jsonReq, "zero_copy", bVal))    sreq.enableZeroCopy = bVal;
        if (ExtractJsonBool  (jsonReq, "allow_late_queue_heuristic", bVal)) sreq.allowLateQueueHeuristic = bVal;
        if (ExtractJsonBool  (jsonReq, "require_proven_queue", bVal)) sreq.allowLateQueueHeuristic = !bVal;
        if (ExtractJsonBool  (jsonReq, "disable_dxgi_witness", bVal)) sreq.disableDxgiWitness = bVal;
        if (ExtractJsonNumber(jsonReq, "split_strips", dVal)) sreq.forceSplitStrips = static_cast<int>(std::clamp(dVal, 0.0, 4.0));
        if (ExtractJsonString(jsonReq, "pacing", sVal)) {
            if (sVal == "game_tick" || sVal == "one_per_tick") sreq.pacing = PacingMode::OnePerGameTick;
            else if (sVal == "realtime")                       sreq.pacing = PacingMode::RealTimeDecimate;
            else                                               sreq.pacing = PacingMode::EveryPresent;
        }
        if (ExtractJsonNumber(jsonReq, "fps", dVal))                 sreq.fps              = std::clamp(dVal, 1.0, 240.0);
        if (ExtractJsonNumber(jsonReq, "max_frames", dVal))          sreq.maxFrames        = static_cast<uint32_t>(std::clamp(dVal, 0.0, 10000000.0));
        if (ExtractJsonNumber(jsonReq, "duration_sec", dVal))        sreq.maxDurationSec   = std::clamp(dVal, 0.0, 86400.0);
        if (ExtractJsonNumber(jsonReq, "skip_initial_frames", dVal)) sreq.skipInitialFrames= static_cast<uint32_t>(std::clamp(dVal, 0.0, 10000.0));
        if (ExtractJsonBool  (jsonReq, "trigger_on_motion", bVal))   sreq.triggerOnMotion  = bVal;
        if (ExtractJsonNumber(jsonReq, "motion_threshold", dVal))    sreq.motionThreshold  = std::clamp(dVal, 0.05, 255.0);
        if (ExtractJsonNumber(jsonReq, "stop_on_idle_frames", dVal)) sreq.stopOnIdleFrames = static_cast<uint32_t>(std::clamp(dVal, 0.0, 100000.0));
        auto parseOptionalOutDim = [&](const char* key, uint32_t& outDim) -> bool {
            const size_t p = FindMemberValue(jsonReq, key);
            if (p == std::string::npos || jsonReq.compare(p, 4, "null") == 0) return true;
            double v = 0.0;
            if (!ExtractJsonNumber(jsonReq, key, v) || !std::isfinite(v) || v < 0.0 || v > 16384.0 || std::floor(v) != v) {
                return false;
            }
            outDim = static_cast<uint32_t>(v);
            return true;
        };
        if (!parseOptionalOutDim("output_width", sreq.outputWidth) ||
            !parseOptionalOutDim("output_height", sreq.outputHeight))
        {
            return R"({"ok":false,"recording":false,"error":"invalid_output_dimensions"})";
        }
        uint32_t parsedSrcSzW = 0, parsedSrcSzH = 0;
        bool hasSourceSizeStr = false;
        if (const size_t posSrc = FindMemberValue(jsonReq, "source_size");
            posSrc != std::string::npos && jsonReq.compare(posSrc, 4, "null") != 0)
        {
            std::string srcSzStr;
            if (!ExtractJsonString(jsonReq, "source_size", srcSzStr) ||
                !ParseSourceSizeWxH(srcSzStr, parsedSrcSzW, parsedSrcSzH))
            {
                return R"({"ok":false,"recording":false,"error":"invalid_source_size"})";
            }
            hasSourceSizeStr = true;
            sreq.sourceWidth = parsedSrcSzW;
            sreq.sourceHeight = parsedSrcSzH;
        }
        auto parseOptionalSourceDim = [&](const char* key, bool& outPresent, uint32_t& outDim) -> bool {
            outPresent = false;
            const size_t p = FindMemberValue(jsonReq, key);
            if (p == std::string::npos || jsonReq.compare(p, 4, "null") == 0) return true;
            double v = 0.0;
            if (!ExtractJsonNumber(jsonReq, key, v) || !std::isfinite(v) || v < 64.0 || v > 16384.0 || std::floor(v) != v) {
                return false;
            }
            outPresent = true;
            outDim = static_cast<uint32_t>(v);
            return true;
        };
        bool hasSw = false, hasSh = false;
        uint32_t swVal = 0, shVal = 0;
        if (!parseOptionalSourceDim("source_width", hasSw, swVal) ||
            !parseOptionalSourceDim("source_height", hasSh, shVal))
        {
            return R"({"ok":false,"recording":false,"error":"invalid_source_size"})";
        }
        if (hasSourceSizeStr) {
            if ((hasSw && swVal != parsedSrcSzW) || (hasSh && shVal != parsedSrcSzH)) {
                return R"({"ok":false,"recording":false,"error":"conflicting_source_size"})";
            }
        } else {
            if (hasSw) sreq.sourceWidth = swVal;
            if (hasSh) sreq.sourceHeight = shVal;
        }
        if ((sreq.sourceWidth > 0u) != (sreq.sourceHeight > 0u)) {
            return R"({"ok":false,"recording":false,"error":"invalid_source_size"})";
        }
        if (const size_t posMon = FindMemberValue(jsonReq, "monitor");
            posMon != std::string::npos && jsonReq.compare(posMon, 4, "null") != 0)
        {
            if (!ExtractJsonString(jsonReq, "monitor", sVal)) {
                return R"({"ok":false,"recording":false,"error":"invalid_monitor_parameter"})";
            }
            if (!sVal.empty()) sreq.monitorTarget = sVal;
        }
        if (ExtractJsonNumber(jsonReq, "engine_ack_timeout_ms", dVal)) {
            sreq.engineAckTimeoutMs = static_cast<uint32_t>(std::clamp(dVal, 100.0, 60000.0));
            sreq.hasExplicitEngineAckTimeout = true;
        } else if (sreq.sourceWidth > 0 && sreq.sourceHeight > 0) {
            sreq.engineAckTimeoutMs = 15000;
        }
        bool hasExplicitDownscale = false;
        if (const size_t posDs = FindMemberValue(jsonReq, "downscale_factor");
            posDs != std::string::npos && jsonReq.compare(posDs, 4, "null") != 0)
        {
            if (!ExtractJsonNumber(jsonReq, "downscale_factor", dVal) || !std::isfinite(dVal) ||
                std::floor(dVal) != dVal || (dVal != 1.0 && dVal != 2.0))
            {
                return R"({"ok":false,"recording":false,"error":"invalid_downscale_factor"})";
            }
            hasExplicitDownscale = true;
            sreq.downscaleFactor = static_cast<int>(dVal);
        }
        if (ExtractJsonNumber(jsonReq, "qp", dVal))                  sreq.qp               = static_cast<int>(std::clamp(dVal, 0.0, 51.0));
        if (ExtractJsonNumber(jsonReq, "cq", dVal))                  sreq.qp               = static_cast<int>(std::clamp(dVal, 0.0, 51.0));
        if (ExtractJsonBool  (jsonReq, "allow_10bit", bVal))         sreq.allow10Bit       = bVal;
        if (ExtractJsonBool  (jsonReq, "preserve_hdr10", bVal))      sreq.preserveHdr10Pq  = bVal;
        const bool hasExplicitLowVram = ExtractJsonBool(jsonReq, "low_vram", bVal);
        if (hasExplicitLowVram) sreq.lowVram = bVal;
        if (ExtractJsonBool  (jsonReq, "strict_no_drop", bVal))      sreq.strictNoDrop     = bVal;
        if (ExtractJsonBool  (jsonReq, "allow_frame_drop", bVal))    sreq.allowFrameDrop   = bVal;
        if (ExtractJsonBool  (jsonReq, "allow_present_fallback", bVal)) sreq.allowPresentFallback = bVal;
        if (ExtractJsonBool  (jsonReq, "fail_on_drop", bVal))        sreq.failOnDropOverride = bVal ? 1 : 0;
        if (ExtractJsonBool  (jsonReq, "crash_safe_mp4", bVal))      sreq.crashSafeMp4     = bVal;
        if (ExtractJsonBool  (jsonReq, "faststart", bVal))           sreq.faststartMp4     = bVal;
        if (ExtractJsonString(jsonReq, "window_mode", sVal))         sreq.windowMode       = sVal;
        if (ExtractJsonBool  (jsonReq, "restore_window_on_stop", bVal)) sreq.restoreWindowOnStop = bVal;
        if (ExtractJsonBool  (jsonReq, "capture_audio", bVal))       sreq.captureAudio     = bVal;
        if (ExtractJsonString(jsonReq, "audio_wav_path", sVal))      sreq.audioWavPath     = Utf8ToW(sVal);
        if (ExtractJsonString(jsonReq, "audio_mode", sVal) && !sVal.empty()) sreq.audioMode = ToLowerAsciiStr(sVal);
        if (ExtractJsonString(jsonReq, "audio_max_tier", sVal) && !sVal.empty()) {
            sreq.audioMaxTier = ToLowerAsciiStr(sVal);
            sreq.hasExplicitAudioMaxTier = true;
        }
        if (ExtractJsonString(jsonReq, "audio_delivery", sVal) && !sVal.empty()) sreq.audioDelivery = ToLowerAsciiStr(sVal);
        if (ExtractJsonString(jsonReq, "audio_codec", sVal))         sreq.audioCodec       = ToLowerAsciiStr(sVal);
        if (ExtractJsonString(jsonReq, "audio_mix_policy", sVal) && !sVal.empty()) sreq.audioMixPolicy = ToLowerAsciiStr(sVal);
        if (ExtractJsonNumber(jsonReq, "audio_mix_sample_rate", dVal)) sreq.audioMixSampleRate = static_cast<uint32_t>(std::clamp(dVal, 0.0, 384000.0));
        if (const size_t posAmc = FindMemberValue(jsonReq, "audio_mix_channels");
            posAmc != std::string::npos && jsonReq.compare(posAmc, 4, "null") != 0)
        {
            if (!ExtractJsonNumber(jsonReq, "audio_mix_channels", dVal) || !std::isfinite(dVal) ||
                std::floor(dVal) != dVal || dVal < 0.0 || dVal > 65535.0)
            {
                return R"({"ok":false,"recording":false,"error":"unsupported_audio_mix_channels"})";
            }
            sreq.audioMixChannels = static_cast<uint16_t>(dVal);
        }
        if (ExtractJsonBool  (jsonReq, "audio_suppress_speakers", bVal)) sreq.suppressSpeakers = bVal;
        if (ExtractJsonBool  (jsonReq, "allow_video_only_on_audio_unavailable", bVal)) sreq.allowVideoOnlyOnAudioUnavailable = bVal;
        if (ExtractJsonBool  (jsonReq, "allow_session_mute", bVal))  sreq.allowSessionMute = bVal;
        if (ExtractJsonBool  (jsonReq, "allow_unverified_audio_mux", bVal)) sreq.allowUnverifiedAudioMux = bVal;
        if (ExtractJsonNumber(jsonReq, "audio_max_step_lookahead", dVal)) sreq.audioMaxStepLookahead = static_cast<uint32_t>(std::clamp(dVal, 1.0, 32.0));
        if (ExtractJsonNumber(jsonReq, "audio_step_progress_timeout_ms", dVal)) sreq.audioStepProgressTimeoutMs = static_cast<uint32_t>(std::clamp(dVal, 50.0, 30000.0));
        if (ExtractJsonString(jsonReq, "preset", sVal))              sreq.presetOverride   = sVal;
        if (ExtractJsonString(jsonReq, "rc", sVal))                  sreq.rcOverride       = sVal;
        if (ExtractJsonNumber(jsonReq, "bitrate_kbps", dVal))        sreq.bitrateKbps      = static_cast<int>(std::clamp(dVal, 0.0, 1000000.0));
        if (ExtractJsonNumber(jsonReq, "maxrate_kbps", dVal))        sreq.maxrateKbps      = static_cast<int>(std::clamp(dVal, 0.0, 1000000.0));
        if (ExtractJsonString(jsonReq, "multipass", sVal))           sreq.multipassOverride= sVal;
        if (ExtractJsonNumber(jsonReq, "bframes", dVal))             sreq.bframesOverride  = static_cast<int>(std::clamp(dVal, -1.0, 4.0));
        if (ExtractJsonBool  (jsonReq, "spatial_aq", bVal))          sreq.spatialAq        = bVal ? 1 : 0;
        else if (ExtractJsonNumber(jsonReq, "spatial_aq", dVal))     sreq.spatialAq        = (dVal != 0.0) ? 1 : 0;
        if (ExtractJsonBool  (jsonReq, "temporal_aq", bVal))         sreq.temporalAq       = bVal ? 1 : 0;
        else if (ExtractJsonNumber(jsonReq, "temporal_aq", dVal))    sreq.temporalAq       = (dVal != 0.0) ? 1 : 0;
        if (ExtractJsonNumber(jsonReq, "hdr_white_nits", dVal))      sreq.hdrWhiteNits     = static_cast<float>(std::clamp(dVal, 80.0, 1000.0));
        if (ExtractJsonBool  (jsonReq, "probe_engine_hdr", bVal))    sreq.probeEngineHdr   = bVal;
        std::string rawScsStr;
        if (ExtractJsonString(jsonReq, "source_color_space", sVal)) {
            rawScsStr = sVal;
            if (sVal == "hdr10" || sVal == "hdr10_pq" || sVal == "pq") {
                sreq.sourceColorSpaceOverride = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            } else if (sVal == "scrgb" || sVal == "linear") {
                sreq.sourceColorSpaceOverride = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
            } else if (sVal == "sdr" || sVal == "bt709") {
                sreq.sourceColorSpaceOverride = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            }
        }
        if (const size_t pos = FindMemberValue(jsonReq, "engine_capture_options");
            pos != std::string::npos && jsonReq.compare(pos, 4, "null") != 0 &&
            !ExtractJsonRawObject(jsonReq, "engine_capture_options", sreq.engineCaptureJson))
        {
            return R"({"ok":false,"error":"invalid_engine_capture_options_type"})";
        }
        if (!HasEffectiveEngineOptionsJson(sreq.engineCaptureJson)) {
            sreq.engineCaptureJson.clear();
        }
        if (const size_t pos = FindMemberValue(jsonReq, "camera_ctl");
            pos != std::string::npos && jsonReq.compare(pos, 4, "null") != 0 &&
            !ExtractJsonRawObject(jsonReq, "camera_ctl", sreq.cameraCtlJson))
        {
            return R"({"ok":false,"error":"invalid_camera_ctl_type"})";
        }
        if (const size_t pos = FindMemberValue(jsonReq, "sequence_playback_ranges");
            pos != std::string::npos && jsonReq.compare(pos, 4, "null") != 0 &&
            !ExtractJsonRawArrayOrObject(jsonReq, "sequence_playback_ranges", sreq.sequenceRangesJson))
        {
            return R"({"ok":false,"error":"invalid_sequence_playback_ranges_type"})";
        }
        // Promote top-level engine options identically to former `ue_capture_client.lua:M.start()` so Named Pipe
        // and C callers can specify either nested `engine_capture_options` or top-level keys (`profile`, `fixed_fps`, `cvars`, etc.)!
        {
            std::vector<std::string> extraFields;
            std::string topProfile;
            if (ExtractJsonString(jsonReq, "profile", topProfile) && !topProfile.empty()) {
                extraFields.push_back("\"profile\":\"" + JsonEscape(topProfile) + "\"");
            }
            if (ExtractJsonNumber(jsonReq, "fixed_fps", dVal)) {
                extraFields.push_back("\"fixed_fps\":" + std::to_string(dVal));
            }
            std::string rawMap;
            if (ExtractJsonRawObject(jsonReq, "cvars", rawMap) && HasEffectiveEngineOptionsJson(rawMap)) {
                extraFields.push_back("\"cvars\":" + rawMap);
            }
            if (ExtractJsonRawObject(jsonReq, "optional_cvars", rawMap) && HasEffectiveEngineOptionsJson(rawMap)) {
                extraFields.push_back("\"optional_cvars\":" + rawMap);
            }
            if (ExtractJsonBool(jsonReq, "strict_cvars", bVal))        extraFields.push_back(std::string("\"strict_cvars\":") + (bVal ? "true" : "false"));
            if (ExtractJsonNumber(jsonReq, "vsync", dVal))             extraFields.push_back("\"vsync\":" + std::to_string(dVal));
            if (ExtractJsonNumber(jsonReq, "max_fps", dVal))           extraFields.push_back("\"max_fps\":" + std::to_string(dVal));
            if (ExtractJsonNumber(jsonReq, "unfocused_fps_limit", dVal)) extraFields.push_back("\"unfocused_fps_limit\":" + std::to_string(dVal));
            if (ExtractJsonNumber(jsonReq, "screen_percentage", dVal)) extraFields.push_back("\"screen_percentage\":" + std::to_string(dVal));
            if (ExtractJsonBool(jsonReq, "disable_frame_gen", bVal))   extraFields.push_back(std::string("\"disable_frame_gen\":") + (bVal ? "true" : "false"));
            if (ExtractJsonBool(jsonReq, "hide_hud", bVal))            extraFields.push_back(std::string("\"hide_hud\":") + (bVal ? "true" : "false"));
            std::string topResCmd;
            if (ExtractJsonString(jsonReq, "res_cmd", sVal) && !sVal.empty()) {
                topResCmd = sVal;
                if (sreq.sourceWidth == 0u || sreq.sourceHeight == 0u) {
                    extraFields.push_back("\"res_cmd\":\"" + JsonEscape(sVal) + "\"");
                }
            }
            if (ExtractJsonBool(jsonReq, "set_res_4k", bVal))          extraFields.push_back(std::string("\"set_res_4k\":") + (bVal ? "true" : "false"));
            if (sreq.sourceWidth > 0 && sreq.sourceHeight > 0) {
                auto checkResCmdConflict = [&](const std::string& rc) -> const char* {
                    if (rc.empty()) return nullptr;
                    uint32_t rw = 0, rh = 0;
                    std::string rmode;
                    if (!ParseResCmdSpec(rc, rw, rh, rmode)) return "conflicting_source_size_mode";
                    if (!rmode.empty() && rmode != "w") return "conflicting_source_size_mode";
                    if (rw != sreq.sourceWidth || rh != sreq.sourceHeight) return "conflicting_source_size";
                    return nullptr;
                };
                if (const char* confErr = checkResCmdConflict(topResCmd)) {
                    return std::string(R"({"ok":false,"recording":false,"error":")") + confErr + "\"}";
                }
                std::string nestedResCmd;
                if (!sreq.engineCaptureJson.empty() && ExtractJsonString(sreq.engineCaptureJson, "res_cmd", nestedResCmd)) {
                    if (const char* confErr = checkResCmdConflict(nestedResCmd)) {
                        return std::string(R"({"ok":false,"recording":false,"error":")") + confErr + "\"}";
                    }
                }
            }
            std::string topSuperRealtime;
            double topSuperRealtimeMult = 1.0;
            bool hasTopSuperRealtimeMult = false;
            if (ExtractJsonString(jsonReq, "super_realtime", sVal) && !sVal.empty()) {
                topSuperRealtime = sVal;
                extraFields.push_back("\"super_realtime\":\"" + JsonEscape(sVal) + "\"");
            }
            if (ExtractJsonNumber(jsonReq, "super_realtime_mult", dVal)) {
                topSuperRealtimeMult = dVal;
                hasTopSuperRealtimeMult = true;
                extraFields.push_back("\"super_realtime_mult\":" + std::to_string(dVal));
            }
            if (WantsDeterministicAudio(sreq)) {
                if (HasConflictingSuperRealtimeDilation(sreq.engineCaptureJson, topSuperRealtimeMult, hasTopSuperRealtimeMult, topSuperRealtime)) {
                    return R"({"ok":false,"error":"deterministic_audio_conflicts_with_super_realtime_dilation"})";
                }
                if (!sreq.engineCaptureJson.empty() || !extraFields.empty() ||
                    (m_gtBridgeActive.load(std::memory_order_acquire) && m_bridgeLevel.load(std::memory_order_acquire) >= 2 &&
                     sreq.pacing == PacingMode::OnePerGameTick))
                {
                    extraFields.push_back("\"_det_audio\":true");
                }
            }
            if (ExtractJsonBool(jsonReq, "disable_camera_cuts", bVal)) extraFields.push_back(std::string("\"disable_camera_cuts\":") + (bVal ? "true" : "false"));
            if (ExtractJsonBool(jsonReq, "clear_camera_fade", bVal))   extraFields.push_back(std::string("\"clear_camera_fade\":") + (bVal ? "true" : "false"));
            else if (ExtractJsonString(jsonReq, "clear_camera_fade", sVal) && !sVal.empty()) extraFields.push_back("\"clear_camera_fade\":\"" + JsonEscape(sVal) + "\"");
            else if (const size_t posF = FindMemberValue(jsonReq, "clear_camera_fade");
                     posF != std::string::npos && jsonReq.compare(posF, 4, "null") != 0 && jsonReq[posF] != '"')
            {
                return R"({"ok":false,"error":"invalid_clear_camera_fade_type"})";
            }
            if (ExtractJsonBool(jsonReq, "allow_unverified_delta", bVal)) extraFields.push_back(std::string("\"allow_unverified_delta\":") + (bVal ? "true" : "false"));

            std::string effProfile = topProfile;
            if (effProfile.empty() && !sreq.engineCaptureJson.empty()) {
                ExtractJsonString(sreq.engineCaptureJson, "profile", effProfile);
            }
            if (effProfile == "agent_fast" && !hasExplicitDownscale) sreq.downscaleFactor = 2;
            if (effProfile == "low_vram_safe" && !hasExplicitLowVram) sreq.lowVram = true;

            if (sreq.sourceWidth > 0 && sreq.sourceHeight > 0) {
                const bool hasAnyEngineOpts = !sreq.engineCaptureJson.empty() || !extraFields.empty();
                bool clientMatchesTarget = false;
                {
                    HWND obsHwnd = nullptr;
                    AcquireSRWLockShared(&m_ctrlLock);
                    obsHwnd = m_lastObservedHwnd;
                    ReleaseSRWLockShared(&m_ctrlLock);
                    if (obsHwnd && IsWindow(obsHwnd) && !IsIconic(obsHwnd)) {
                        RECT cr{};
                        if (GetClientRect(obsHwnd, &cr)) {
                            clientMatchesTarget =
                                (static_cast<uint32_t>(std::max<LONG>(0, cr.right - cr.left)) == sreq.sourceWidth &&
                                 static_cast<uint32_t>(std::max<LONG>(0, cr.bottom - cr.top)) == sreq.sourceHeight);
                        }
                    }
                }
                const bool liveMatchesTarget =
                    (m_liveWidth.load(std::memory_order_relaxed) == sreq.sourceWidth &&
                     m_liveHeight.load(std::memory_order_relaxed) == sreq.sourceHeight) &&
                    clientMatchesTarget &&
                    !m_windowSession.HasActiveModification() &&
                    !m_gtController.HasSavedOrDeferredState();
                const bool hasLevel2Gt = m_gtBridgeActive.load(std::memory_order_acquire) &&
                                         m_bridgeLevel.load(std::memory_order_acquire) >= 2;
                if (hasAnyEngineOpts || (hasLevel2Gt && !liveMatchesTarget)) {
                    // Explicit `source_size` overrides implicit preset resolution (e.g. `master_4k_native`)
                    // and engages monotonic async resolution timeout inside `EngineGtController` (`§2.3`, `§9.2`).
                    extraFields.push_back(
                        "\"res_cmd\":\"" + std::to_string(sreq.sourceWidth) + "x" +
                        std::to_string(sreq.sourceHeight) + "w\"");
                    extraFields.push_back(
                        "\"_async_res_timeout_ms\":" + std::to_string(sreq.engineAckTimeoutMs));
                }
            }

            if (!sreq.engineCaptureJson.empty() || !extraFields.empty()) {
                if (!effProfile.empty() && FindMemberValue(jsonReq, "fps") != std::string::npos &&
                    FindMemberValue(jsonReq, "fixed_fps") == std::string::npos &&
                    (sreq.engineCaptureJson.empty() || FindMemberValue(sreq.engineCaptureJson, "fixed_fps") == std::string::npos))
                {
                    // F-P2-13: Align auto-derived GT fixed_fps with canonical rational FPS (e.g. 23.977 -> 24000/1001).
                    uint32_t cNum = 0, cDen = 1;
                    NormalizeFpsToRational(sreq.fps, cNum, cDen);
                    const double canonFps = (cNum > 0u && cDen > 0u)
                        ? (static_cast<double>(cNum) / static_cast<double>(cDen))
                        : sreq.fps;
                    char fpsBuf[48]{};
                    std::snprintf(fpsBuf, sizeof(fpsBuf), "%.15g", canonFps);
                    extraFields.push_back(std::string("\"fixed_fps\":") + fpsBuf);
                }
                std::ostringstream zch;
                zch << "\"_zc_hints\":{\"ds\":" << sreq.downscaleFactor
                    << ",\"lv\":" << (sreq.lowVram ? 1 : 0)
                    << ",\"qm\":\"" << JsonEscape(sreq.qualityMode) << "\""
                    << ",\"pr\":\"" << JsonEscape(sreq.presetOverride) << "\""
                    << ",\"rc\":\"" << JsonEscape(sreq.rcOverride) << "\""
                    << ",\"qp\":" << sreq.qp
                    << ",\"mp\":\"" << JsonEscape(sreq.multipassOverride) << "\""
                    << ",\"saq\":" << sreq.spatialAq
                    << ",\"taq\":" << sreq.temporalAq
                    << ",\"ch\":\"" << JsonEscape(sreq.chroma) << "\""
                    << ",\"cd\":\"" << JsonEscape(sreq.codec == "auto" ? "hevc" : sreq.codec) << "\""
                    << ",\"a10\":" << (sreq.allow10Bit ? 1 : 0)
                    << ",\"phdr\":" << (sreq.preserveHdr10Pq ? 1 : 0)
                    << ",\"scs\":\"" << JsonEscape(rawScsStr) << "\""
                    << ",\"ow\":" << sreq.outputWidth
                    << ",\"oh\":" << sreq.outputHeight << "}";
                extraFields.push_back(zch.str());

                std::string merged;
                if (!sreq.engineCaptureJson.empty() && sreq.engineCaptureJson.back() == '}') {
                    merged = sreq.engineCaptureJson.substr(0, sreq.engineCaptureJson.size() - 1);
                    for (const auto& f : extraFields) {
                        merged += ",";
                        merged += f;
                    }
                    merged += "}";
                } else {
                    merged = "{";
                    for (size_t i = 0; i < extraFields.size(); ++i) {
                        if (i > 0) merged += ",";
                        merged += extraFields[i];
                    }
                    merged += "}";
                }
                sreq.engineCaptureJson = std::move(merged);
            }
        }
        if (ExtractJsonNumber(jsonReq, "game_tick_timeout_ms", dVal))
            sreq.gameTickStallTimeoutMs = static_cast<uint32_t>(std::clamp(dVal, 100.0, 60000.0));

        if (Ue4ssBridge::Instance().IsCurrentThreadGameThread() &&
            m_state.load(std::memory_order_acquire) == SessionState::Draining &&
            m_stopRequested.load(std::memory_order_acquire) &&
            m_videoMuxFinalized.load(std::memory_order_acquire) &&
            !m_gtController.HasSavedOrDeferredState() &&
            m_doneEvt)
        {
            HANDLE wDone[2] = { m_doneEvt, m_shutdownEvt };
            WaitForMultipleObjects(m_shutdownEvt ? 2u : 1u, wDone, FALSE, 150);
        }

        // The driver builds PSOs without holding any manager, resize or frame-ring lock.
        // The device is pinned by the hint. Publish only into the same live generation.
        PrewarmSwapChainHint warmupHint{};
        D3D12ComputePrepass compute12;
        D3D11Backend::ComputeResources compute11;
        std::string err;
        AcquireSRWLockShared(&m_ctrlLock);
        const bool eligible = startGen == m_lifecycleGen && ValidateStartLocked(sreq, err);
        if (eligible && m_prewarmHint.width >= 64 && m_prewarmHint.height >= 64)
            warmupHint = m_prewarmHint;
        ReleaseSRWLockShared(&m_ctrlLock);
        const bool prepared12 = warmupHint.dev12 && m_d3d12.WarmupDevice(warmupHint.dev12.Get(), compute12);
        const bool prepared11 = warmupHint.dev11 && m_d3d11.WarmupDevice(warmupHint.dev11.Get(), compute11);

        AcquireSRWLockExclusive(&m_ctrlLock);
        if (startGen != m_lifecycleGen || m_startSealed || m_modUnloading.load(std::memory_order_acquire)) {
            const bool lostMod = m_modUnloading.load(std::memory_order_acquire);
            ReleaseSRWLockExclusive(&m_ctrlLock);
            return lostMod ? R"({"ok":false,"recording":false,"error":"mod_unloading"})"
                           : R"({"ok":false,"recording":false,"error":"lifecycle_changed"})";
        }
        // Request-ID Idempotency (`Correctness #5`: network/pipe retry with same `request_id` returns original active session reply!)
        const SessionState curStForIdem = m_state.load(std::memory_order_acquire);
        const bool curActiveForIdem = (curStForIdem == SessionState::Starting ||
                                       curStForIdem == SessionState::Recording ||
                                       curStForIdem == SessionState::Draining);
        if (curActiveForIdem &&
            !sreq.requestId.empty() &&
            sreq.requestId == m_lastStartReqId &&
            m_sessionId.load(std::memory_order_acquire) == m_lastStartSessionId &&
            !m_lastStartRespJson.empty())
        {
            std::string cached = m_lastStartRespJson;
            ReleaseSRWLockExclusive(&m_ctrlLock);
            return cached;
        }
        if (eligible && !curActiveForIdem) {
            if (prepared12 && m_prewarmHint.dev12.Get() == warmupHint.dev12.Get())
                m_d3d12.PublishWarmup(warmupHint.dev12.Get(), compute12);
            if (prepared11 && m_prewarmHint.dev11.Get() == warmupHint.dev11.Get())
                m_d3d11.PublishWarmup(warmupHint.dev11.Get(), compute11);
        }
        uint64_t sid = 0;
        bool needDetAudioBegin = false;
        DetAudioSessionConfig detCfg{};
        PendingSessionActivation pendingAct{};
        bool ok = eligible && StartRecordingLocked(sreq, sid, err, needDetAudioBegin, detCfg, pendingAct);
        ReleaseSRWLockExclusive(&m_ctrlLock);

        if (ok) {
            struct HookArmScopeCleanup {
                CameraSequencerController& ctl;
                bool&                      holding;
                ~HookArmScopeCleanup() {
                    if (holding) {
                        ctl.EndHookArmScope();
                        holding = false;
                    }
                }
            } hookArmScopeCleanup{ m_camSeqController, pendingAct.holdingHookArmScope };

            if (needDetAudioBegin) {
                if (HANDLE hEntered = static_cast<HANDLE>(m_testStartAudioEnteredEvt.exchange(nullptr, std::memory_order_acq_rel))) {
                    HANDLE hHold = static_cast<HANDLE>(m_testStartAudioHoldEvt.exchange(nullptr, std::memory_order_acq_rel));
                    SetEvent(hEntered);
                    if (hHold) WaitForSingleObject(hHold, 5000);
                }

                std::string detErr;
                if (!DeterministicAudioManager::Instance().BeginSession(detCfg, detErr)) {
                    err = "audio_start_failed: " + detErr;
                    if (pendingAct.holdingHookArmScope) {
                        m_camSeqController.EndHookArmScope();
                        pendingAct.holdingHookArmScope = false;
                    }
                    RollbackFailedDetAudioStart(sid, err);
                    ok = false;
                } else {
                    if (m_testOneFrameLagVerified.load(std::memory_order_acquire)) {
                        DeterministicAudioManager::Instance().SetOneFrameThreadLagZeroVerified(sid, true);
                    }
                    AcquireSRWLockExclusive(&m_ctrlLock);
                    m_detAudioBeginInFlight.store(false, std::memory_order_release);
                    ReleaseSRWLockExclusive(&m_ctrlLock);
                }
            }
            if (ok) {
                if (!ActivateSessionResourcesOutOfLock(sid, pendingAct, err)) {
                    ok = false;
                }
            }
        }

        AcquireSRWLockExclusive(&m_ctrlLock);
        const SessionState curStAfterStart = m_state.load(std::memory_order_acquire);
        const bool curRecNow = (curStAfterStart == SessionState::Recording || curStAfterStart == SessionState::Draining);
        const bool curCapAudActive =
            ((curStAfterStart == SessionState::Starting || curRecNow) && m_req.captureAudio) ||
            m_audioRecorder.IsActive() ||
            DeterministicAudioManager::Instance().IsSessionActive();
        std::string startResp;
        if (ok) {
            const char* stStr = "recording";
            bool recFlag = false;
            if (curStAfterStart == SessionState::Starting) {
                stStr = "starting";
            } else if (curStAfterStart == SessionState::Recording) {
                stStr = "recording";
                recFlag = true;
            } else if (curStAfterStart == SessionState::Draining) {
                stStr = "draining";
            } else if (curStAfterStart == SessionState::Completed) {
                stStr = "completed";
            } else {
                ok = false;
                if (err.empty()) err = !m_lastError.empty() ? m_lastError : "session_cancelled";
            }
            if (ok) {
                startResp = std::string("{\"ok\":true,\"recording\":") + (recFlag ? "true" : "false") +
                            ",\"state\":\"" + stStr + "\",\"session_id\":" +
                            std::to_string(sid) +
                            ",\"request_id\":\"" + JsonEscape(sreq.requestId) + "\"" +
                            ",\"output_path\":\"" + JsonEscape(WToUtf8(sreq.outputPath)) + "\"}";
                if (!sreq.requestId.empty()) {
                    m_lastStartReqId     = sreq.requestId;
                    m_lastStartRespJson  = startResp;
                    m_lastStartSessionId = sid;
                }
            }
        }
        ReleaseSRWLockExclusive(&m_ctrlLock);
        WriteStatusSnapshotFile();

        if (!ok) {
            return std::string("{\"ok\":false,\"recording\":") + (curRecNow ? "true" : "false") +
                   ",\"capture_audio_active\":" + (curCapAudActive ? "true" : "false") +
                   ",\"error\":\"" + JsonEscape(err) + "\"}";
        }
        return startResp;
    }

    if (op == "stop") {
        double waitMs = 30000.0;
        bool asyncStop = false;
        ExtractJsonNumber(jsonReq, "timeout_ms", waitMs);
        ExtractJsonBool(jsonReq, "async", asyncStop);
        bool hasExpectedReqId = false;
        std::string expectedReqId;
        bool hasExpectedSid = false;
        uint64_t expectedSid = 0;
        bool ownerConstraintInvalid = false;

        for (const char* reqKey : { "expected_request_id", "request_id", "client_request_id" }) {
            if (FindMemberValue(jsonReq, reqKey) != std::string::npos) {
                std::string val;
                if (!ExtractJsonString(jsonReq, reqKey, val) || val.empty()) {
                    ownerConstraintInvalid = true;
                } else if (!hasExpectedReqId) {
                    hasExpectedReqId = true;
                    expectedReqId    = std::move(val);
                } else if (expectedReqId != val) {
                    ownerConstraintInvalid = true;
                }
            }
        }
        for (const char* sidKey : { "expected_session_id", "session_id" }) {
            if (FindMemberValue(jsonReq, sidKey) != std::string::npos) {
                double expSidNum = -1.0;
                if (!ExtractJsonNumber(jsonReq, sidKey, expSidNum) ||
                    !std::isfinite(expSidNum) ||
                    expSidNum < 0.0 ||
                    expSidNum > 9007199254740991.0 ||
                    std::floor(expSidNum) != expSidNum)
                {
                    ownerConstraintInvalid = true;
                } else {
                    const uint64_t parsedSid = static_cast<uint64_t>(expSidNum);
                    if (!hasExpectedSid) {
                        hasExpectedSid = true;
                        expectedSid    = parsedSid;
                    } else if (expectedSid != parsedSid) {
                        ownerConstraintInvalid = true;
                    }
                }
            }
        }
        const bool hasOwnerConstraint = hasExpectedReqId || hasExpectedSid || ownerConstraintInvalid;
        const bool inCallbackOrWorker =
            (GetCurrentThreadId() == m_workerThreadId.load(std::memory_order_acquire)) ||
            Ue4ssBridge::Instance().IsInActiveCallback() ||
            DeterministicAudioManager::Instance().IsInProviderCallback();
        const bool onPlainGameThread = !inCallbackOrWorker && Ue4ssBridge::Instance().IsCurrentThreadOnGameOrCallback();
        uint64_t sid = 0;
        std::string curReqId;
        SessionState st = SessionState::Idle;
        bool ownerMatched = true;
        const bool stopActive = RequestStopMatchingOwner(
            "manual_stop",
            hasExpectedReqId, expectedReqId,
            hasExpectedSid, expectedSid,
            ownerConstraintInvalid,
            sid, curReqId, st, ownerMatched);
        if (hasOwnerConstraint && !ownerMatched) {
            const bool foreignActive =
                (st == SessionState::Starting || st == SessionState::Recording || st == SessionState::Draining);
            return std::string("{\"ok\":false,\"owner_mismatch\":true,\"recording\":") +
                   (foreignActive ? "true" : "false") +
                   ",\"state\":\"" + SessionStateName(st) + "\"" +
                   ",\"session_id\":" + std::to_string(sid) +
                   ",\"request_id\":\"" + JsonEscape(curReqId) + "\"" +
                   ",\"error\":\"active_session_owner_mismatch\"}";
        }
        if (stopActive) {
            if (asyncStop || inCallbackOrWorker || onPlainGameThread) {
                // Non-blocking stop when invoked on GameThread/callback/provider/worker or with `"async":true`
                // (prevents GT<->Worker and Provider<->Worker deadlocks!).
                // On plain GameThread, briefly await Restore enqueue so an immediate subsequent GT tick sees it!
                if (onPlainGameThread && !asyncStop && m_gtRestoreQueuedEvt) {
                    HANDLE qHandles[3] = { m_gtRestoreQueuedEvt, m_doneEvt, m_shutdownEvt };
                    WaitForMultipleObjects(3, qHandles, FALSE, 50);
                }
                std::string stJson = HandleJsonCommand("{\"op\":\"status\"}");
                if (!stJson.empty() && stJson.back() == '}') {
                    stJson.pop_back();
                    stJson += ",\"async_stop_dispatched\":true}";
                }
                return stJson;
            }
            HANDLE wHandles[2] = { m_doneEvt, m_shutdownEvt };
            DWORD waitRes = WaitForMultipleObjects(2, wHandles, FALSE, static_cast<DWORD>(std::clamp(waitMs, 100.0, 120000.0)));
            if (waitRes == WAIT_TIMEOUT) {
                // `UC-4`: If 100% of admitted frames have ALREADY been encoded and video-muxed (`m_videoMuxFinalized == true`)
                // and `FinalizeRecordingOnWorker` is completing post-mux audio/file verification, give a short
                // non-destructive grace wait instead of poisoning a completed recording with `stop_timeout_cancelled`!
                const uint64_t expNow = ExpectedFrames();
                const uint64_t encNow = m_encodedFrames.load(std::memory_order_acquire);
                if (m_videoMuxFinalized.load(std::memory_order_acquire) && expNow > 0 && encNow == expNow) {
                    waitRes = WaitForMultipleObjects(2, wHandles, FALSE, 15000);
                }
            }
            if (waitRes == WAIT_TIMEOUT) {
                const uint64_t expNow = ExpectedFrames();
                const uint64_t encNow = m_encodedFrames.load(std::memory_order_acquire);
                AcquireSRWLockExclusive(&m_ctrlLock);
                if (sid == m_sessionId.load() && m_state.load() == SessionState::Draining &&
                    !(m_videoMuxFinalized.load(std::memory_order_acquire) && expNow > 0 && encNow == expNow))
                {
                    m_lastError = "stop_timeout_cancelled";
                    m_abortDrain.store(true);
                    SetEvent(m_cancelEvt);
                    SetEvent(m_sessionStopEvt);
                    m_encoder.ForceTerminateChild();
                    m_d3d12.AbortMuxer();
                    m_d3d11.AbortMuxer();
                }
                ReleaseSRWLockExclusive(&m_ctrlLock);
            }
        }
        return HandleJsonCommand("{\"op\":\"status\"}");
    }

    if (op == "wait") {
        double waitMs = 30000.0;
        ExtractJsonNumber(jsonReq, "timeout_ms", waitMs);
        SessionState st = m_state.load(std::memory_order_acquire);
        if (st == SessionState::Starting || st == SessionState::Recording || st == SessionState::Draining) {
            HANDLE wHandles[2] = { m_doneEvt, m_shutdownEvt };
            WaitForMultipleObjects(2, wHandles, FALSE, static_cast<DWORD>(std::clamp(waitMs, 50.0, 600000.0)));
        }
        return HandleJsonCommand("{\"op\":\"status\"}");
    }

    // Default: "status"
    const int rhi = m_liveRhi.load(std::memory_order_acquire);
    const uint32_t vendorId = (rhi == 12) ? m_d3d12.GetAdapterVendorId() : m_d3d11.GetAdapterVendorId();
    const std::string gpuName = (rhi == 12) ? m_d3d12.GetAdapterName() : m_d3d11.GetAdapterName();
    const uint64_t ringSkips = (rhi == 12) ? m_d3d12.GetRingSkips() : m_d3d11.GetRingSkips();
    AcquireSRWLockShared(&m_ctrlLock);
    const SessionState st = m_state.load(std::memory_order_acquire);
    const bool isActiveOrDraining = (st == SessionState::Starting || st == SessionState::Recording || st == SessionState::Draining);
    const uint64_t endUs = (m_sessionEndUs > m_sessionStartUs) ? m_sessionEndUs : NowQpcUs();
    const double wallSec = (m_sessionStartUs > 0 && endUs > m_sessionStartUs)
        ? (static_cast<double>(endUs - m_sessionStartUs) / 1000000.0)
        : 0.0;
    const uint64_t encFrames = m_encodedFrames.load(std::memory_order_relaxed);
    const double avgThroughputFps = (wallSec > 0.02 && encFrames > 0) ? (static_cast<double>(encFrames) / wallSec) : 0.0;

    std::string errCopy     = m_lastError;
    std::string reasonCopy  = m_stopReason;
    std::string reqIdCopy   = m_req.requestId;
    std::string outPathUtf8 = WToUtf8(m_req.outputPath);
    std::string encCopy     = m_activeEncoder;
    std::string pacingNote  = m_pacingNote;
    bool        pacingDeg   = m_pacingDegraded;
    std::string bridgeDiag  = m_bridgeDiag;
    std::string hookDiagCopy = m_hookDiag;
    uint32_t    outWCopy    = m_lockedOutW;
    uint32_t    outHCopy    = m_lockedOutH;
    auto        pixFmtCopy  = m_lockedPixFmt;
    double      targetFps   = m_req.fps;
    uint32_t    fpsNumCopy  = m_req.fpsNum;
    uint32_t    fpsDenCopy  = m_req.fpsDen;
    if (fpsNumCopy == 0u || fpsDenCopy == 0u) NormalizeFpsToRational(targetFps, fpsNumCopy, fpsDenCopy);
    const char* pacingModeStr = (m_req.pacing == PacingMode::RealTimeDecimate)
        ? "realtime"
        : ((m_req.pacing == PacingMode::OnePerGameTick) ? "game_tick" : "every_present");
    bool        sessionAud  = m_sessionAudioUsed;
    bool        sessionDetAud = m_sessionDetAudioUsed;
    bool        sessionAudMuxed = m_sessionAudioMuxed;
    std::string audDeliveryCopy = m_req.audioDelivery;
    std::string audCodecCopy    = m_req.audioCodec;
    std::string audModeCopy     = m_req.audioMode;
    bool        allowUnverMux   = m_req.allowUnverifiedAudioMux;
    bool        allowSessMute   = m_req.allowSessionMute;
    bool        latchedZc   = m_sessionZeroCopyUsed;
    bool        latchedCq   = m_sessionCopyQueueUsed;
    bool        latchedSp   = m_sessionSemiPlanarUsed;
    bool        latchedAud  = m_sessionAudioUsed;
    bool        reqCapAud   = m_req.captureAudio;
    AudioCaptureStats audSt = m_latchedAudioStats;
    DetAudioSessionSummary detAudSum = m_latchedDetAudioSummary;
    std::string latchedFb   = m_sessionZcFallbackReason;
    std::string encFbCopy   = m_encoderFallbackReason;
    std::string latchedQPrf = m_sessionQueueProofMode;
    std::string reqChromaCopy = m_req.chroma.empty() ? "420" : m_req.chroma;
    std::string effChromaCopy = m_effectiveChroma.empty() ? "420" : m_effectiveChroma;
    std::string chromaFbCopy  = m_chromaFallbackReason;
    uint32_t    latchedSlots  = m_sessionActiveRingSlots;
    uint32_t    latchedMuxHw  = m_sessionMuxQueueHighWatermark;
    uint64_t    latchedRingWaitSum = m_sessionRingWaitTotalUs;
    uint64_t    latchedRingWaitMax = m_sessionRingWaitMaxUs;
    uint64_t    sessStartUsCopy = m_sessionStartUs;
    uint32_t    latchedSplitAtt = m_sessionSplitReconfigAttempts;
    uint32_t    latchedSplitOk  = m_sessionSplitReconfigSuccesses;
    int         latchedSplitSt  = m_sessionSplitReconfigLastStatus;
    uint32_t    reqSrcW         = m_req.sourceWidth;
    uint32_t    reqSrcH         = m_req.sourceHeight;
    uint32_t    srcActualW      = m_sourceActualW;
    uint32_t    srcActualH      = m_sourceActualH;
    uint32_t    firstSrcW       = m_firstSourceW;
    uint32_t    firstSrcH       = m_firstSourceH;
    uint32_t    lastSrcW        = m_lastSourceW;
    uint32_t    lastSrcH        = m_lastSourceH;
    uint64_t    srcResizeGen    = m_sourceResizeGen;
    uint64_t    srcMismatchCnt  = m_sourceSizeMismatchCount;
    uint64_t    unexpScaleCnt   = m_unexpectedScalingCount;
    bool        hasFirstMm      = m_hasFirstMismatchFrame;
    uint64_t    firstMmFrame    = m_firstMismatchFrame;
    bool        srcVerified     = m_sourceSizeVerified;
    uint32_t    srcStablePres   = m_sourceStablePresents;
    std::string srcPhaseCopy    = m_sourcePhase;
    bool        hasLatchedWin   = m_hasLatchedWinSessionSnap;
    WindowSessionSnapshot latchedWinSnap = m_latchedWinSessionSnap;
    DetAudioTickMismatchInfo firstVidTickMm = m_firstVideoTickMismatch;
    int         sessRhi     = m_sessionRhi;
    IUnknown*   sessSc      = m_sessionScIdentity.load(std::memory_order_acquire);
    IUnknown*   obsSc       = m_lastObservedScIdentity.load(std::memory_order_acquire);
    const bool  sealedForStart = m_startSealed ||
                                 m_modUnloading.load(std::memory_order_acquire) ||
                                 m_shuttingDown.load(std::memory_order_acquire);
    uint64_t    pendingUnretriedDrops = 0;
    if (isActiveOrDraining && !m_unretriedCancelledFrameIndices.empty()) {
        const uint64_t curSub = m_submittedToRing.load(std::memory_order_acquire);
        const uint64_t curBnd = m_stopBoundaryIdx.load(std::memory_order_acquire);
        const uint64_t curCnt = (curBnd != UINT64_MAX) ? std::min(curSub, curBnd + 1) : curSub;
        pendingUnretriedDrops = m_unretriedOverflowCount;
#pragma loop(no_vector)
        for (size_t i = 0; i < m_unretriedCancelledFrameIndices.size(); ++i) {
            if (m_unretriedCancelledFrameIndices[i] < curCnt) ++pendingUnretriedDrops;
        }
    }
    ReleaseSRWLockShared(&m_ctrlLock);

    if (sessionDetAud && DeterministicAudioManager::Instance().IsSessionActive()) {
        detAudSum  = DeterministicAudioManager::Instance().GetSummarySnapshot();
        detAudSum.gtRhiSyncWaits        = m_gtRhiSyncWaits.load(std::memory_order_relaxed);
        detAudSum.gtRhiSyncWaitTotalUs  = m_gtRhiSyncWaitTotalUs.load(std::memory_order_relaxed);
        detAudSum.gtRhiSyncWaitMaxUs    = m_gtRhiSyncWaitMaxUs.load(std::memory_order_relaxed);
        detAudSum.gtRhiSyncWaitTimeouts = m_gtRhiSyncWaitTimeouts.load(std::memory_order_relaxed);
        latchedAud = true;
    } else if (m_audioRecorder.IsActive()) {
        audSt      = m_audioRecorder.GetStats();
        latchedAud = true;
    }
    const bool capAudioActive =
        (isActiveOrDraining && reqCapAud) ||
        m_audioRecorder.IsActive() ||
        DeterministicAudioManager::Instance().IsSessionActive();

    const int effRhi = (sessRhi != 0) ? sessRhi : rhi;
    const bool zcActive = isActiveOrDraining
        ? ((effRhi == 12) ? m_d3d12.IsUsingZeroCopy() : m_d3d11.IsUsingZeroCopy())
        : latchedZc;
    const bool cqUsed = isActiveOrDraining
        ? ((effRhi == 12) ? m_d3d12.IsUsingCopyQueue() : false)
        : latchedCq;
    const bool spUsed = isActiveOrDraining
        ? ((effRhi == 12) ? m_d3d12.IsUsingGpuSemiPlanar() : false)
        : latchedSp;
    const std::string zcFallback = isActiveOrDraining
        ? ((effRhi == 12) ? m_d3d12.GetZeroCopyFallbackReason() : m_d3d11.GetZeroCopyFallbackReason())
        : latchedFb;
    const std::string liveQProof = (rhi == 12) ? m_d3d12.GetQueueProofModeByIdentity(obsSc) : ((rhi == 11) ? "d3d11_immediate" : "pending");
    const std::string qProofMode = isActiveOrDraining
        ? ((effRhi == 12)
            ? (sessSc ? m_d3d12.GetQueueProofModeByIdentity(sessSc)
                      : (!latchedQPrf.empty() ? latchedQPrf : m_d3d12.GetQueueProofModeByIdentity(obsSc)))
            : "d3d11_immediate")
        : (latchedQPrf.empty() ? liveQProof : latchedQPrf);
    const HRESULT devRemovedHr = (effRhi == 12) ? m_d3d12.GetLastDeviceRemovedReason() : m_d3d11.GetLastDeviceRemovedReason();
    const int split = zcActive ? (effRhi == 12 ? m_d3d12.GetActiveSplitMode() : m_d3d11.GetActiveSplitMode()) : 0;
    if (zcActive) {
        const auto start = encCopy.find(",split=");
        if (start != std::string::npos) {
            const auto end = encCopy.find(',', start + 7);
            encCopy.replace(start + 7, end - (start + 7), split == 15 ? "off" : split == 0 ? "auto" : std::to_string(split));
        }
    }
    const bool okStatus = (st != SessionState::Failed);
    const uint32_t liveW = m_liveWidth.load(std::memory_order_relaxed);
    const uint32_t liveH = m_liveHeight.load(std::memory_order_relaxed);
    const bool liveQueueReady = (rhi == 11) ||
                                (rhi == 12 && (liveQProof == "creation_hook" ||
                                               liveQProof == "resize_buffers1" ||
                                               liveQProof == "dxgi_present_queue" ||
                                               liveQProof == "cadence_sole_active"));
    const bool serviceOk = m_initialized.load(std::memory_order_relaxed) && m_hooksInstalled.load(std::memory_order_relaxed) && SUCCEEDED(devRemovedHr);
    const bool captureReady = serviceOk && !sealedForStart && !isActiveOrDraining && liveW >= 64 && liveH >= 64 && liveQueueReady;
    const uint64_t expFrames = ExpectedFrames();
    DXGI_FORMAT liveFmt = static_cast<DXGI_FORMAT>(m_liveFormat.load(std::memory_order_relaxed));

    char numBuf[2048];
    const double effTargetFps = static_cast<double>(fpsNumCopy) / static_cast<double>(fpsDenCopy);
    std::snprintf(
        numBuf, sizeof(numBuf),
        "\"ok\":%s,\"service_ok\":%s,\"capture_ready\":%s,\"recording\":%s,\"state\":\"%s\",\"session_id\":%llu,\"hooks_installed\":%s,\"pid\":%lu,"
        "\"cpu_avx2\":%s,\"rhi\":\"%s\",\"vendor_id\":%u,"
        "\"swapchain_width\":%u,\"swapchain_height\":%u,\"swapchain_format\":\"%s\",\"swapchain_colorspace\":%d,"
        "\"output_width\":%u,\"output_height\":%u,\"output_pix_fmt\":\"%s\","
        "\"live_present_fps\":%.2f,\"capture_wall_fps\":%.2f,\"target_video_fps\":%.2f,"
        "\"requested_video_fps\":%.6f,\"target_video_fps_num\":%u,\"target_video_fps_den\":%u,"
        "\"total_presents\":%llu,\"occluded_presents\":%llu,\"game_ticks\":%llu,"
        "\"submitted_frames\":%llu,\"harvested_frames\":%llu,\"accepted_frames\":%llu,\"expected_frames\":%llu,\"encoded_frames\":%llu,\"dropped_frames\":%llu,\"ring_skips\":%llu,"
        "\"present_hook_cost_us\":%llu,\"first_video_qpc_us\":%llu,"
        "\"telemetry_valid\":%s,\"black_frames\":%llu,\"frozen_frames\":%llu,"
        "\"luma_mean\":%.2f,\"motion_mad\":%.2f,\"peak_motion_mad\":%.2f,\"peak_motion_frame\":%llu,"
        "\"device_removed_hr\":%d",
        okStatus ? "true" : "false",
        serviceOk ? "true" : "false",
        captureReady ? "true" : "false",
        (st == SessionState::Recording || st == SessionState::Draining) ? "true" : "false",
        SessionStateName(st),
        static_cast<unsigned long long>(m_sessionId.load(std::memory_order_relaxed)),
        m_hooksInstalled ? "true" : "false",
        GetCurrentProcessId(),
        simd::CpuSupportsAvx2F16cFma() ? "true" : "false",
        (rhi == 12) ? "D3D12" : ((rhi == 11) ? "D3D11" : "PENDING"),
        vendorId,
        liveW,
        liveH,
        DxgiFormatName(liveFmt),
        m_liveColorSpace.load(std::memory_order_relaxed),
        outWCopy, outHCopy, simd::PixFmtToFfmpegName(pixFmtCopy),
        m_livePresentFps.load(std::memory_order_relaxed), avgThroughputFps, effTargetFps,
        targetFps, static_cast<unsigned>(fpsNumCopy), static_cast<unsigned>(fpsDenCopy),
        static_cast<unsigned long long>(m_totalPresents.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(m_occludedPresents.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(m_gameTickSeq.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(m_submittedToRing.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(m_harvestedCount.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(m_acceptedFrames.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(expFrames),
        static_cast<unsigned long long>(encFrames),
        static_cast<unsigned long long>(m_droppedFrames.load(std::memory_order_relaxed) + pendingUnretriedDrops),
        static_cast<unsigned long long>(ringSkips),
        static_cast<unsigned long long>(m_lastSubmitCostUs.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(m_firstDeliveredQpcUs.load()),
        m_telemetryValid.load(std::memory_order_relaxed) ? "true" : "false",
        static_cast<unsigned long long>(m_blackFrames.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(m_frozenFrames.load(std::memory_order_relaxed)),
        m_lastLumaMean.load(std::memory_order_relaxed),
        m_lastMotionMad.load(std::memory_order_relaxed),
        m_peakMotionMad.load(std::memory_order_relaxed),
        static_cast<unsigned long long>(m_peakMotionFrame.load(std::memory_order_relaxed)),
        static_cast<int>(devRemovedHr));

    const char* obsStage = "uninitialized";
    if (captureReady) {
        obsStage = "capture_ready";
    } else if (EarlyObserver::Instance().HasObservedFirstGraphicsCreation() ||
               EarlyObserver::Instance().GetObservedAudioStreamCount() > 0)
    {
        obsStage = "first_stream_observed";
    } else if (EarlyObserver::Instance().GetGraphicsObserverMode() == GraphicsObserverMode::LateAttachFallback) {
        obsStage = "unproven_late_attach";
    } else if (m_hooksInstalled.load(std::memory_order_relaxed)) {
        obsStage = "observer_armed";
    }

    std::ostringstream oss;
    oss << "{" << numBuf
        << ",\"observer_stage\":\"" << obsStage << "\""
        << ",\"graphics_observer_mode\":\"" << EarlyObserver::Instance().GetGraphicsObserverModeName() << "\""
        << ",\"audio_observer_mode\":\"" << EarlyObserver::Instance().GetAudioObserverModeName() << "\""
        << ",\"observed_audio_streams\":" << EarlyObserver::Instance().GetObservedAudioStreamCount()
        << ",\"tracked_active_render_streams\":" << DeterministicAudioManager::Instance().GetTrackedActiveRenderStreamCount()
        << ",\"audio_provider_registered\":" << (DeterministicAudioManager::Instance().HasRegisteredProvider() ? "true" : "false")
        << ",\"video_finalized\":" << (m_videoFinalized.load(std::memory_order_acquire) ? "true" : "false")
        << ",\"audio_finalized\":" << (m_audioFinalized.load(std::memory_order_acquire) ? "true" : "false")
        << ",\"host_restored\":" << (m_hostRestored.load(std::memory_order_acquire) ? "true" : "false")
        << ",\"deliverable_ready\":" << (m_deliverableReady.load(std::memory_order_acquire) ? "true" : "false")
        << ",\"audio_mode\":\"" << JsonEscape(audModeCopy) << "\""
        << ",\"audio_delivery\":\"" << JsonEscape(audDeliveryCopy) << "\""
        << ",\"audio_codec\":\"" << JsonEscape(audCodecCopy) << "\""
        << ",\"audio_muxed\":" << (sessionAudMuxed ? "true" : "false")
        << ",\"allow_unverified_audio_mux\":" << (allowUnverMux ? "true" : "false")
        << ",\"allow_session_mute\":" << (allowSessMute ? "true" : "false")
        << ",\"observed_d3d11_devices\":" << EarlyObserver::Instance().GetObservedD3d11DeviceCount()
        << ",\"observed_d3d12_devices\":" << EarlyObserver::Instance().GetObservedD3d12DeviceCount()
        << ",\"observed_d3d12_queues\":" << EarlyObserver::Instance().GetObservedD3d12QueueCount()
        << ",\"queue_signal_hook_active\":" << (EarlyObserver::Instance().HasQueueSignalHooks() ? "true" : "false")
        << ",\"late_probe_active\":" << (EarlyObserver::Instance().IsLateProbeActive() ? "true" : "false")
        << ",\"late_probe_generation\":" << EarlyObserver::Instance().GetProbeGeneration()
        << ",\"late_probe_completed_gen\":" << EarlyObserver::Instance().GetLastCompletedProbeGeneration()
        << ",\"late_probe_cancelled_count\":" << EarlyObserver::Instance().GetCancelledProbeCount()
        << ",\"bridge_level\":" << m_bridgeLevel.load(std::memory_order_acquire)
        << ",\"bridge_active\":" << (m_gtBridgeActive.load(std::memory_order_acquire) ? "true" : "false")
        << ",\"capture_audio_active\":" << (capAudioActive ? "true" : "false")
        << ",\"engine_restore_pending\":" << (m_gtController.HasSavedOrDeferredState() ? "true" : "false")
        << ",\"late_fallback_retry_pending\":" << (m_lateFallbackRetryNeeded.load(std::memory_order_acquire) ? "true" : "false")
        << ",\"bridge_diag\":\"" << JsonEscape(bridgeDiag) << "\""
        << ",\"pacing_degraded\":" << (pacingDeg ? "true" : "false")
        << ",\"gt_rhi_sync_waits\":" << m_gtRhiSyncWaits.load(std::memory_order_relaxed)
        << ",\"gt_rhi_sync_wait_total_us\":" << m_gtRhiSyncWaitTotalUs.load(std::memory_order_relaxed)
        << ",\"gt_rhi_sync_wait_max_us\":" << m_gtRhiSyncWaitMaxUs.load(std::memory_order_relaxed)
        << ",\"gt_rhi_sync_wait_timeouts\":" << m_gtRhiSyncWaitTimeouts.load(std::memory_order_relaxed)
        << ",\"tick_delta_mismatches\":" << m_videoTickDeltaMismatches.load(std::memory_order_relaxed);
    if (m_videoTickDeltaMismatches.load(std::memory_order_relaxed) > 0 && firstVidTickMm.valid) {
        oss << ",\"first_tick_mismatch\":{"
            << "\"frame_index\":" << firstVidTickMm.frameIndex
            << ",\"present_seq\":" << firstVidTickMm.presentSeq
            << ",\"prev_tick\":" << firstVidTickMm.prevTick
            << ",\"tick\":" << firstVidTickMm.tick
            << ",\"tick_delta\":" << firstVidTickMm.tickDelta
            << ",\"qpc_us\":" << firstVidTickMm.qpcUs
            << ",\"stage\":\"" << JsonEscape(firstVidTickMm.stage) << "\"}";
    }
    const uint64_t subCostSamples = m_submitCostSamples.load(std::memory_order_relaxed);
    const uint64_t subCostAvg = subCostSamples ? (m_submitCostSumUs.load(std::memory_order_relaxed) / subCostSamples) : 0;
    const uint32_t splitAtt = (isActiveOrDraining && zcActive)
        ? (effRhi == 12 ? m_d3d12.GetSplitReconfigAttempts() : m_d3d11.GetSplitReconfigAttempts())
        : latchedSplitAtt;
    const uint32_t splitOk = (isActiveOrDraining && zcActive)
        ? (effRhi == 12 ? m_d3d12.GetSplitReconfigSuccesses() : m_d3d11.GetSplitReconfigSuccesses())
        : latchedSplitOk;
    const int splitLastSt = (isActiveOrDraining && zcActive)
        ? (effRhi == 12 ? m_d3d12.GetSplitReconfigLastStatus() : m_d3d11.GetSplitReconfigLastStatus())
        : latchedSplitSt;
    const uint64_t armedUs  = m_recordingArmedQpcUs.load(std::memory_order_acquire);
    const uint64_t firstUs  = m_firstDeliveredQpcUs.load(std::memory_order_acquire);
    const uint64_t secondUs = m_secondDeliveredQpcUs.load(std::memory_order_acquire);
    const uint64_t lastDelUs = m_lastDeliveredQpcUs.load(std::memory_order_acquire);
    const uint64_t stopUs   = m_stopEnterQpcUs.load(std::memory_order_acquire);
    const uint64_t drainUs  = m_drainDoneQpcUs.load(std::memory_order_acquire);
    const uint64_t verifyUs = m_verifyDoneQpcUs.load(std::memory_order_acquire);
    const uint64_t delivUs  = m_deliveryDoneQpcUs.load(std::memory_order_acquire);
    const double startupMs  = (sessStartUsCopy > 0 && armedUs >= sessStartUsCopy)
        ? (static_cast<double>(armedUs - sessStartUsCopy) / 1000.0) : 0.0;
    const double firstGapMs = (firstUs > 0 && secondUs >= firstUs)
        ? (static_cast<double>(secondUs - firstUs) / 1000.0) : 0.0;
    const double steadyFps  = (secondUs > 0 && lastDelUs > secondUs && expFrames > 2)
        ? (static_cast<double>(expFrames - 2) / (static_cast<double>(lastDelUs - secondUs) / 1000000.0)) : 0.0;
    const double drainMs    = (stopUs > 0 && drainUs >= stopUs)
        ? (static_cast<double>(drainUs - stopUs) / 1000.0) : 0.0;
    const double verifyMs   = (drainUs > 0 && verifyUs >= drainUs)
        ? (static_cast<double>(verifyUs - drainUs) / 1000.0) : 0.0;
    const double deliveryMs = (stopUs > 0 && delivUs >= stopUs)
        ? (static_cast<double>(delivUs - stopUs) / 1000.0) : 0.0;
    const uint64_t liveRingWaitSum = isActiveOrDraining
        ? (effRhi == 12 ? m_d3d12.GetRingWaitTotalUs() : (effRhi == 11 ? m_d3d11.GetRingWaitTotalUs() : 0))
        : latchedRingWaitSum;
    const uint64_t liveRingWaitMax = isActiveOrDraining
        ? (effRhi == 12 ? m_d3d12.GetRingWaitMaxUs() : (effRhi == 11 ? m_d3d11.GetRingWaitMaxUs() : 0))
        : latchedRingWaitMax;
    const uint32_t liveMuxHw = (isActiveOrDraining && zcActive)
        ? (effRhi == 12 ? m_d3d12.GetZeroCopyMuxQueueHighWatermark() : m_d3d11.GetZeroCopyMuxQueueHighWatermark())
        : latchedMuxHw;
    const WindowSessionSnapshot winSnap = isActiveOrDraining
        ? m_windowSession.GetSnapshot()
        : (hasLatchedWin ? latchedWinSnap : m_windowSession.GetSnapshot());
    const uint32_t effActualW = srcActualW ? srcActualW : liveW;
    const uint32_t effActualH = srcActualH ? srcActualH : liveH;
    oss << ",\"capabilities\":{\"source_size\":true,\"monitor_routing\":true,\"background_input_guard\":true,\"two_stage_startup\":true}";
    oss << ",\"source\":{";
    if (reqSrcW > 0 && reqSrcH > 0) {
        oss << "\"requested\":[" << reqSrcW << "," << reqSrcH << "]";
    } else {
        oss << "\"requested\":null";
    }
    if (effActualW > 0 && effActualH > 0) {
        oss << ",\"actual\":[" << effActualW << "," << effActualH << "]";
    } else {
        oss << ",\"actual\":null";
    }
    if (winSnap.clientW > 0 && winSnap.clientH > 0) {
        oss << ",\"client\":[" << winSnap.clientW << "," << winSnap.clientH << "]";
    } else {
        oss << ",\"client\":null";
    }
    oss << ",\"phase\":\"" << JsonEscape(srcPhaseCopy) << "\""
        << ",\"route\":\"" << JsonEscape(winSnap.route) << "\""
        << ",\"monitor\":\"" << JsonEscape(winSnap.monitorId) << "\""
        << ",\"requested_monitor\":\"" << JsonEscape(winSnap.requestedMonitorId) << "\""
        << ",\"monitor_verified\":" << (winSnap.monitorVerified ? "true" : "false")
        << ",\"monitor_matched\":" << (winSnap.monitorMatched ? "true" : "false")
        << ",\"dpi\":" << winSnap.dpi
        << ",\"used_popup_fallback\":" << (winSnap.usedPopupFallback ? "true" : "false")
        << ",\"stable_presents\":" << srcStablePres
        << ",\"resize_generation\":" << srcResizeGen
        << ",\"size_overrides\":" << winSnap.sizeOverrides
        << ",\"style_overrides\":" << winSnap.styleOverrides
        << ",\"source_size_verified\":" << (srcVerified ? "true" : "false")
        << ",\"first_source_width\":" << firstSrcW
        << ",\"first_source_height\":" << firstSrcH
        << ",\"last_source_width\":" << lastSrcW
        << ",\"last_source_height\":" << lastSrcH
        << ",\"source_size_mismatch_count\":" << srcMismatchCnt
        << ",\"unexpected_scaling_count\":" << unexpScaleCnt
        << ",\"first_mismatch_frame\":" << (hasFirstMm ? std::to_string(firstMmFrame) : "null")
        << ",\"restore_pending\":" << (winSnap.restorePending ? "true" : "false")
        << "}";
    oss << ",\"background_input\":" << BackgroundInputGuard::Instance().BuildStatusJson();
    oss << ",\"perf_diag\":{"
        << "\"startup_ms\":" << startupMs
        << ",\"first_frame_gap_ms\":" << firstGapMs
        << ",\"first_10_max_gap_ms\":" << (static_cast<double>(m_first10MaxGapUs.load(std::memory_order_relaxed)) / 1000.0)
        << ",\"first_10_max_gap_frame\":" << m_first10MaxGapFrame.load(std::memory_order_relaxed)
        << ",\"steady_capture_fps\":" << steadyFps
        << ",\"present_cpu_p50_us\":" << ComputePresentCostPercentileUs(50)
        << ",\"present_cpu_p95_us\":" << ComputePresentCostPercentileUs(95)
        << ",\"present_cpu_p99_us\":" << ComputePresentCostPercentileUs(99)
        << ",\"ctrl_lock_wait_total_us\":" << m_ctrlLockWaitSumUs.load(std::memory_order_relaxed)
        << ",\"ctrl_lock_wait_max_us\":" << m_ctrlLockWaitMaxUs.load(std::memory_order_relaxed)
        << ",\"ring_wait_total_us\":" << liveRingWaitSum
        << ",\"ring_wait_max_us\":" << liveRingWaitMax
        << ",\"mux_queue_high_watermark\":" << liveMuxHw
        << ",\"drain_ms\":" << drainMs
        << ",\"verify_ms\":" << verifyMs
        << ",\"delivery_ms\":" << deliveryMs
        << "}";
    oss << ",\"present_hook_cost_avg_us\":" << subCostAvg
        << ",\"present_hook_cost_max_us\":" << m_submitCostMaxUs.load(std::memory_order_relaxed)
        << ",\"present_hook_cost_samples\":" << subCostSamples
        << ",\"orig_present_total_us\":" << m_origPresentSumUs.load(std::memory_order_relaxed)
        << ",\"orig_present_max_us\":" << m_origPresentMaxUs.load(std::memory_order_relaxed)
        << ",\"orig_present_samples\":" << m_origPresentSamples.load(std::memory_order_relaxed)
        << ",\"active_ring_slots\":" << latchedSlots
        << ",\"requested_chroma\":\"" << JsonEscape(reqChromaCopy) << "\""
        << ",\"effective_chroma\":\"" << JsonEscape(effChromaCopy) << "\""
        << ",\"chroma_fallback_reason\":\"" << JsonEscape(chromaFbCopy) << "\""
        << ",\"split_reconfig_attempts\":" << splitAtt
        << ",\"split_reconfig_successes\":" << splitOk
        << ",\"split_reconfig_last_status\":" << splitLastSt
        << ",\"last_submit_qpc_us\":" << m_lastSubmitQpcUs.load()
        << ",\"split_encode_mode\":" << (zcActive ? std::to_string(split) : "null")
        << ",\"bound_submit_fps\":" << m_boundSubmitFps.load()
        << ",\"zero_copy_active\":" << (zcActive ? "true" : "false")
        << ",\"copy_queue_used\":" << (cqUsed ? "true" : "false")
        << ",\"gpu_semiplanar_used\":" << (spUsed ? "true" : "false")
        << ",\"queue_proof_mode\":\"" << JsonEscape(qProofMode) << "\""
        << ",\"live_queue_proof_mode\":\"" << JsonEscape(liveQProof) << "\""
        << ",\"gpu_name\":\"" << JsonEscape(gpuName) << "\""
        << ",\"active_encoder\":\"" << JsonEscape(encCopy) << "\""
        << ",\"encoder_fallback_reason\":\"" << JsonEscape(encFbCopy) << "\""
        << ",\"zerocopy_fallback_reason\":\"" << JsonEscape(zcFallback) << "\""
        << ",\"pacing_mode\":\"" << pacingModeStr << "\""
        << ",\"session_audio\":" << (sessionAud ? "true" : "false")
        << ",\"pacing_note\":\"" << JsonEscape(pacingNote) << "\""
        << ",\"stop_reason\":\"" << JsonEscape(reasonCopy) << "\""
        << ",\"request_id\":\"" << JsonEscape(reqIdCopy) << "\""
        << ",\"output_path\":\"" << JsonEscape(outPathUtf8) << "\""
        << ",\"pipe_name\":\"" << JsonEscape(WToUtf8(m_pipeName)) << "\""
        << ",\"hook_diag\":\"" << JsonEscape(hookDiagCopy) << "\""
        << ",\"last_error\":\"" << JsonEscape(errCopy) << "\"";
    if (latchedAud) {
        if (sessionDetAud) {
            oss << ",\"audio\":" << DeterministicAudioManager::BuildEvidenceJson(detAudSum);
        } else {
            oss << ",\"audio\":{\"active\":" << (audSt.active ? "true" : "false")
                << ",\"ok\":" << (audSt.ok ? "true" : "false")
                << ",\"backend\":\"process_loopback\""
                << ",\"tier\":\"tier3_wallclock_reference\""
                << ",\"film_sync_verified\":false"
                << ",\"start_qpc_us\":" << audSt.startQpcUs
                << ",\"first_packet_qpc_us\":" << audSt.firstPacketQpcUs
                << ",\"first_device_position\":" << audSt.firstDevicePosition
                << ",\"first_nonzero_qpc_us\":" << audSt.firstNonZeroQpcUs
                << ",\"end_qpc_us\":" << audSt.endQpcUs
                << ",\"frames_written\":" << audSt.framesWritten
                << ",\"duration_sec\":" << audSt.durationSec
                << ",\"peak_db\":" << audSt.peakDb
                << ",\"rms_db\":" << audSt.rmsDb
                << ",\"sidecar_path\":\"" << JsonEscape(outPathUtf8.empty() ? "" : (outPathUtf8 + ".audio.json")) << "\""
                << ",\"last_error\":\"" << JsonEscape(audSt.lastError) << "\""
                << ",\"output_path\":\"" << JsonEscape(WToUtf8(audSt.outputPath)) << "\"}";
        }
    }
    const bool caps12 = rhi == 12 && m_d3d12.HasCapabilities();
    if (caps12 || (rhi == 11 && m_d3d11.HasCapabilities())) {
        auto caps = caps12 ? m_d3d12.GetCapabilities() : m_d3d11.GetCapabilities();
        const uint64_t now = GetTickCount64();
        {
            std::lock_guard lock(m_statusBudgetMu);
            if (now >= m_statusBudgetUntil || caps.adapterLuid.LowPart != m_statusBudgetLuid.LowPart ||
                caps.adapterLuid.HighPart != m_statusBudgetLuid.HighPart) {
                m_statusBudgetLuid = caps.adapterLuid;
                QueryLiveVramBudget(caps.adapterLuid, m_statusBudgetBytes, m_statusUsageBytes);
                m_statusBudgetUntil = now + 500;
            }
            if (m_statusBudgetBytes) {
                caps.vramBudgetBytes = m_statusBudgetBytes;
                caps.vramUsageBytes = m_statusUsageBytes;
            }
        }
        oss << ",\"gpu_capabilities\":" << CapabilitiesToJson(caps);
    }
    SystemMemorySnapshot sysMem{};
    if (QuerySystemMemorySnapshot(sysMem) && sysMem.valid) {
        oss << ",\"system_memory\":{\"avail_phys_mib\":" << (sysMem.availPhysBytes >> 20)
            << ",\"total_phys_mib\":" << (sysMem.totalPhysBytes >> 20)
            << ",\"avail_commit_mib\":" << (sysMem.availCommitBytes >> 20)
            << ",\"total_commit_mib\":" << (sysMem.totalCommitBytes >> 20) << "}";
    }
    oss << "}";
    return oss.str();
}

void CaptureManager::WriteStatusSnapshotFile() {
    if (m_captureDir.empty()) return;
    std::string st = HandleJsonCommand("{\"op\":\"status\"}");
    WriteTextFileAtomicW(m_captureDir + L"\\status.json", st);
}

} // namespace uecap

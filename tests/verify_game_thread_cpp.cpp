#include "engine_gt_controller.h"
#include "capture_window_session.h"
#include "camera_sequencer_ctl.h"
#include "mini_json.h"
#include "minhook_lite.h"
#include "mock_ue4ss_host.h"
#include "ue_capture_api.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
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
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace mock_ue4ss;
using namespace uecap;

int g_failures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "[FAIL] %s (line %d): %s\n", __FUNCTION__, __LINE__, (msg)); \
        ++g_failures; \
        return false; \
    } \
} while (0)

std::filesystem::path GetExeDir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path();
}

std::filesystem::path GetRepoRoot() {
    auto cur = GetExeDir();
    for (int depth = 0; depth < 6 && !cur.empty(); ++depth) {
        if (std::filesystem::is_regular_file(cur / L"CMakeLists.txt") ||
            std::filesystem::is_regular_file(cur / L"Mods" / L"UECapture" / L"dlls" / L"main.dll"))
        {
            return cur;
        }
        auto parent = cur.parent_path();
        if (parent == cur) break;
        cur = std::move(parent);
    }
    return GetExeDir().parent_path().parent_path();
}

struct MockHostBindings {
    HMODULE                           hHost               = nullptr;
    PFN_MockGetState                  getState            = nullptr;
    PFN_MockResetState                resetState          = nullptr;
    PFN_MockSetCvar                   setCvar             = nullptr;
    PFN_MockSetCvarConsole            setCvarConsole      = nullptr;
    PFN_MockExecConsoleCmd            execConsoleCmd      = nullptr;
    PFN_MockApplyGameMenuSettings     applyGameMenu       = nullptr;
    PFN_MockGetCvar                   getCvar             = nullptr;
    PFN_MockLoadAndStartMod           loadAndStartMod     = nullptr;
    PFN_MockFireUnrealInit            fireUnrealInit      = nullptr;
    PFN_MockUninstallMod              uninstallMod        = nullptr;
    PFN_MockPumpEngineTick            pumpEngineTick      = nullptr;
    PFN_MockPumpViewportTick          pumpViewportTick    = nullptr;
    PFN_MockPumpProcessEvent          pumpProcessEvent    = nullptr;
    PFN_MockPumpProcessEventCurThread pumpProcessEventCur = nullptr;
    PFN_MockGetLoadedModHandle        getModHandle        = nullptr;
    PFN_MockTriggerExternalCameraCut  triggerExternalCut  = nullptr;
    PFN_MockSimulateNativePcmCut      simulateNativePcmCut = nullptr;
    PFN_MockSimSeqCreateAndPlay       simSeqCreateAndPlay = nullptr;
    PFN_MockSimBlueprintSeqAndCut     simBlueprintSeqAndCut = nullptr;

    bool Load(const std::filesystem::path& dllPath) {
        hHost = LoadLibraryW(dllPath.c_str());
        if (!hHost) return false;
        getState            = reinterpret_cast<PFN_MockGetState>(GetProcAddress(hHost, "Mock_GetState"));
        resetState          = reinterpret_cast<PFN_MockResetState>(GetProcAddress(hHost, "Mock_ResetState"));
        setCvar             = reinterpret_cast<PFN_MockSetCvar>(GetProcAddress(hHost, "Mock_SetCvar"));
        setCvarConsole      = reinterpret_cast<PFN_MockSetCvarConsole>(GetProcAddress(hHost, "Mock_SetCvarConsole"));
        execConsoleCmd      = reinterpret_cast<PFN_MockExecConsoleCmd>(GetProcAddress(hHost, "Mock_ExecConsoleCmd"));
        applyGameMenu       = reinterpret_cast<PFN_MockApplyGameMenuSettings>(GetProcAddress(hHost, "Mock_ApplyGameMenuSettings"));
        getCvar             = reinterpret_cast<PFN_MockGetCvar>(GetProcAddress(hHost, "Mock_GetCvar"));
        loadAndStartMod     = reinterpret_cast<PFN_MockLoadAndStartMod>(GetProcAddress(hHost, "Mock_LoadAndStartMod"));
        fireUnrealInit      = reinterpret_cast<PFN_MockFireUnrealInit>(GetProcAddress(hHost, "Mock_FireUnrealInit"));
        uninstallMod        = reinterpret_cast<PFN_MockUninstallMod>(GetProcAddress(hHost, "Mock_UninstallMod"));
        pumpEngineTick      = reinterpret_cast<PFN_MockPumpEngineTick>(GetProcAddress(hHost, "Mock_PumpEngineTick"));
        pumpViewportTick    = reinterpret_cast<PFN_MockPumpViewportTick>(GetProcAddress(hHost, "Mock_PumpViewportTick"));
        pumpProcessEvent    = reinterpret_cast<PFN_MockPumpProcessEvent>(GetProcAddress(hHost, "Mock_PumpProcessEvent"));
        pumpProcessEventCur = reinterpret_cast<PFN_MockPumpProcessEventCurThread>(GetProcAddress(hHost, "Mock_PumpProcessEventCurThread"));
        getModHandle        = reinterpret_cast<PFN_MockGetLoadedModHandle>(GetProcAddress(hHost, "Mock_GetLoadedModHandle"));
        triggerExternalCut   = reinterpret_cast<PFN_MockTriggerExternalCameraCut>(GetProcAddress(hHost, "Mock_TriggerExternalCameraCut"));
        simulateNativePcmCut = reinterpret_cast<PFN_MockSimulateNativePcmCut>(GetProcAddress(hHost, "Mock_SimulateNativePcmCut"));
        simSeqCreateAndPlay  = reinterpret_cast<PFN_MockSimSeqCreateAndPlay>(GetProcAddress(hHost, "Mock_SimulateSequenceCreateAndPlay"));
        simBlueprintSeqAndCut = reinterpret_cast<PFN_MockSimBlueprintSeqAndCut>(GetProcAddress(hHost, "Mock_SimulateBlueprintVmSequenceAndCut"));
        return getState && resetState && setCvar && getCvar && loadAndStartMod &&
               fireUnrealInit && uninstallMod && pumpEngineTick && pumpViewportTick &&
               pumpProcessEvent && pumpProcessEventCur && getModHandle;
    }

    double CvarOr(const wchar_t* name, double def = -999999.0) const {
        double v = def;
        getCvar(name, &v);
        return v;
    }
};

std::string CmdJson(HMODULE hMod, const std::string& req) {
    using PFN_Cmd = int(__cdecl*)(const char*, char*, int);
    auto fn = reinterpret_cast<PFN_Cmd>(GetProcAddress(hMod, "uecap_command_json"));
    if (!fn) return "";
    std::string buf(65536, '\0');
    int len = fn(req.c_str(), buf.data(), static_cast<int>(buf.size()));
    if (len < 0) return "";
    if (static_cast<size_t>(len) < buf.size()) buf.resize(static_cast<size_t>(len));
    else buf.resize(std::strlen(buf.c_str()));
    return buf;
}

uint64_t ExtractU64Field(const std::string& json, const char* key) {
    std::string pat = std::string("\"") + key + "\":";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return 0;
    return std::strtoull(json.c_str() + pos + pat.size(), nullptr, 10);
}

std::string EscapeJsonPath(const std::filesystem::path& p) {
    std::string s = p.string();
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else out.push_back(c);
    }
    return out;
}

bool Contains(const std::string& hay, const char* needle) {
    return hay.find(needle) != std::string::npos;
}

int RunHiddenProcess(const std::wstring& cmdLine, DWORD timeoutMs = 30000, std::string* outDiag = nullptr) {
    if (outDiag) outDiag->clear();
    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags     = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    HANDLE hReadPipe  = nullptr;
    HANDLE hWritePipe = nullptr;
    BOOL inheritHandles = FALSE;
    if (outDiag) {
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
        if (CreatePipe(&hReadPipe, &hWritePipe, &sa, 0)) {
            SetHandleInformation(hReadPipe, HANDLE_FLAG_INHERIT, 0);
            si.dwFlags    |= STARTF_USESTDHANDLES;
            si.hStdInput   = nullptr;
            si.hStdOutput  = hWritePipe;
            si.hStdError   = hWritePipe;
            inheritHandles = TRUE;
        }
    }

    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');
    const BOOL created = CreateProcessW(
        nullptr, cmdBuf.data(), nullptr, nullptr, inheritHandles,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (hWritePipe) CloseHandle(hWritePipe);
    if (!created) {
        if (hReadPipe) CloseHandle(hReadPipe);
        return -1;
    }
    CloseHandle(pi.hThread);

    std::thread reader;
    if (hReadPipe && outDiag) {
        reader = std::thread([hReadPipe, outDiag]() {
            char buf[512];
            DWORD n = 0;
            while (ReadFile(hReadPipe, buf, sizeof(buf), &n, nullptr) && n > 0) {
                if (outDiag->size() < 4096) {
                    const size_t avail = 4096 - outDiag->size();
                    outDiag->append(buf, (std::min)(static_cast<size_t>(n), avail));
                }
            }
        });
    }

    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD code = 999;
    if (wait == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &code);
    } else {
        TerminateProcess(pi.hProcess, 998);
        code = 998;
    }
    CloseHandle(pi.hProcess);
    if (reader.joinable()) reader.join();
    if (hReadPipe) CloseHandle(hReadPipe);
    return static_cast<int>(code);
}

// --- Part A: Live Compiled `Mods/UECapture/dlls/main.dll` Unexempted ABI, Reflection & Concurrency Regressions ---

bool TestCase12B_BadAbiAndLevel1Fallback(const std::filesystem::path& binDir, const std::filesystem::path& mainDll, const std::filesystem::path& workDir) {
    std::printf("[TEST] Case 12B: Unexempted Bad-ABI rejection, Official v3.0.1 10-slot Level 1, & 16-slot Level 1 fallback\n");
    {
        MockHostBindings badHost;
        CHECK(badHost.Load(binDir / L"mock_ue4ss_bad_abi.dll"), "Failed to load mock_ue4ss_bad_abi.dll");
        badHost.resetState();
        void* mod = badHost.loadAndStartMod(mainDll.c_str());
        CHECK(mod == nullptr, "Drifted CppUserModBase host ABI must return nullptr from start_mod()");
        CHECK(badHost.getState()->baseCtorCalls == 0, "start_mod must exit BEFORE constructing CppUserModBase on bad ABI");
    }
    // Official v3.0.1 10-slot host -> verified Level 1 (no FCallbackOptions / Level 2 symbols)
    {
        MockHostBindings v301Official;
        CHECK(v301Official.Load(binDir / L"mock_ue4ss_v301.dll"), "Failed to load mock_ue4ss_v301.dll");
        v301Official.resetState();
        void* mod = v301Official.loadAndStartMod(mainDll.c_str());
        CHECK(mod != nullptr, "Official v3.0.1 10-slot host must pass Level 1 load gate");
        CHECK(v301Official.getState()->baseCtorCalls == 1, "Expected 1 base ctor call");
        v301Official.fireUnrealInit(mod);
        CHECK(v301Official.getState()->regCallbackCalls == 0, "Official v3.0.1 Level 1 host must not register Level 2 callbacks");
        std::string st = CmdJson(v301Official.getModHandle(), R"({"op":"status"})");
        CHECK(Contains(st, "\"bridge_level\":1") && Contains(st, "\"bridge_active\":false"), st.c_str());
        v301Official.uninstallMod(mod);
        CHECK(v301Official.getState()->baseDtorCalls == 1, "Official v3.0.1 uninstall_mod must invoke base dtor cleanly");
    }
    // 16-slot Level 1 host (missing Level 2 reflection symbols)
    {
        MockHostBindings l1Host;
        CHECK(l1Host.Load(binDir / L"mock_ue4ss_level1.dll"), "Failed to load mock_ue4ss_level1.dll");
        l1Host.resetState();
        void* mod = l1Host.loadAndStartMod(mainDll.c_str());
        CHECK(mod != nullptr, "Level 1 host with verified load ABI must return valid mod pointer");
        CHECK(l1Host.getState()->baseCtorCalls == 1, "Expected 1 base ctor call");
        l1Host.fireUnrealInit(mod);
        CHECK(l1Host.getState()->regCallbackCalls == 0, "Level 1 host must NEVER pass std::function callbacks");

        HMODULE hMod = l1Host.getModHandle();
        CHECK(hMod != nullptr, "Expected loaded main.dll handle");
        std::string st = CmdJson(hMod, R"({"op":"status"})");
        CHECK(Contains(st, "\"bridge_level\":1"), ("Expected bridge_level:1, got: " + st).c_str());
        CHECK(Contains(st, "\"bridge_active\":false"), ("Expected bridge_active:false, got: " + st).c_str());
        CHECK(Contains(st, "\"hooks_installed\":true"), ("Expected hooks_installed:true, got: " + st).c_str());

        std::string outPath = EscapeJsonPath(workDir / L"level1_reject.mp4");
        std::string badStart = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + outPath + "\",\"fixed_fps\":60}");
        CHECK(Contains(badStart, "\"ok\":false") && Contains(badStart, "engine_bridge_unavailable_in_host_abi"),
              ("Level 1 must reject fixed_fps honestly, got: " + badStart).c_str());

        std::string badGt = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + outPath + "\",\"pacing\":\"game_tick\"}");
        CHECK(Contains(badGt, "\"ok\":false") && Contains(badGt, "game_tick_bridge_unavailable"),
              ("Level 1 must reject game_tick without opt-in fallback, got: " + badGt).c_str());

        l1Host.uninstallMod(mod);
        CHECK(l1Host.getState()->baseDtorCalls == 1, "uninstall_mod must invoke base dtor cleanly");
    }
    return true;
}

bool TestCase12A_DualLifecyclePaths(const std::filesystem::path& binDir, const std::filesystem::path& mainDll) {
    std::printf("[TEST] Case 12A: v3.0.1-dev (16-slot vtable) vs Experimental (register_on_unreal_init dedup & hot-reload already-init)\n");
    {
        MockHostBindings v301Dev;
        CHECK(v301Dev.Load(binDir / L"mock_ue4ss_v301_dev.dll"), "Failed to load mock_ue4ss_v301_dev.dll");
        v301Dev.resetState();
        void* mod = v301Dev.loadAndStartMod(mainDll.c_str());
        CHECK(mod != nullptr, "v3.0.1-dev start_mod failed");
        CHECK(v301Dev.getState()->regOnUnrealInitCalls == 0, "v3.0.1-dev lacks register_on_unreal_init");
        v301Dev.fireUnrealInit(mod);
        CHECK(v301Dev.getState()->regCallbackCalls == 3 && v301Dev.getState()->activeCallbackCount == 3,
              "v3.0.1-dev slot[2] on_unreal_init must register 3 Level 2 callbacks");
        std::string st = CmdJson(v301Dev.getModHandle(), R"({"op":"status"})");
        CHECK(Contains(st, "\"bridge_level\":2") && Contains(st, "\"bridge_active\":true"), st.c_str());
        v301Dev.uninstallMod(mod);
        CHECK(v301Dev.getState()->activeCallbackCount == 0 && v301Dev.getState()->baseDtorCalls == 1,
              "v3.0.1-dev uninstall_mod must unregister all callbacks and call base dtor");
    }
    {
        MockHostBindings exp;
        CHECK(exp.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll");
        exp.resetState();
        void* mod = exp.loadAndStartMod(mainDll.c_str());
        CHECK(mod != nullptr, "exp start_mod failed");
        CHECK(exp.getState()->regOnUnrealInitCalls == 1, "exp must call register_on_unreal_init");
        exp.fireUnrealInit(mod);
        CHECK(exp.getState()->regCallbackCalls == 3 && exp.getState()->activeCallbackCount == 3,
              "Dual dispatch (register_on_unreal_init + slot[2]) must deduplicate to strictly 3 callbacks");
        exp.uninstallMod(mod);
        CHECK(exp.getState()->activeCallbackCount == 0 && exp.getState()->baseDtorCalls == 1,
              "exp uninstall_mod must unregister all callbacks and call base dtor");

        // Hot-reload path: hostAlreadyInitialized == true -> start_mod activates Level 2 immediately!
        exp.resetState();
        exp.getState()->ue4ssInitialized = true;
        void* modHot = exp.loadAndStartMod(mainDll.c_str());
        CHECK(modHot != nullptr, "Hot-reload start_mod failed");
        CHECK(exp.getState()->activeCallbackCount == 3, "Hot-reload start_mod must immediately activate Level 2 callbacks");
        std::string stHot = CmdJson(exp.getModHandle(), R"({"op":"status"})");
        CHECK(Contains(stHot, "\"bridge_level\":2") && Contains(stHot, "\"bridge_active\":true"), stHot.c_str());
        exp.uninstallMod(modHot);
        CHECK(exp.getState()->activeCallbackCount == 0, "Hot-reload uninstall_mod must unregister all callbacks");
    }
    return true;
}

bool TestCases1To11D_LiveDllWithMockHost(const std::filesystem::path& binDir, const std::filesystem::path& mainDll, const std::filesystem::path& workDir) {
    std::printf("[TEST] Cases 1-11B, 11D & Round-2 Hardening: Real main.dll + mock_ue4ss_exp.dll reflection & GT state machine\n");
    MockHostBindings host;
    CHECK(host.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll");
    host.resetState();
    auto* ms = host.getState();
    ms->fixedFrameRate = 37.0f;
    ms->bUseFixedFrameRate = false;
    ms->currentWorldDt = 1.0 / 37.0;
    ms->pcValid = true;
    ms->giValid = false;
    ms->useObjectPtrEncoding = true; // Encode EVERY ObjectProperty slot (`ptr ^ 5`) to verify zero raw-ptr reads!
    ms->swapIntPointOffsets  = true; // Swap X/Y offsets in CoreUObject.IntPoint to prove StaticFind dynamic reflection!
    host.setCvar(L"t.MaxFPS", 71.0, true);
    host.setCvar(L"r.ScreenPercentage", 87.0, true);

    void* mod = host.loadAndStartMod(mainDll.c_str());
    CHECK(mod != nullptr, "start_mod failed");
    host.fireUnrealInit(mod);
    HMODULE hMod = host.getModHandle();
    CHECK(hMod != nullptr, "main.dll handle missing");

    auto tick = [&]() { host.pumpEngineTick(1.0f / 60.0f); };
    auto mp4  = [&](const wchar_t* name) { return EscapeJsonPath(workDir / name); };

    // --- Round-2 #4: Worker-thread ProcessEventPre BEFORE any EngineTick MUST be rejected by IsInGameThreadRaw (no TID hijack!) ---
    uint64_t ticksInit = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    {
        std::thread workerPe([&]() {
            for (int i = 0; i < 5; ++i) host.pumpProcessEventCur();
        });
        workerPe.join();
    }
    CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == ticksInit,
          "Worker-thread ProcessEventPre must NOT advance game_ticks or hijack authoritative GT TID!");

    // --- Case 1: Cross-frame FixedFrameRate + CVar apply -> verify GetWorldDeltaSeconds -> recording -> stop restore ---
    ms->dtCallCount = 0;
    std::string resp = CmdJson(hMod,
        "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case1.mp4") +
        "\",\"engine_capture_options\":{\"fixed_fps\":48,\"cvars\":{\"t.MaxFPS\":48,\"r.ScreenPercentage\":93}}}");
    CHECK(Contains(resp, "\"state\":\"starting\""), resp.c_str());
    CHECK(!ms->bUseFixedFrameRate && std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01, "Must not mutate before GT tick");
    tick(); // Tick 1: apply only, stay starting!
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"starting\""), "Apply tick must stay starting");
    CHECK(ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 48.0f) < 0.01f, "FixedFrameRate not applied");
    CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 48.0) < 0.01 && std::fabs(host.CvarOr(L"r.ScreenPercentage") - 93.0) < 0.01, "CVars not applied");
    ms->currentWorldDt = 1.0 / 48.0;
    tick(); // Tick 2: verify delta & unlock recording!
    CHECK(ms->dtCallCount >= 1, "GetWorldDeltaSeconds was not called");
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Tick 2 must reach recording");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f, "FixedFrameRate not restored");
    CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01 && std::fabs(host.CvarOr(L"r.ScreenPercentage") - 87.0) < 0.01, "CVars not restored");
    CHECK(ms->fstringCtorCalls > 0 && ms->fstringCtorCalls == ms->fstringDtorCalls, "FString ctor/dtor imbalance!");

    // --- Round-2 #4: Mid-travel (`UWorld == nullptr`) EngineTickPre + ViewportTickPre MUST strictly count +1 (not +2!) ---
    {
        bool prevPc = ms->pcValid, prevGi = ms->giValid;
        ms->pcValid = false;
        ms->giValid = false;
        uint64_t tBefore = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
        tick();
        host.pumpViewportTick(1.0f / 60.0f);
        host.pumpProcessEvent();
        uint64_t tAfter = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
        CHECK(tAfter == tBefore + 1, "EngineTickPre + ViewportTickPre + ProcessEventPre during null UWorld must count strictly +1!");
        ms->pcValid = prevPc;
        ms->giValid = prevGi;
    }

    // --- Case 2: Overridden/stale DeltaSeconds fails with world_delta_seconds_mismatch & restores ---
    ms->currentWorldDt = 1.0 / 30.0;
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case2.mp4") +
        "\",\"engine_capture_options\":{\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60}}}"), "\"state\":\"starting\""), "Case 2 start");
    for (int i = 0; i < 9; ++i) tick();
    CmdJson(hMod, R"({"op":"wait","timeout_ms":2000})");
    std::string st2 = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(st2, "\"state\":\"failed\"") && Contains(st2, "world_delta_seconds_mismatch"), st2.c_str());
    CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f && std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01, "Case 2 rollback failed");

    // --- Case 3: Zero/paused DeltaSeconds fails with world_delta_seconds_invalid & restores ---
    ms->currentWorldDt = 0.0;
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case3.mp4") +
        "\",\"engine_capture_options\":{\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60}}}"), "\"state\":\"starting\""), "Case 3 start");
    for (int i = 0; i < 9; ++i) tick();
    CmdJson(hMod, R"({"op":"wait","timeout_ms":2000})");
    std::string st3 = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(st3, "\"state\":\"failed\"") && Contains(st3, "world_delta_seconds_invalid"), st3.c_str());
    CHECK(!ms->bUseFixedFrameRate && std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01, "Case 3 rollback failed");

    // --- Case 4: Missing GetWorldDeltaSeconds fails unless allow_unverified_delta=true ---
    ms->hasGetWorldDeltaSeconds = false;
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case4.mp4") +
        "\",\"engine_capture_options\":{\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60}}}"), "\"state\":\"starting\""), "Case 4 start");
    for (int i = 0; i < 9; ++i) tick();
    CmdJson(hMod, R"({"op":"wait","timeout_ms":2000})");
    std::string st4 = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(st4, "\"state\":\"failed\"") && Contains(st4, "world_delta_seconds_unavailable"), st4.c_str());

    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case4b.mp4") +
        "\",\"allow_unverified_delta\":true,\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60}}"), "\"state\":\"starting\""), "Case 4b start");
    tick();
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 4b opt-in failed");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    ms->hasGetWorldDeltaSeconds = true;
    CHECK(!ms->bUseFixedFrameRate && std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01, "Case 4b rollback failed");

    // --- Case 5: WorldContext lost between apply (Tick 1) and verify (Tick 2), recovers on Tick 3 ---
    ms->currentWorldDt = 1.0 / 60.0;
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case5.mp4") +
        "\",\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60}}"), "\"state\":\"starting\""), "Case 5 start");
    tick();
    ms->pcValid = false;
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"starting\""), "Case 5 must wait during missing world");
    ms->pcValid = true;
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 5 must recover");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(!ms->bUseFixedFrameRate && std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01, "Case 5 restore failed");

    // --- Case 6 & Case 7: GameInstance-only WorldContext + Session A deferred rollback does NOT clobber Session B! ---
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case6_a.mp4") +
        "\",\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60,\"r.ScreenPercentage\":67}}"), "\"state\":\"starting\""), "Case 6 start");
    tick();
    ms->pcValid = false;
    ms->giValid = false;
    for (int i = 0; i < 8; ++i) tick();
    CmdJson(hMod, R"({"op":"wait","timeout_ms":2000})");
    tick();
    CHECK(!ms->bUseFixedFrameRate && std::fabs(host.CvarOr(L"t.MaxFPS") - 60.0) < 0.01, "Case 6 pending CVars expected");

    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case7_b.mp4") +
        "\",\"fixed_fps\":48}"), "\"state\":\"starting\""), "Case 7 Session B start");
    tick();
    CHECK(ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 48.0f) < 0.01f, "Session B FixedFrameRate=48 missing");
    ms->giValid = true;
    ms->giHasWorld = true;
    ms->currentWorldDt = 1.0 / 48.0;
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Session B must verify on GI-only");
    CHECK(ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 48.0f) < 0.01f, "Session A rollback clobbered Session B FixedFrameRate!");
    CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01 && std::fabs(host.CvarOr(L"r.ScreenPercentage") - 87.0) < 0.01,
          "Session A pending CVars must flush cleanly on GI-only recovery!");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f, "Session B restore failed");

    // --- Case 8: Same-frame multi-callback dedup + 260ms frozen RealTimeSeconds safety drain ---
    ms->hasGetRealTimeSeconds = true;
    ms->realTimeSeconds = 10.0;
    ms->currentWorldDt  = 1.0 / 37.0;
    uint64_t ticksBefore8 = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case8.mp4") +
        "\",\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60}}"), "\"state\":\"starting\""), "Case 8 start");
    tick();
    uint64_t ticksAfterFirst = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    CHECK(ticksAfterFirst == ticksBefore8 + 1, "Case 8 expected +1 game_tick");
    ms->currentWorldDt = 1.0 / 60.0;
    for (int i = 0; i < 4; ++i) {
        tick();
        host.pumpViewportTick(1.0f / 60.0f);
    }
    Sleep(265);
    tick();
    std::string st8Mid = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(st8Mid, "\"state\":\"starting\""), ("Frozen clock verified prematurely: " + st8Mid).c_str());
    CHECK(ExtractU64Field(st8Mid, "game_ticks") == ticksAfterFirst, "Frozen 265ms drain inflated game_ticks");
    ms->realTimeSeconds = 10.016667;
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 8 next frame must verify");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    uint64_t ticksAtStop = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    Sleep(265);
    tick();
    CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == ticksAtStop, "Paused restore inflated ticks");
    CHECK(!ms->bUseFixedFrameRate && std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01, "Case 8 paused restore failed");

    // --- Case 9A: Same-engine-frame map travel prefers GetFrameCount, and falls back to UWorld* world_time re-anchoring ---
    ms->hasGetFrameCount = true;
    ms->frameCount = 900;
    ms->useWorld2 = false;
    ms->realTimeSeconds = 150.0;
    ms->world2RealTimeSeconds = 0.0;
    tick();
    ms->frameCount = 901;
    uint64_t g9a = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case9a_fc.mp4") +
        "\",\"max_fps\":60}"), "\"state\":\"starting\""), "Case 9A start");
    tick();
    CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 60.0) < 0.01, "Case 9A apply failed");
    uint64_t g9aAfterApply = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    CHECK(g9aAfterApply == g9a + 1, "Case 9A expected +1 tick");
    ms->useWorld2 = true;
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"starting\""), "Same-frame travel verified prematurely");
    CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == g9a + 1, "Same-frame travel inflated ticks");
    ms->frameCount = 902;
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Frame 902 must verify");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01, "Case 9A restore failed");

    ms->hasGetFrameCount = false;
    ms->useWorld2 = false;
    ms->realTimeSeconds = 150.0;
    ms->world2RealTimeSeconds = 0.0;
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case9a_wt.mp4") +
        "\",\"max_fps\":60}"), "\"state\":\"starting\""), "Case 9A-B start");
    tick();
    ms->realTimeSeconds = 150.016667;
    tick();
    if (Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\"")) {
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        tick();
        ms->realTimeSeconds = 151.0;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case9a_wt2.mp4") +
            "\",\"max_fps\":60}"), "\"state\":\"starting\""), "Case 9A-B2 start");
        tick();
    }
    uint64_t gWt1 = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    ms->useWorld2 = true;
    ms->world2RealTimeSeconds = 0.0;
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"starting\""), "World2 0.0 verified prematurely");
    CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == gWt1, "World2 0.0 inflated ticks");
    ms->world2RealTimeSeconds = 0.016667;
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "World2 step must verify");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    ms->hasGetRealTimeSeconds = false;
    ms->useWorld2 = false;

    // --- Case 10: UE4 missing Lumen, explicit override precedence, disable_frame_gen mid-map-load, persistent GI nil-world, 35-tick blocked restore ---
    ms->ue4MissingLumenMode = true;
    ms->currentWorldDt = 1.0 / 60.0;
    ms->pcValid = true;
    host.setCvar(L"r.VSync", 1.0, true);
    host.setCvar(L"t.UnfocusedFrameRateLimit", 30.0, true);
    host.setCvar(L"r.MaterialQualityLevel", 1.0, true);
    host.setCvar(L"r.SkeletalMeshLODBias", 2.0, true);
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case10_ue4.mp4") +
        "\",\"profile\":\"balanced_hq\",\"fps\":60,\"screen_percentage\":82}"), "\"state\":\"starting\""), "Case 10 start");
    tick();
    CHECK(std::fabs(host.CvarOr(L"r.ScreenPercentage") - 82.0) < 0.01, "Explicit screen_percentage=82 must override balanced_hq");
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "UE4 missing Lumen must succeed");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01 && std::fabs(host.CvarOr(L"r.ScreenPercentage") - 87.0) < 0.01, "Case 10 restore failed");

    ms->pcValid = false;
    ms->giValid = true;
    ms->giHasWorld = false;
    host.setCvar(L"r.FidelityFX.FI.Enabled", 1.0, true);
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case10_gi_gap.mp4") +
        "\",\"disable_frame_gen\":true}"), "\"state\":\"starting\""), "Case 10 GI gap start");
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"starting\"") && std::fabs(host.CvarOr(L"r.FidelityFX.FI.Enabled") - 1.0) < 0.01, "Must defer apply while GetWorld()==nullptr");
    ms->giHasWorld = true;
    tick();
    CHECK(std::fabs(host.CvarOr(L"r.FidelityFX.FI.Enabled")) < 0.01 && Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"starting\""), "Must wait 1 tick after apply");
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Must reach recording");

    for (int loseRead = 0; loseRead <= 1; ++loseRead) {
        if (loseRead == 1) {
            CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case10_rb1.mp4") +
                "\",\"disable_frame_gen\":true}"), "\"state\":\"starting\""), "Case 10 rb1 start");
            tick(); tick();
            CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 10 rb1 rec");
        }
        ms->canWriteFi = false;
        ms->canReadFi  = (loseRead == 0);
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        for (int i = 0; i < 35; ++i) tick();
        CHECK(std::fabs(host.CvarOr(L"r.FidelityFX.FI.Enabled")) < 0.01, "FI should still be 0 while blocked");
        ms->canWriteFi = true;
        ms->canReadFi  = true;
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.FidelityFX.FI.Enabled") - 1.0) < 0.01, "Deferred CVar restore dropped prematurely!");
    }

    ms->lockFidelityFi = true;
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11b_fg.mp4") +
        "\",\"fixed_fps\":60,\"disable_frame_gen\":true,\"strict_cvars\":false,\"optional_cvars\":{\"r.FidelityFX.FI.Enabled\":0}}"), "\"state\":\"starting\""), "Case 11B FG start");
    for (int i = 0; i < 9; ++i) tick();
    CmdJson(hMod, R"({"op":"wait","timeout_ms":2000})");
    std::string fgFail = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(fgFail, "\"state\":\"failed\"") && Contains(fgFail, "cvar_mismatch:r.FidelityFX.FI.Enabled"), fgFail.c_str());
    ms->lockFidelityFi = false;

    // --- Case 11A & 11B: Clamped multi-vendor upscalers ---
    ms->clampVendorUpscalers = true;
    host.setCvar(L"r.NGX.DLSS.Quality", 1.0, true);
    host.setCvar(L"r.FidelityFX.FSR3.QualityMode", 2.0, true);
    host.setCvar(L"r.XeSS.Quality", 101.0, true);
    host.setCvar(L"r.CustomOptPlugin", 3.0, true);
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11a.mp4") +
        "\",\"profile\":\"master_4k_native\",\"set_res_4k\":false,\"fps\":60,"
        "\"cvars\":{\"r.NGX.DLSS.Quality\":-2,\"r.FidelityFX.FSR3.QualityMode\":0,\"r.XeSS.Quality\":104},"
        "\"optional_cvars\":{\"r.CustomOptPlugin\":9}}"), "\"state\":\"starting\""), "Case 11A start");
    tick();
    CHECK(std::fabs(host.CvarOr(L"r.NGX.DLSS.Quality") - 0.0) < 0.01 &&
          std::fabs(host.CvarOr(L"r.FidelityFX.FSR3.QualityMode") - 1.0) < 0.01 &&
          std::fabs(host.CvarOr(L"r.XeSS.Quality") - 103.0) < 0.01 &&
          std::fabs(host.CvarOr(L"r.CustomOptPlugin") - 5.0) < 0.01, "Clamped values mismatch");
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Clamped vendor upscalers must succeed");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(std::fabs(host.CvarOr(L"r.NGX.DLSS.Quality") - 1.0) < 0.01 &&
          std::fabs(host.CvarOr(L"r.FidelityFX.FSR3.QualityMode") - 2.0) < 0.01 &&
          std::fabs(host.CvarOr(L"r.XeSS.Quality") - 101.0) < 0.01 &&
          std::fabs(host.CvarOr(L"r.CustomOptPlugin") - 3.0) < 0.01, "Clamped vendor upscalers must restore");

    // --- Round-2 Coverage Gap 2: Swapped `/Script/CoreUObject.IntPoint` X/Y offsets via StaticFind round-trip exact 1920x1080w! ---
    if (host.execConsoleCmd) host.execConsoleCmd(L"r.SetRes ");
    ms->intPointStaticFindHits = 0;
    ms->lastResCmdExecuted[0]  = '\0';
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case_intpoint.mp4") +
        "\",\"res_cmd\":\"r.SetRes 3840x2160w\"}"), "\"state\":\"starting\""), "IntPoint res_cmd start");
    tick(); // Reads GetScreenResolution() with swapped offsets (+4/+0) and executes r.SetRes 3840x2160w
    CHECK(ms->intPointStaticFindHits >= 1, "ReadOriginalResCmd must resolve /Script/CoreUObject.IntPoint via StaticFind!");
    CHECK(std::strcmp(ms->lastResCmdExecuted, "r.SetRes 3840x2160w") == 0, ms->lastResCmdExecuted);
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick(); // Restores original resolution -> MUST be 1920x1080w (NOT swapped 1080x1920w!)
    CHECK(std::strcmp(ms->lastResCmdExecuted, "r.SetRes 1920x1080w") == 0, ms->lastResCmdExecuted);

    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11b_strict.mp4") +
        "\",\"fixed_fps\":60,\"strict_cvars\":true,\"cvars\":{\"r.NGX.DLSS.Quality\":-2}}"), "\"state\":\"starting\""), "Case 11B strict start");
    for (int i = 0; i < 9; ++i) tick();
    CmdJson(hMod, R"({"op":"wait","timeout_ms":2000})");
    std::string stStrict = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(stStrict, "\"state\":\"failed\"") && Contains(stStrict, "cvar_mismatch:r.NGX.DLSS.Quality"), stStrict.c_str());

    // --- Case 11D: Plain start auto HDR probe + HUD/CameraCuts/Slomo ---
    host.setCvar(L"r.HDR.EnableHDROutput", 1.0, true);
    host.setCvar(L"r.HDR.Display.OutputDevice", 3.0, true);
    ms->hdrReads = 0;
    std::string plainHdr = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11d_hdr.mp4") + "\"}");
    CHECK(Contains(plainHdr, "\"state\":\"starting\""), ("Plain start must schedule probe_hdr: " + plainHdr).c_str());
    tick();
    CHECK(ms->hdrReads >= 1, "Plain start must read r.HDR.EnableHDROutput on Tick 1");
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Plain start probe_hdr must enter recording");
    CHECK(!ms->bUseFixedFrameRate, "Plain start probe_hdr must not mutate FixedFrameRate");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();

    ms->pcValid = true;
    ms->hasHud = true;
    ms->bShowHUD = true;
    ms->hasSeqActor = true;
    ms->cameraCutsDisabled = false;
    ms->hasSlomoTrack = true;
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11d_hud_cuts.mp4") +
        "\",\"fixed_fps\":60,\"hide_hud\":true,\"disable_camera_cuts\":true,\"clear_camera_fade\":true,\"super_realtime_mult\":3}"),
        "\"state\":\"starting\""), "HUD/Cuts start");
    tick();
    CHECK(!ms->bShowHUD && ms->cameraCutsDisabled && std::fabs(ms->globalTimeDilation - 1.0) < 0.01,
          "HUD must hide, CameraCuts must disable, and Slomo track must gate super_realtime_mult to 1x!");
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "HUD/Cuts verify");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(ms->bShowHUD && !ms->cameraCutsDisabled, "HUD and CameraCuts must restore on stop!");

    // --- Round-2 #5: GC-destroyed HUD / SequencePlayer / World1 safety (FWeakObjectPtr) + zero World2 TimeDilation pollution! ---
    ms->hasSlomoTrack = false;
    ms->globalTimeDilation = 1.0;
    ms->world2TimeDilation = 1.75;
    ms->useWorld2 = false;
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case_weak_gc.mp4") +
        "\",\"fixed_fps\":60,\"hide_hud\":true,\"disable_camera_cuts\":true,\"super_realtime\":\"always\",\"super_realtime_mult\":2.5}"),
        "\"state\":\"starting\""), "Weak GC start");
    tick();
    CHECK(!ms->bShowHUD && ms->cameraCutsDisabled && std::fabs(ms->globalTimeDilation - 2.5) < 0.01, "Weak GC apply failed");
    tick();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Weak GC recording");
    // Destroy HUD, SequencePlayer, and World1 while travelling to World2 (which has its own 1.75x dilation!)
    ms->hudDestroyed    = true;
    ms->seqDestroyed    = true;
    ms->world1Destroyed = true;
    ms->useWorld2       = true;
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick(); // Must resolve FWeakObjectPtr -> nullptr cleanly without touching poisoned objects or overwriting World2's 1.75!
    CHECK(std::fabs(ms->world2TimeDilation - 1.75) < 0.01,
          "Old World1 TimeDilation restore must NEVER pollute new World2's TimeDilation!");
    ms->hudDestroyed = ms->seqDestroyed = ms->world1Destroyed = false;
    ms->useWorld2 = false;

    // --- Round-2 Coverage Gap 2: ProcessEvent C++ exception unwind keeps FString ctor/dtor strictly balanced! ---
    ms->throwInProcessEventOnce = true;
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case_exc_fstr.mp4") +
        "\",\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60}}"), "\"state\":\"starting\""), "Exception FString start");
    tick(); // ProcessEvent throws inside CVar read; mock catches at callback edge, RAII cleans up FString!
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(ms->fstringCtorCalls == ms->fstringDtorCalls, "FString ctor/dtor imbalance after ProcessEvent exception unwind!");

    // Case 11F: UGameUserSettings priority preservation (`r.VSync` + `t.MaxFPS` stay at `ECVF_SetByGameSetting`
    // so in-game Settings menu toggles succeed after stop; pre-existing `SetByConsole` falls back cleanly!)
    {
        CHECK(host.applyGameMenu && host.setCvarConsole, "Missing GameUserSettings menu helpers on mock_ue4ss_exp.dll");
        ms->cvarPriorityBlockedWrites = 0;
        ms->gusApplyNonResCalls       = 0;
        ms->gusHdrDisplayEnabled      = false;
        host.setCvar(L"r.HDR.EnableHDROutput", 0.0, true);
        host.setCvar(L"r.VSync", 0.0, true);
        host.setCvar(L"t.MaxFPS", 0.0, true);
        host.setCvar(L"t.UnfocusedFrameRateLimit", 30.0, true);
        host.setCvar(L"r.SkeletalMeshLODBias", 1.0, true);
        host.setCvar(L"r.ScreenPercentage", 100.0, true);

        // 1) Game menu enables VSync=1 and FrameRateLimit=60 (`SetByGameSetting`)
        host.applyGameMenu(true, 60.0f);
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01 && std::fabs(host.CvarOr(L"t.MaxFPS") - 60.0) < 0.01,
              "Case 11F initial game menu apply failed");
        CHECK(ms->cvarPriorityBlockedWrites == 0, "Case 11F unexpected initial priority block");

        // 2) Record with `{"vsync":0}` and stop -> restores `r.VSync=1` at `SetByGameSetting`, menu can still toggle OFF!
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11f_vsync.mp4") +
            "\",\"engine_capture_options\":{\"vsync\":0}}"), "\"state\":\"starting\""), "Case 11F vsync start failed");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01, "Case 11F vsync=0 not applied via GameUserSettings");
        tick();
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 11F vsync did not reach recording");
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01, "Case 11F vsync=1 not restored");
        host.applyGameMenu(false, 120.0f);
        CHECK(ms->cvarPriorityBlockedWrites == 0 &&
              std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01 &&
              std::fabs(host.CvarOr(L"t.MaxFPS") - 120.0) < 0.01,
              "Case 11F post-stop game menu VSync/MaxFPS toggle was blocked by SetByConsole priority!");

        // 3) Repeat with full profile `agent_fast` (sets both `r.VSync=0` and `t.MaxFPS=0`), stop, then toggle via menu!
        host.applyGameMenu(true, 60.0f);
        ms->currentWorldDt = 1.0 / 60.0;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11f_profile.mp4") +
            "\",\"engine_capture_options\":{\"profile\":\"agent_fast\",\"set_res_4k\":false}}"), "\"state\":\"starting\""),
            "Case 11F profile start failed");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01 && std::fabs(host.CvarOr(L"t.MaxFPS") - 0.0) < 0.01,
              "Case 11F profile did not apply r.VSync/t.MaxFPS");
        tick();
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 11F profile did not reach recording");
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01 && std::fabs(host.CvarOr(L"t.MaxFPS") - 60.0) < 0.01,
              "Case 11F profile did not restore r.VSync/t.MaxFPS");
        host.applyGameMenu(false, 90.0f);
        CHECK(ms->cvarPriorityBlockedWrites == 0 &&
              std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01 &&
              std::fabs(host.CvarOr(L"t.MaxFPS") - 90.0) < 0.01,
              "Case 11F post-profile game menu VSync/MaxFPS toggle was blocked by SetByConsole priority!");

        // 4) Pre-existing console override (`SetByConsole` on `r.VSync=1` while `gusVSyncEnabled==true`):
        //    UECapture detects `SetByGameSetting` didn't change `r.VSync`, restores `gusVSyncEnabled`,
        //    falls back to `ExecuteConsoleCommand("r.VSync 0")`, and restores `r.VSync=1` on stop!
        host.applyGameMenu(true, 60.0f);
        host.setCvarConsole(L"r.VSync", 1.0);
        const int blocksBefore = ms->cvarPriorityBlockedWrites;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11f_console_fallback.mp4") +
            "\",\"engine_capture_options\":{\"vsync\":0}}"), "\"state\":\"starting\""), "Case 11F console fallback start failed");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01 && ms->gusVSyncEnabled &&
              ms->cvarPriorityBlockedWrites > blocksBefore,
              "Case 11F pre-existing SetByConsole fallback did not apply r.VSync=0 or left gusVSyncEnabled dirty!");
        tick();
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 11F fallback did not reach recording");
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01, "Case 11F console fallback did not restore r.VSync=1!");

        // 5) Lowercase `{"cvars":{"r.vsync":0}}` MUST also route through `UGameUserSettings` and keep menu unlocked!
        CHECK(host.execConsoleCmd != nullptr, "Missing Mock_ExecConsoleCmd");
        ms->cvarPriorityBlockedWrites = 0;
        host.setCvar(L"r.VSync", 0.0, true);
        host.applyGameMenu(true, 60.0f);
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11f_lc_vsync.mp4") +
            "\",\"engine_capture_options\":{\"cvars\":{\"r.vsync\":0}}}"), "\"state\":\"starting\""),
            "Case 11F lowercase r.vsync start failed");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01, "Case 11F lowercase r.vsync=0 not applied");
        tick();
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 11F lowercase r.vsync did not reach recording");
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01, "Case 11F lowercase r.vsync=1 not restored");
        host.applyGameMenu(false, 60.0f);
        CHECK(ms->cvarPriorityBlockedWrites == 0 && std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01,
              "Case 11F lowercase r.vsync locked VSync at SetByConsole!");

        // 6) Menu `FrameRateLimit=60` + console `t.MaxFPS 30` + `{"max_fps":120}` -> MUST restore `t.MaxFPS=30`
        //    AND preserve `UGameUserSettings::FrameRateLimit == 60` (never clobbering menu value with 30)!
        host.setCvar(L"t.MaxFPS", 0.0, true);
        host.applyGameMenu(true, 60.0f);
        host.execConsoleCmd(L"t.MaxFPS 30");
        CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 30.0) < 0.01 && std::fabs(ms->gusFrameRateLimit - 60.0f) < 0.01f,
              "Case 11F MaxFPS precondition failed");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11f_maxfps_menu.mp4") +
            "\",\"engine_capture_options\":{\"max_fps\":120}}"), "\"state\":\"starting\""), "Case 11F max_fps start failed");
        tick();
        CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 120.0) < 0.01 && std::fabs(ms->gusFrameRateLimit - 60.0f) < 0.01f,
              "Case 11F max_fps=120 mutated GameUserSettings FrameRateLimit!");
        tick();
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 11F max_fps did not reach recording");
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        tick();
        CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 30.0) < 0.01 && std::fabs(ms->gusFrameRateLimit - 60.0f) < 0.01f,
              "Case 11F max_fps restore clobbered GameUserSettings FrameRateLimit or failed to restore 30!");
        host.applyGameMenu(true, 90.0f);
        CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 90.0) < 0.01, "Case 11F post-stop menu FrameRateLimit=90 failed!");

        // 7) HDR enabled + `-SAVEWINPOS=1` (`WM_MOVE` -> `UGameEngine::OnGameWindowMoved` -> `SaveConfig()`) +
        //    user switched to windowed (`r.SetRes 1280x720w`) at BOTH off-center `(123, 87)` AND already-centered
        //    `(320, 180)` + `{"vsync":0}` ONLY ->
        //    MUST keep windowed mode (`1280x720w`), keep the exact Win32 window position, preserve menu
        //    `1920x1080` / `FullscreenMode=0` in BOTH memory AND `-SAVEWINPOS=1` `SaveConfig()` snapshot on disk,
        //    AND keep `r.VSync` at `SetByGameSetting` so post-stop menu toggles STILL work!
        {
            struct SaveWinPosTracker {
                MockHostBindings* host = nullptr;
                int     savedCount     = 0;
                int32_t savedResX      = 0;
                int32_t savedResY      = 0;
                int32_t savedFsMode    = -1;
                int32_t savedPrefFs    = -1;
                bool    savedVSync     = false;
                LONG    savedWinX      = 0;
                LONG    savedWinY      = 0;
            } saveWinPos{ &host };

            auto mockWndProc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
                if (msg == WM_MOVE) {
                    auto* tr = reinterpret_cast<SaveWinPosTracker*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                    if (tr && tr->host) {
                        auto* st = tr->host->getState();
                        RECT rc{};
                        GetWindowRect(hwnd, &rc);
                        ++tr->savedCount;
                        tr->savedResX   = st->screenResX;
                        tr->savedResY   = st->screenResY;
                        tr->savedFsMode = st->fullscreenMode;
                        tr->savedPrefFs = st->preferredFullscreenMode;
                        tr->savedVSync  = st->gusVSyncEnabled;
                        tr->savedWinX   = rc.left;
                        tr->savedWinY   = rc.top;
                    }
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            };
            WNDPROC fnWndProc = +mockWndProc;

            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = DefWindowProcW;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"UnrealWindow";
            RegisterClassExW(&wc);
            HWND hMockGame = CreateWindowExW(
                0, L"UnrealWindow", L"UECapMockGame", WS_POPUP,
                123, 87, 1280, 720, nullptr, nullptr, wc.hInstance, nullptr);
            struct ScopedHwnd {
                HWND h = nullptr;
                HINSTANCE hInst = nullptr;
                mock_ue4ss::MockEngineState* st = nullptr;
                ~ScopedHwnd() {
                    if (st) st->mockGameHwnd = nullptr;
                    if (h) {
                        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
                        DestroyWindow(h);
                    }
                    if (hInst) UnregisterClassW(L"UnrealWindow", hInst);
                }
            } hwndGuard{ hMockGame, wc.hInstance, ms };
            CHECK(hMockGame != nullptr, "Case 11F (7) failed to create mock UnrealWindow");
            SetWindowLongPtrW(hMockGame, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&saveWinPos));
            SetWindowLongPtrW(hMockGame, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(fnWndProc));

            auto runHdrWindowedPosCheck = [&](LONG wantX, LONG wantY, const wchar_t* mp4Name, const char* tag) -> bool {
                ms->mockGameHwnd              = hMockGame;
                ms->cvarPriorityBlockedWrites = 0;
                ms->gusHdrDisplayEnabled      = true;
                ms->screenResX                = 1920;
                ms->screenResY                = 1080;
                ms->fullscreenMode            = 0;
                ms->preferredFullscreenMode   = 0;
                ms->liveViewportW             = 1920;
                ms->liveViewportH             = 1080;
                ms->liveViewportMode          = 0;
                host.setCvar(L"r.HDR.EnableHDROutput", 1.0, true);
                host.setCvar(L"r.FullScreenMode", 0.0, true);
                host.setCvar(L"r.VSync", 0.0, true);
                host.applyGameMenu(true, 60.0f);
                host.execConsoleCmd(L"r.SetRes 1280x720w");
                SetWindowPos(hMockGame, nullptr, wantX, wantY, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                RECT rcPre{};
                CHECK(GetWindowRect(hMockGame, &rcPre) && rcPre.left == wantX && rcPre.top == wantY,
                      (std::string(tag) + " initial window placement failed").c_str());
                CHECK(std::strcmp(ms->lastResCmdExecuted, "r.SetRes 1280x720w") == 0,
                      (std::string(tag) + " HDR windowed setup failed").c_str());

                saveWinPos.savedCount = 0;
                CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(mp4Name) +
                    "\",\"engine_capture_options\":{\"vsync\":0}}"), "\"state\":\"starting\""),
                    (std::string(tag) + " HDR vsync start failed").c_str());
                tick();
                RECT rcRec{};
                CHECK(std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01, (std::string(tag) + " HDR vsync=0 not applied").c_str());
                CHECK(std::strcmp(ms->lastResCmdExecuted, "r.SetRes 1280x720w") == 0 &&
                      ms->screenResX == 1920 && ms->screenResY == 1080 && ms->fullscreenMode == 0 && ms->liveViewportMode == 2,
                      (std::string(tag) + " HDR ApplyNonResolutionSettings altered windowed mode or menu res: " + std::string(ms->lastResCmdExecuted)).c_str());
                CHECK(GetWindowRect(hMockGame, &rcRec) && rcRec.left == wantX && rcRec.top == wantY,
                      (std::string(tag) + " HDR VSync start moved game window to (" +
                       std::to_string(rcRec.left) + "," + std::to_string(rcRec.top) + ")!").c_str());
                CHECK(saveWinPos.savedCount > 0 &&
                      saveWinPos.savedResX == 1920 && saveWinPos.savedResY == 1080 &&
                      saveWinPos.savedFsMode == 0 && saveWinPos.savedPrefFs == 0 &&
                      saveWinPos.savedWinX == wantX && saveWinPos.savedWinY == wantY,
                      (std::string(tag) + " -SAVEWINPOS=1 start SaveConfig persisted temp menu fields: " +
                       std::to_string(saveWinPos.savedResX) + "x" + std::to_string(saveWinPos.savedResY) +
                       " mode=" + std::to_string(saveWinPos.savedFsMode)).c_str());
                tick();
                CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""),
                      (std::string(tag) + " HDR vsync did not reach recording").c_str());
                CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
                tick();
                RECT rcPost{};
                CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01 && ms->gusVSyncEnabled,
                      (std::string(tag) + " HDR vsync=1 not restored").c_str());
                CHECK(std::strcmp(ms->lastResCmdExecuted, "r.SetRes 1280x720w") == 0 &&
                      ms->screenResX == 1920 && ms->screenResY == 1080 && ms->fullscreenMode == 0 && ms->liveViewportMode == 2,
                      (std::string(tag) + " HDR restore altered windowed mode or menu res: " + std::string(ms->lastResCmdExecuted)).c_str());
                CHECK(GetWindowRect(hMockGame, &rcPost) && rcPost.left == wantX && rcPost.top == wantY,
                      (std::string(tag) + " HDR VSync stop moved game window to (" +
                       std::to_string(rcPost.left) + "," + std::to_string(rcPost.top) + ")!").c_str());
                CHECK(saveWinPos.savedResX == 1920 && saveWinPos.savedResY == 1080 &&
                      saveWinPos.savedFsMode == 0 && saveWinPos.savedPrefFs == 0 &&
                      saveWinPos.savedVSync &&
                      saveWinPos.savedWinX == wantX && saveWinPos.savedWinY == wantY,
                      (std::string(tag) + " -SAVEWINPOS=1 stop SaveConfig persisted temp menu fields: " +
                       std::to_string(saveWinPos.savedResX) + "x" + std::to_string(saveWinPos.savedResY) +
                       " mode=" + std::to_string(saveWinPos.savedFsMode) +
                       " vsync=" + std::to_string(saveWinPos.savedVSync ? 1 : 0)).c_str());
                host.applyGameMenu(false, 60.0f);
                CHECK(ms->cvarPriorityBlockedWrites == 0 && std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01,
                      (std::string(tag) + " HDR windowed post-stop game menu VSync toggle was blocked by SetByConsole!").c_str());
                return true;
            };

            if (!runHdrWindowedPosCheck(123, 87, L"case11f_hdr_windowed_vsync.mp4", "Case 11F (7a off-center)")) return false;
            if (!runHdrWindowedPosCheck(320, 180, L"case11f_hdr_windowed_centered_vsync.mp4", "Case 11F (7b centered)")) return false;
        }

        // 8) SDR + menu `FrameRateLimit=60` + console `t.MaxFPS 30` + `{"vsync":0}` ONLY ->
        //    `ApplyNonResolutionSettings()` MUST NOT overwrite runtime `t.MaxFPS=30` with menu `60`!
        ms->cvarPriorityBlockedWrites = 0;
        ms->gusHdrDisplayEnabled      = false;
        host.setCvar(L"r.HDR.EnableHDROutput", 0.0, true);
        host.setCvar(L"r.VSync", 0.0, true);
        host.setCvar(L"t.MaxFPS", 0.0, true);
        host.applyGameMenu(true, 60.0f);
        host.execConsoleCmd(L"t.MaxFPS 30");
        CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 30.0) < 0.01 && std::fabs(ms->gusFrameRateLimit - 60.0f) < 0.01f,
              "Case 11F (8) precondition failed");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11f_vsync_keep_maxfps.mp4") +
            "\",\"engine_capture_options\":{\"vsync\":0}}"), "\"state\":\"starting\""), "Case 11F (8) start failed");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01 &&
              std::fabs(host.CvarOr(L"t.MaxFPS") - 30.0) < 0.01 &&
              std::fabs(ms->gusFrameRateLimit - 60.0f) < 0.01f,
              "Case 11F (8) VSync-only ApplyNonResolutionSettings clobbered runtime t.MaxFPS=30 or menu FrameRateLimit=60!");
        tick();
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 11F (8) did not reach recording");
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01 &&
              std::fabs(host.CvarOr(L"t.MaxFPS") - 30.0) < 0.01 &&
              std::fabs(ms->gusFrameRateLimit - 60.0f) < 0.01f,
              "Case 11F (8) VSync-only restore clobbered runtime t.MaxFPS=30 or menu FrameRateLimit=60!");
        host.applyGameMenu(false, 75.0f);
        CHECK(ms->cvarPriorityBlockedWrites == 0 &&
              std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01 &&
              std::fabs(host.CvarOr(L"t.MaxFPS") - 75.0) < 0.01,
              "Case 11F (8) post-stop menu toggle failed!");

        // 9) HDR Exclusive Fullscreen (`1920x1080f`) + `{"vsync":0, "res_cmd":"r.SetRes 1280x720w"}` ->
        //    On stop, MUST restore `1920x1080f`, `r.VSync=1`, AND `gusVSyncEnabled==true` (menu value preserved)!
        ms->cvarPriorityBlockedWrites = 0;
        ms->gusHdrDisplayEnabled      = true;
        ms->fullscreenMode            = 0;
        host.setCvar(L"r.HDR.EnableHDROutput", 1.0, true);
        host.setCvar(L"r.VSync", 0.0, true);
        host.applyGameMenu(true, 60.0f);
        host.execConsoleCmd(L"r.SetRes 1920x1080f");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11f_hdr_fs_to_win.mp4") +
            "\",\"engine_capture_options\":{\"vsync\":0,\"res_cmd\":\"r.SetRes 1280x720w\"}}"), "\"state\":\"starting\""),
            "Case 11F (9) start failed");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01 &&
              std::strcmp(ms->lastResCmdExecuted, "r.SetRes 1280x720w") == 0,
              "Case 11F (9) apply failed");
        tick();
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        tick();
        CHECK(std::strcmp(ms->lastResCmdExecuted, "r.SetRes 1920x1080f") == 0 &&
              std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01 &&
              ms->gusVSyncEnabled,
              "Case 11F (9) HDR FS->Windowed stop did not restore 1920x1080f, r.VSync=1, and menu gusVSyncEnabled=true!");
        host.applyGameMenu(false, 60.0f);
        CHECK(ms->cvarPriorityBlockedWrites == 0 && std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01,
              "Case 11F (9) post-stop game menu VSync toggle was blocked!");

        // 10) SDR + menu Scalability=3 (`gusResolutionQuality=100`, all 10 `gusScalabilityLevels=3`) +
        //     console `Scalability 1` (live `sg.*Quality=1`, `sg.ResolutionQuality=71`) + `{"vsync":0}` ONLY ->
        //     `ApplyNonResolutionSettings()` MUST keep all 11 live `sg.*` CVars at level 1 (`71.0`) during & after recording,
        //     preserve cached menu `3` (`100.0`), AND leave `sg.*` priority unlocked for subsequent `Scalability 2`!
        ms->cvarPriorityBlockedWrites = 0;
        ms->gusHdrDisplayEnabled      = false;
        ms->fullscreenMode            = 2;
        ms->gusResolutionQuality      = 100.0f;
        for (int i = 0; i < 10; ++i) ms->gusScalabilityLevels[i] = 3;
        host.setCvar(L"r.HDR.EnableHDROutput", 0.0, true);
        host.setCvar(L"r.VSync", 0.0, true);
        host.applyGameMenu(true, 60.0f);
        host.execConsoleCmd(L"Scalability 1");
        static constexpr const wchar_t* kSgCheckCvars[10] = {
            L"sg.ViewDistanceQuality", L"sg.AntiAliasingQuality", L"sg.ShadowQuality",
            L"sg.GlobalIlluminationQuality", L"sg.ReflectionQuality", L"sg.PostProcessQuality",
            L"sg.TextureQuality", L"sg.EffectsQuality", L"sg.FoliageQuality", L"sg.ShadingQuality"
        };
        auto checkAllSg = [&](double expectLevel, double expectResQ, int expectMenuLvl, float expectMenuResQ, const char* tag) -> bool {
            if (std::fabs(host.CvarOr(L"sg.ResolutionQuality") - expectResQ) > 0.01 ||
                std::fabs(ms->gusResolutionQuality - expectMenuResQ) > 0.01f)
            {
                std::printf("  %s: sg.ResolutionQuality=%.2f gus=%.2f\n", tag, host.CvarOr(L"sg.ResolutionQuality"), ms->gusResolutionQuality);
                return false;
            }
            for (int i = 0; i < 10; ++i) {
                if (std::fabs(host.CvarOr(kSgCheckCvars[i]) - expectLevel) > 0.01 ||
                    ms->gusScalabilityLevels[i] != expectMenuLvl)
                {
                    std::printf("  %s: sg[%d]=%.2f gus=%d\n", tag, i, host.CvarOr(kSgCheckCvars[i]), ms->gusScalabilityLevels[i]);
                    return false;
                }
            }
            return true;
        };
        CHECK(checkAllSg(1.0, 71.0, 3, 100.0f, "Case 11F (10) pre"), "Case 11F (10) Scalability 1 setup failed");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11f_vsync_keep_scalability.mp4") +
            "\",\"engine_capture_options\":{\"vsync\":0}}"), "\"state\":\"starting\""), "Case 11F (10) start failed");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01, "Case 11F (10) vsync=0 not applied");
        CHECK(checkAllSg(1.0, 71.0, 3, 100.0f, "Case 11F (10) rec"),
              "Case 11F (10) VSync-only ApplyNonResolutionSettings overwrote live Scalability 1 or menu cache 3!");
        tick();
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 11F (10) did not reach recording");
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        tick();
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01, "Case 11F (10) vsync=1 not restored");
        CHECK(checkAllSg(1.0, 71.0, 3, 100.0f, "Case 11F (10) post"),
              "Case 11F (10) VSync-only stop overwrote live Scalability 1 or menu cache 3!");
        host.execConsoleCmd(L"Scalability 2");
        host.applyGameMenu(false, 60.0f);
        CHECK(ms->cvarPriorityBlockedWrites == 0 &&
              std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01 &&
              checkAllSg(2.0, 85.0, 3, 100.0f, "Case 11F (10) post-change"),
              "Case 11F (10) post-stop Scalability 2 or menu VSync toggle failed!");

        // 11) HDR Borderless (`r.SetRes 1920x1080wf`) + `{"vsync":0}` ONLY ->
        //     MUST keep borderless `1920x1080wf` AND preserve live `r.FullScreenMode` (`0` in D3D11 HDR, AND `1` when
        //     initially `1` at `SetByGameSetting`) without altering `PreferredFullscreenMode` or locking menu toggles!
        auto runHdrBorderlessFsCvarCheck = [&](double initFsModeCvar, const wchar_t* mp4Name, const char* tag) -> bool {
            ms->cvarPriorityBlockedWrites = 0;
            ms->gusHdrDisplayEnabled      = true;
            ms->screenResX                = 1920;
            ms->screenResY                = 1080;
            ms->fullscreenMode            = 0;
            ms->preferredFullscreenMode   = static_cast<int32_t>(std::llround(initFsModeCvar));
            host.setCvar(L"r.HDR.EnableHDROutput", 1.0, true);
            host.setCvar(L"r.FullScreenMode", initFsModeCvar, true);
            host.setCvar(L"r.VSync", 0.0, true);
            host.applyGameMenu(true, 60.0f);
            host.execConsoleCmd(L"r.SetRes 1920x1080wf");
            CHECK(std::strcmp(ms->lastResCmdExecuted, "r.SetRes 1920x1080wf") == 0 &&
                  std::fabs(host.CvarOr(L"r.FullScreenMode") - initFsModeCvar) < 0.01,
                  (std::string(tag) + " precondition failed").c_str());
            CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(mp4Name) +
                "\",\"engine_capture_options\":{\"vsync\":0}}"), "\"state\":\"starting\""),
                (std::string(tag) + " start failed").c_str());
            tick();
            CHECK(std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01 &&
                  std::strcmp(ms->lastResCmdExecuted, "r.SetRes 1920x1080wf") == 0 &&
                  std::fabs(host.CvarOr(L"r.FullScreenMode") - initFsModeCvar) < 0.01 &&
                  ms->preferredFullscreenMode == static_cast<int32_t>(std::llround(initFsModeCvar)) &&
                  ms->fullscreenMode == 0,
                  (std::string(tag) + " start mutated r.FullScreenMode=" +
                   std::to_string(host.CvarOr(L"r.FullScreenMode")) + " or mode=" + std::string(ms->lastResCmdExecuted)).c_str());
            tick();
            CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""),
                  (std::string(tag) + " did not reach recording").c_str());
            CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
            tick();
            CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01 &&
                  std::strcmp(ms->lastResCmdExecuted, "r.SetRes 1920x1080wf") == 0 &&
                  std::fabs(host.CvarOr(L"r.FullScreenMode") - initFsModeCvar) < 0.01 &&
                  ms->preferredFullscreenMode == static_cast<int32_t>(std::llround(initFsModeCvar)) &&
                  ms->fullscreenMode == 0,
                  (std::string(tag) + " stop mutated r.FullScreenMode=" +
                   std::to_string(host.CvarOr(L"r.FullScreenMode")) + " or mode=" + std::string(ms->lastResCmdExecuted)).c_str());
            host.applyGameMenu(false, 60.0f);
            CHECK(ms->cvarPriorityBlockedWrites == 0 && std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01,
                  (std::string(tag) + " post-stop menu VSync toggle blocked!").c_str());
            return true;
        };
        if (!runHdrBorderlessFsCvarCheck(0.0, L"case11f_hdr_borderless_fsmode0.mp4", "Case 11F (11a r.FullScreenMode=0)")) return false;
        if (!runHdrBorderlessFsCvarCheck(1.0, L"case11f_hdr_borderless_fsmode1.mp4", "Case 11F (11b r.FullScreenMode=1)")) return false;

        ms->gusHdrDisplayEnabled = false;
        ms->fullscreenMode       = 2;
        host.setCvar(L"r.HDR.EnableHDROutput", 0.0, true);
        host.execConsoleCmd(L"r.SetRes ");
    }

    // The production bridge must change the live viewport while preserving a
    // different, uncommitted menu mode. IntPoint X/Y offsets are still swapped.
    std::printf("[TEST] Case 11G: retail console allowlist + live DLL reflected resolution and menu rollback\n");
    host.setCvar(L"mock.RetailAllowlist", 1, true);
    host.setCvar(L"r.Lumen.Reflections.DownsampleFactor", 4, true);
    ms->currentWorldDt = 1.0 / 60.0;
    ms->screenResX = 1600;
    ms->screenResY = 900;
    ms->fullscreenMode = 0;
    ms->preferredFullscreenMode = 0;
    ms->gusResolutionQuality = 75.0f;
    host.execConsoleCmd(L"r.SetRes 2560x1600wf");
    const int nonResCalls = ms->gusApplyNonResCalls;
    auto menuIntact = [&]() {
        return ms->screenResX == 1600 && ms->screenResY == 900 && ms->fullscreenMode == 0 &&
               ms->preferredFullscreenMode == 0 && ms->gusResolutionQuality == 75.0f;
    };
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11g_resolution.mp4") +
        "\",\"engine_capture_options\":{\"res_cmd\":\"r.SetRes 1920x1080w\"}}"), "\"state\":\"starting\""),
        "11G resolution start");
    tick();
    CHECK(ms->liveViewportW == 1920 && ms->liveViewportH == 1080 && ms->liveViewportMode == 2 && menuIntact(),
          "11G reflected windowed apply or menu rollback failed");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(ms->liveViewportW == 2560 && ms->liveViewportH == 1600 && ms->liveViewportMode == 1 && menuIntact(),
          "11G did not restore live borderless mode independently of the menu");
    CHECK(host.CvarOr(L"mock.DroppedRes") == 2 && host.CvarOr(L"mock.AppliedResolution") == 2 &&
          host.CvarOr(L"mock.CheckedOverrides", 0) == 0 && ms->gusApplyNonResCalls == nonResCalls,
          "11G must use ApplyResolutionSettings(false) once per change");
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11g_profile.mp4") +
        "\",\"engine_capture_options\":{\"profile\":\"master_4k_native\",\"fixed_fps\":60,\"set_res_4k\":false}}"),
        "\"state\":\"starting\""), "11G profile start");
    tick();
    tick();
    const std::string retailStatus = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(retailStatus, "\"state\":\"recording\""), retailStatus.c_str());
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(host.CvarOr(L"mock.DroppedLumen") == 1 && host.CvarOr(L"r.Lumen.Reflections.DownsampleFactor") == 4 &&
          host.CvarOr(L"mock.DroppedRes") == 2, "11G should not restore an unchanged optional CVar or resize");
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4(L"case11g_inherit.mp4") +
        "\",\"engine_capture_options\":{\"res_cmd\":\"1920x1080\"}}"), "\"state\":\"starting\""),
        "11G bare resolution start");
    tick();
    CHECK(ms->liveViewportW == 1920 && ms->liveViewportH == 1080 && ms->liveViewportMode == 1 && menuIntact(),
          "11G bare resolution must inherit the live borderless mode over the fullscreen menu");
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    tick();
    CHECK(ms->liveViewportW == 2560 && ms->liveViewportH == 1600 && ms->liveViewportMode == 1 && menuIntact() &&
          host.CvarOr(L"mock.DroppedRes") == 4 && host.CvarOr(L"mock.AppliedResolution") == 4,
          "11G bare resolution must try the console before reflection on apply and restore");
    host.setCvar(L"mock.RetailAllowlist", 0, false);

    host.uninstallMod(mod);
    CHECK(ms->activeCallbackCount == 0 && ms->baseDtorCalls == 1, "Final uninstall_mod cleanup failed");
    return true;
}

// --- Part A1b: Case 4B (`ProcessEventPre`-only stationary first-sample anchor for BOTH EngineFrame & WorldTime) ---

bool TestCase4B_ProcessEventStationaryAnchor(const std::filesystem::path& binDir, const std::filesystem::path& mainDll) {
    std::printf("[TEST] Case 4B: ProcessEventPre-only stationary first sample anchors baseline (EngineFrame & WorldTime)\n");
    MockHostBindings host;
    CHECK(host.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll");

    // 1. EngineFrame (`GetFrameCount`): 1st sample anchors -> 0 delta; 2nd stationary -> 0 delta; 3rd advance -> +1!
    {
        host.resetState();
        auto* ms = host.getState();
        ms->hasGetFrameCount = true;
        ms->frameCount       = 500;
        void* mod = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod != nullptr, "4B EngineFrame start_mod failed");
        host.fireUnrealInit(mod);
        HMODULE hMod = host.getModHandle();
        const uint64_t t0 = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
        host.pumpProcessEvent();
        CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == t0,
              "4B EngineFrame 1st stationary sample must NOT increment game_ticks!");
        host.pumpProcessEvent();
        CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == t0,
              "4B EngineFrame repeated stationary sample must NOT increment game_ticks!");
        ms->frameCount = 501;
        host.pumpProcessEvent();
        CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == t0 + 1,
              "4B EngineFrame 1st genuine advance must increment game_ticks by +1!");
        host.uninstallMod(mod);
    }

    // 2. WorldTime (`GetRealTimeSeconds`): 1st sample anchors -> 0 delta; 2nd stationary -> 0 delta; 3rd advance -> +1!
    {
        host.resetState();
        auto* ms = host.getState();
        ms->hasGetFrameCount      = false;
        ms->hasGetRealTimeSeconds = true;
        ms->realTimeSeconds       = 20.0;
        void* mod = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod != nullptr, "4B WorldTime start_mod failed");
        host.fireUnrealInit(mod);
        HMODULE hMod = host.getModHandle();
        const uint64_t t0 = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
        host.pumpProcessEvent();
        CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == t0,
              "4B WorldTime 1st stationary sample must NOT increment game_ticks!");
        host.pumpProcessEvent();
        CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == t0,
              "4B WorldTime repeated stationary sample must NOT increment game_ticks!");
        ms->realTimeSeconds = 20.016667;
        host.pumpProcessEvent();
        CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == t0 + 1,
              "4B WorldTime 1st genuine advance must increment game_ticks by +1!");
        host.uninstallMod(mod);
    }
    return true;
}

bool TestCase12C_ConcurrentUnregisterAndAntiDeadlock(const std::filesystem::path& binDir, const std::filesystem::path& mainDll, const std::filesystem::path& workDir) {
    std::printf("[TEST] Case 12C: Concurrent blocking UnregisterCallback, unload RPC sealing, in-callback self-uninstall & quarantine\n");
    MockHostBindings host;
    CHECK(host.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll");
    host.resetState();

    // 1. 12 rounds of concurrent blocking UnregisterCallback + unloading RPC sealing (`"mod_unloading"`)
    for (int round = 0; round < 12; ++round) {
        void* mod = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod != nullptr, "start_mod failed in race round");
        host.fireUnrealInit(mod);
        HMODULE hMod = host.getModHandle();

        if (round == 0) {
            // Verify concurrent `start` & `audio_start` are rejected with `"mod_unloading"` during uninstall!
            host.getState()->callbackHoldMs = 40;
            std::atomic<bool> pumpEntered{ false };
            std::thread slowPump([&]() {
                pumpEntered.store(true, std::memory_order_release);
                host.pumpEngineTick(1.0f / 60.0f);
            });
            while (!pumpEntered.load(std::memory_order_acquire)) Sleep(1);
            Sleep(5);
            std::thread uninstaller([&]() { host.uninstallMod(mod); });
            Sleep(10);
            std::string sealedStart = CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"sealed.mp4") + "\"}");
            std::string sealedAud   = CmdJson(hMod, "{\"op\":\"audio_start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"sealed.wav") + "\"}");
            uninstaller.join();
            slowPump.join();
            host.getState()->callbackHoldMs = 0;
            CHECK(Contains(sealedStart, "mod_unloading"), ("Expected mod_unloading on start, got: " + sealedStart).c_str());
            CHECK(Contains(sealedAud, "mod_unloading"), ("Expected mod_unloading on audio_start, got: " + sealedAud).c_str());
            CHECK(!host.getState()->selfDeadlockDetected && host.getState()->activeCallbackCount == 0, "Race round 0 failed");
            continue;
        }

        std::atomic<bool> stopPump{ false };
        std::thread pumper([&]() {
            while (!stopPump.load(std::memory_order_relaxed)) {
                host.pumpEngineTick(1.0f / 60.0f);
                host.pumpViewportTick(1.0f / 60.0f);
                host.pumpProcessEvent();
            }
        });
        Sleep(2);
        host.uninstallMod(mod);
        stopPump.store(true, std::memory_order_release);
        pumper.join();
        CHECK(!host.getState()->selfDeadlockDetected, "Self-deadlock detected during cross-thread uninstall!");
        CHECK(host.getState()->activeCallbackCount == 0, "Leaked callback after concurrent uninstall_mod!");
    }

    // 2. Synchronous `uninstall_mod` triggered FROM INSIDE an executing UE4SS GameThread callback stack!
    {
        host.resetState();
        auto* ms = host.getState();
        ms->fixedFrameRate = 37.0f;
        ms->bUseFixedFrameRate = false;
        ms->currentWorldDt = 1.0 / 48.0;
        void* mod = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod != nullptr, "Self-uninstall start_mod failed");
        host.fireUnrealInit(mod);
        HMODULE hMod = host.getModHandle();

        using PFN_WaitDeferred = int(__cdecl*)(uint32_t);
        auto fnWaitDef = reinterpret_cast<PFN_WaitDeferred>(GetProcAddress(hMod, "uecap_wait_deferred_teardowns_for_test"));
        CHECK(fnWaitDef != nullptr, "Missing uecap_wait_deferred_teardowns_for_test export");

        // Apply FixedFrameRate=48 first so unload MUST restore it synchronously on GT!
        CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"self_un.mp4") + "\",\"fixed_fps\":48}");
        host.pumpEngineTick(1.0f / 60.0f);
        CHECK(ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 48.0f) < 0.01f, "Pre-self-uninstall apply failed");

        // Arm self-uninstall inside the next reflection call executed FROM INSIDE `DispatchModEngineTick`!
        ms->selfUninstallModOnNextReflectionCall = mod;
        host.pumpEngineTick(1.0f / 60.0f);
        CHECK(!ms->selfUninstallModOnNextReflectionCall, "12C-2 did not reach the in-callback uninstall hook");
        CHECK(!ms->selfDeadlockDetected, "In-callback self-uninstall triggered UnregisterCallback self-deadlock!");
        CHECK(fnWaitDef(5000) == 1, "Deferred teardown thread did not complete within 5000ms!");
        CHECK(ms->activeCallbackCount == 0, "Deferred teardown did not unregister all callbacks!");
        CHECK(ms->baseDtorCalls == 1, "Deferred teardown did not invoke base dtor!");
        CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f,
              "In-callback self-uninstall must restore FixedFrameRate synchronously on GT!");
    }

    // 3. Host `UnregisterCallback` returns `false` -> runtime is quarantined safely (zero UAF even if host keeps firing!)
    {
        host.resetState();
        auto* ms = host.getState();
        void* mod = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod != nullptr, "Quarantine start_mod failed");
        host.fireUnrealInit(mod);
        HMODULE hMod = host.getModHandle();

        using PFN_GetQ = uint32_t(__cdecl*)();
        auto fnGetQ = reinterpret_cast<PFN_GetQ>(GetProcAddress(hMod, "uecap_get_quarantined_runtime_count_for_test"));
        CHECK(fnGetQ != nullptr, "Missing uecap_get_quarantined_runtime_count_for_test export");
        const uint32_t qBefore = fnGetQ();

        ms->failUnregisterCallback = true;
        host.uninstallMod(mod);
        CHECK(fnGetQ() == qBefore + 1, "Failed UnregisterCallback must quarantine ModBridgeRuntime!");
        // Host still has 3 callbacks registered and keeps firing them -> sealed gate must no-op with 0 UAF!
        for (int i = 0; i < 5; ++i) {
            host.pumpEngineTick(1.0f / 60.0f);
            host.pumpViewportTick(1.0f / 60.0f);
            host.pumpProcessEvent();
        }
        ms->failUnregisterCallback = false;
        host.resetState();

        // Subsequent clean reload works normally!
        void* mod2 = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod2 != nullptr, "Reload after quarantine failed");
        host.fireUnrealInit(mod2);
        host.uninstallMod(mod2);
        CHECK(host.getState()->activeCallbackCount == 0, "Post-quarantine reload uninstall failed");
    }

    // A no-baseline restore enters the authoritative reflection path without creating a capture.
    auto pumpOverlap = [&](bool authoritative) {
        if (authoritative) host.pumpEngineTick(1.0f / 60.0f);
        else host.pumpProcessEvent();
    };
    // 4. Round-3 P0 #2: Hot-reload `start_mod()` invoked IMMEDIATELY while old in-callback deferred teardown
    //    is STILL draining (`unregisterDelayMs = 80ms`) -> MUST serialize behind old teardown so old teardown
    //    NEVER detaches new reflection or resets new bridge_level to 0!
    for (bool authoritative : {false, true}) {
        host.resetState();
        auto* ms = host.getState();
        ms->ue4ssInitialized = true; // Hot-reload activates Level 2 immediately inside start_mod
        void* modOld = host.loadAndStartMod(mainDll.c_str());
        CHECK(modOld != nullptr, "Overlap test initial start_mod failed");
        HMODULE hMod = host.getModHandle();
        CHECK(ms->activeCallbackCount == 3, "Overlap test expected 3 active callbacks");

        ms->unregisterDelayMs = 80; // 3 callbacks * 80ms = ~240ms in-flight deferred teardown window!
        if (authoritative) {
            CHECK(Contains(CmdJson(hMod, R"({"op":"restore_engine"})"), "queued_restore"), "Failed to arm GT work");
        }
        ms->selfUninstallModOnNextReflectionCall = modOld;
        pumpOverlap(authoritative);
        CHECK(!ms->selfDeadlockDetected, "Overlap test self-uninstall deadlocked!");

        // Immediately launch new `start_mod()` on another thread WITHOUT waiting for deferred teardown first!
        void* modNew = nullptr;
        std::thread reloader([&]() {
            modNew = host.loadAndStartMod(mainDll.c_str());
        });
        reloader.join();
        ms->unregisterDelayMs = 0;

        CHECK(modNew != nullptr, "Serialized hot-reload start_mod during deferred teardown failed!");
        // Give extra settle time to prove no stale deferred teardown can clobber `modNew` afterwards!
        Sleep(100);
        std::string stNew = CmdJson(hMod, R"({"op":"status"})");
        CHECK(Contains(stNew, "\"bridge_level\":2") && Contains(stNew, "\"bridge_active\":true"),
              ("Old deferred teardown clobbered new Mod bridge: " + stNew).c_str());
        CHECK(ms->activeCallbackCount == 3, "New Mod callbacks were unexpectedly unregistered by old teardown!");

        // Verify new Mod's reflection actually works end-to-end on GT ticks!
        ms->currentWorldDt = 1.0 / 50.0;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"overlap_ok.mp4") +
            "\",\"fixed_fps\":50}"), "\"state\":\"starting\""), "New Mod start after serialized reload failed");
        host.pumpEngineTick(1.0f / 60.0f);
        host.pumpEngineTick(1.0f / 60.0f);
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""),
              "New Mod GT handshake failed after serialized hot-reload!");
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        host.pumpEngineTick(1.0f / 60.0f);
        host.uninstallMod(modNew);
        CHECK(ms->activeCallbackCount == 0, "Final overlap test uninstall failed");
    }

    // 5. Round-4 P0 #2: In-callback uninstall when deferred teardown `CreateThread` FAILS -> MUST preserve startup
    //    barrier while old GT callback is STILL on the stack (refusing concurrent `start_mod`), and ONLY allow
    //    reload after the old GT callback exits (draining the fallback teardown cleanly on the non-callback thread)!
    for (bool authoritative : {false, true}) {
        host.resetState();
        auto* ms = host.getState();
        ms->ue4ssInitialized = true;
        void* modOld = host.loadAndStartMod(mainDll.c_str());
        CHECK(modOld != nullptr, "CreateThread-fail barrier test initial start_mod failed");
        HMODULE hMod = host.getModHandle();
        CHECK(ms->activeCallbackCount == 3, "Expected 3 active callbacks");

        using PFN_SetFailThread = void(__cdecl*)(int);
        using PFN_SetWaitMs     = void(__cdecl*)(uint32_t);
        auto fnFailThread = reinterpret_cast<PFN_SetFailThread>(GetProcAddress(hMod, "uecap_set_fail_deferred_teardown_thread_for_test"));
        auto fnSetWaitMs  = reinterpret_cast<PFN_SetWaitMs>(GetProcAddress(hMod, "uecap_set_teardown_wait_timeout_ms_for_test"));
        CHECK(fnFailThread && fnSetWaitMs, "Missing teardown fault-injection exports");

        HANDLE hEnteredHold = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hReleaseHold = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(hEnteredHold && hReleaseHold, "CreateEventW failed");

        ms->callbackEnteredHoldEvt               = hEnteredHold;
        ms->holdCallbackExitEvt                  = hReleaseHold;
        if (authoritative) {
            CHECK(Contains(CmdJson(hMod, R"({"op":"restore_engine"})"), "queued_restore"), "Failed to arm GT work");
        }
        ms->selfUninstallModOnNextReflectionCall = modOld;
        fnFailThread(1);

        // Launch GT callback on a thread so it stays paused on the callback stack AFTER `uninstall_mod` returns!
        std::thread gtThread([&]() {
            pumpOverlap(authoritative);
        });
        CHECK(WaitForSingleObject(hEnteredHold, 3000) == WAIT_OBJECT_0,
              "GT thread did not reach post-uninstall callback hold point!");

        // While old GT callback is STILL on the stack with `CreateThread` failed, a short-wait `start_mod` MUST fail closed!
        fnSetWaitMs(80);
        void* refusedMod = host.loadAndStartMod(mainDll.c_str());
        CHECK(refusedMod == nullptr,
              "Concurrent start_mod MUST be refused while old GT callback is still on the stack after CreateThread failure!");

        // Now start a waiting reloader thread with a 5s budget; verify it stays blocked until old GT callback exits!
        fnSetWaitMs(5000);
        std::atomic<bool> reloadDone{ false };
        void* modNew = nullptr;
        std::thread reloader([&]() {
            modNew = host.loadAndStartMod(mainDll.c_str());
            reloadDone.store(true, std::memory_order_release);
        });
        Sleep(40);
        CHECK(!reloadDone.load(std::memory_order_acquire),
              "Reloader bypassed startup barrier before old GT callback unwound!");

        // Release the old GT callback -> `~ScopedGtCallback()` drops inFlight to 0 and wakes reloader to drain & start!
        SetEvent(hReleaseHold);
        gtThread.join();
        reloader.join();

        ms->callbackEnteredHoldEvt = nullptr;
        ms->holdCallbackExitEvt    = nullptr;
        CloseHandle(hEnteredHold);
        CloseHandle(hReleaseHold);
        fnSetWaitMs(8000);

        CHECK(modNew != nullptr, "Hot-reload start_mod did not recover after old GT callback unwound!");
        CHECK(ms->baseDtorCalls >= 1, "Fallback teardown did not finalize old Mod base dtor!");
        std::string stNew = CmdJson(hMod, R"({"op":"status"})");
        CHECK(Contains(stNew, "\"bridge_level\":2") && Contains(stNew, "\"bridge_active\":true"),
              ("Unexpected post-fallback-teardown bridge state: " + stNew).c_str());
        CHECK(ms->activeCallbackCount == 3, "Expected exactly 3 active callbacks for modNew");
        host.uninstallMod(modNew);
        CHECK(ms->activeCallbackCount == 0, "Final cleanup uninstall failed");
    }

    // 5b. Round-5 P0 #2: Host executor STILL blocked inside `UnregisterCallback` (`WaitForExecutorsToFinish`) AFTER
    //     UECapture `inFlight` dropped to 0 -> `WorkerThreadProc` takes ownership of `UnregisterCallback`, so
    //     `StartMod()` strictly honors `waitBudgetMs` (returns nullptr quickly, NEVER deadlocks!), keeps barrier
    //     held until real unregister completes, and succeeds cleanly once host executor exits!
    for (bool authoritative : {false, true}) {
        host.resetState();
        auto* ms = host.getState();
        ms->ue4ssInitialized = true;
        void* modOld = host.loadAndStartMod(mainDll.c_str());
        CHECK(modOld != nullptr, "Case 12C-5b initial start_mod failed");
        HMODULE hMod = host.getModHandle();
        CHECK(ms->activeCallbackCount == 3, "Expected 3 active callbacks in 12C-5b");

        using PFN_SetFailThread = void(__cdecl*)(int);
        using PFN_SetWaitMs     = void(__cdecl*)(uint32_t);
        auto fnFailThread = reinterpret_cast<PFN_SetFailThread>(GetProcAddress(hMod, "uecap_set_fail_deferred_teardown_thread_for_test"));
        auto fnSetWaitMs  = reinterpret_cast<PFN_SetWaitMs>(GetProcAddress(hMod, "uecap_set_teardown_wait_timeout_ms_for_test"));
        CHECK(fnFailThread && fnSetWaitMs, "Missing teardown exports in 12C-5b");

        HANDLE hUnregEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hUnregHold    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(hUnregEntered && hUnregHold, "CreateEventW failed in 12C-5b");

        ms->unregisterEnteredEvt                 = hUnregEntered;
        ms->holdUnregisterCallbackEvt            = hUnregHold;
        if (authoritative) {
            CHECK(Contains(CmdJson(hMod, R"({"op":"restore_engine"})"), "queued_restore"), "Failed to arm GT work");
        }
        ms->selfUninstallModOnNextReflectionCall = modOld;
        fnFailThread(1);

        // GT callback unwinds UECapture's `~ScopedGtCallback()` (`inFlight -> 0`) and wakes `WorkerThreadProc`;
        // `WorkerThreadProc` enters `UnregisterCallback()` and blocks on `hUnregHold` (simulating host WaitForExecutorsToFinish!).
        pumpOverlap(authoritative);
        CHECK(WaitForSingleObject(hUnregEntered, 3000) == WAIT_OBJECT_0,
              "12C-5b WorkerThreadProc did not take over UnregisterCallback after CreateThread failure!");

        // Concurrent `start_mod()` with 80ms budget MUST return nullptr within bounded time (NEVER block in UnregisterCallback!).
        fnSetWaitMs(80);
        const uint64_t t0 = GetTickCount64();
        void* refusedMod = host.loadAndStartMod(mainDll.c_str());
        const uint64_t elapsedMs = GetTickCount64() - t0;
        CHECK(refusedMod == nullptr, "12C-5b start_mod bypassed barrier while host UnregisterCallback was still running!");
        CHECK(elapsedMs < 1000, "12C-5b start_mod blocked in host UnregisterCallback instead of respecting waitBudgetMs!");

        // Release host executor -> WorkerThreadProc finishes unregister & releases barrier -> next start_mod succeeds!
        SetEvent(hUnregHold);
        fnSetWaitMs(5000);
        void* modNew = host.loadAndStartMod(mainDll.c_str());
        ms->unregisterEnteredEvt      = nullptr;
        ms->holdUnregisterCallbackEvt = nullptr;
        CloseHandle(hUnregEntered);
        CloseHandle(hUnregHold);
        fnSetWaitMs(8000);

        CHECK(modNew != nullptr, "12C-5b start_mod failed after host UnregisterCallback completed!");
        CHECK(ms->activeCallbackCount == 3, "12C-5b expected 3 active callbacks for modNew");
        host.uninstallMod(modNew);
        CHECK(ms->activeCallbackCount == 0, "12C-5b cleanup uninstall failed");
    }

    // 5c. Round-5 P0 #2: In-callback uninstall with `CreateThread` failure AND NO subsequent `start_mod()` or
    //     `uecap_wait_deferred_teardowns_for_test()` -> background `WorkerThreadProc` MUST automatically drain
    //     teardown, unregister host callbacks, invoke baseDtor, AND stop standalone `audio_start`!
    for (bool authoritative : {false, true}) {
        host.resetState();
        auto* ms = host.getState();
        ms->ue4ssInitialized = true;
        void* modOld = host.loadAndStartMod(mainDll.c_str());
        CHECK(modOld != nullptr, "Case 12C-5c initial start_mod failed");
        HMODULE hMod = host.getModHandle();

        using PFN_SetFailThread = void(__cdecl*)(int);
        auto fnFailThread = reinterpret_cast<PFN_SetFailThread>(GetProcAddress(hMod, "uecap_set_fail_deferred_teardown_thread_for_test"));
        CHECK(fnFailThread != nullptr, "Missing teardown export in 12C-5c");

        const std::string audResp = CmdJson(hMod,
            "{\"op\":\"audio_start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case12c_5c.wav") + "\",\"duration_sec\":60}");
        CHECK(Contains(audResp, "\"ok\":true"), ("12C-5c audio_start failed: " + audResp).c_str());
        std::string preAudSt = CmdJson(hMod, R"({"op":"audio_status"})");
        CHECK(Contains(preAudSt, "\"active\":true"), ("12C-5c audio_start did not become active: " + preAudSt).c_str());

        if (authoritative) {
            CHECK(Contains(CmdJson(hMod, R"({"op":"restore_engine"})"), "queued_restore"), "Failed to arm GT work");
        }
        ms->selfUninstallModOnNextReflectionCall = modOld;
        fnFailThread(1);
        pumpOverlap(authoritative);

        // Do NOT call `start_mod()` and do NOT call `uecap_wait_deferred_teardowns_for_test()`!
        bool autoDrained = false;
        std::string lastAudSt;
        for (int i = 0; i < 120; ++i) {
            Sleep(25);
            lastAudSt = CmdJson(hMod, R"({"op":"audio_status"})");
            if (ms->activeCallbackCount == 0 && ms->baseDtorCalls >= 1 && Contains(lastAudSt, "\"active\":false")) {
                autoDrained = true;
                break;
            }
        }
        CHECK(autoDrained,
              ("12C-5c fallback teardown & standalone audio_start were NOT auto-drained without reload! audio_status=" + lastAudSt).c_str());
    }
    return true;
}

// --- Part A2: Case 12H (Unload Preserves Unrestored Engine State + Refcounted RestoreIdleSignal Safety) ---

bool TestCase12H_UnloadRestorePreservationAndSignalSafety(const std::filesystem::path& binDir, const std::filesystem::path& mainDll, const std::filesystem::path& workDir) {
    std::printf("[TEST] Case 12H: Unload preserves unrestored engine baseline across hot-reload & refcounted RestoreIdleSignal\n");
    MockHostBindings host;
    CHECK(host.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll");
    host.resetState();
    auto* ms = host.getState();
    ms->fixedFrameRate     = 37.0f;
    ms->bUseFixedFrameRate = false;
    ms->currentWorldDt     = 1.0 / 48.0;
    ms->hasHud             = true;
    ms->bShowHUD           = true;
    host.setCvar(L"t.MaxFPS", 71.0, true);

    void* mod1 = host.loadAndStartMod(mainDll.c_str());
    CHECK(mod1 != nullptr, "12H start_mod 1 failed");
    host.fireUnrealInit(mod1);
    HMODULE hMod = host.getModHandle();

    // Apply overrides on GT tick 1
    CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case12h.mp4") +
        "\",\"engine_capture_options\":{\"fixed_fps\":48,\"cvars\":{\"t.MaxFPS\":48},\"hide_hud\":true}}");
    host.pumpEngineTick(1.0f / 60.0f);
    CHECK(ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 48.0f) < 0.01f, "12H apply FixedFrameRate failed");
    CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 48.0) < 0.01 && !ms->bShowHUD, "12H apply CVar/HUD failed");

    // Simulate nil UWorld during unload so CVar restore CANNOT execute synchronously -> MUST preserve in m_deferredRestore!
    ms->pcValid = false;
    ms->giValid = false;
    host.uninstallMod(mod1);
    std::string stMid = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(stMid, "\"engine_restore_pending\":true"),
          ("Expected engine_restore_pending:true after incomplete unload restore, got: " + stMid).c_str());
    CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 48.0) < 0.01, "t.MaxFPS unexpectedly changed while world was nil");

    // Hot-reload new Mod instance and bring live UWorld back -> preserved baseline MUST restore on first GT tick!
    ms->ue4ssInitialized = true;
    ms->pcValid = true;
    void* mod2 = host.loadAndStartMod(mainDll.c_str());
    CHECK(mod2 != nullptr, "12H hot-reload start_mod 2 failed");
    host.pumpEngineTick(1.0f / 60.0f);
    std::string stAfter = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(stAfter, "\"engine_restore_pending\":false"),
          ("Preserved restore did not drain after hot-reload: " + stAfter).c_str());
    CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f, "12H FixedFrameRate not restored");
    CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01 && ms->bShowHUD, "12H preserved CVar/HUD not restored after hot-reload!");
    host.uninstallMod(mod2);

    // Off-GT unload wait timeout + late GT signal on refcounted RestoreIdleSignal (0 raw HANDLE UAF!)
    {
        host.resetState();
        ms = host.getState();
        ms->fixedFrameRate = 37.0f;
        ms->bUseFixedFrameRate = false;
        host.setCvar(L"t.MaxFPS", 71.0, true);
        void* mod3 = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod3 != nullptr, "12H off-GT start_mod failed");
        host.fireUnrealInit(mod3);
        CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case12h_offgt.mp4") +
            "\",\"engine_capture_options\":{\"fixed_fps\":48,\"cvars\":{\"t.MaxFPS\":48}}}");
        host.pumpEngineTick(1.0f / 60.0f);
        // Uninstall from an off-GT thread while GT pumps 30ms later -> exercises ArmRestoreIdleSignal + SyncAtomicFlags SetEvent!
        std::thread offGtUninst([&]() { host.uninstallMod(mod3); });
        Sleep(30);
        host.pumpEngineTick(1.0f / 60.0f);
        offGtUninst.join();
        CHECK(!ms->bUseFixedFrameRate && std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01, "12H off-GT restore failed");
    }

    // 3. Round-4 P1 #5: Synchronous `uninstall_mod` fired FROM INSIDE `ExecuteConsoleCommand` WHILE GT is mid-loop
    //    iterating multiple CVars in `FlushDeferredRestore()` -> MUST NOT re-enter restore or invalidate CVar map iterator;
    //    outer GT op unwinds cleanly and restores ALL CVars + FixedFrameRate + HUD on outermost scope exit!
    {
        host.resetState();
        ms = host.getState();
        ms->fixedFrameRate     = 37.0f;
        ms->bUseFixedFrameRate = false;
        ms->currentWorldDt     = 1.0 / 48.0;
        ms->hasHud             = true;
        ms->bShowHUD           = true;
        host.setCvar(L"t.MaxFPS", 71.0, true);
        host.setCvar(L"r.VSync", 1.0, true);
        host.setCvar(L"r.ScreenPercentage", 100.0, true);

        void* mod4 = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod4 != nullptr, "12H reentrant-restore start_mod failed");
        host.fireUnrealInit(mod4);
        HMODULE hMod4 = host.getModHandle();

        using PFN_WaitDeferred = int(__cdecl*)(uint32_t);
        auto fnWaitDef = reinterpret_cast<PFN_WaitDeferred>(GetProcAddress(hMod4, "uecap_wait_deferred_teardowns_for_test"));
        CHECK(fnWaitDef != nullptr, "Missing uecap_wait_deferred_teardowns_for_test");

        CmdJson(hMod4, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case12h_reentrant.mp4") +
            "\",\"engine_capture_options\":{\"fixed_fps\":48,\"hide_hud\":true,\"cvars\":{\"t.MaxFPS\":48,\"r.VSync\":0,\"r.ScreenPercentage\":85}}}");
        host.pumpEngineTick(1.0f / 60.0f);
        CHECK(ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 48.0f) < 0.01f, "12H-3 apply fixed_fps failed");
        CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 48.0) < 0.01 &&
              std::fabs(host.CvarOr(L"r.VSync") - 0.0) < 0.01 &&
              std::fabs(host.CvarOr(L"r.ScreenPercentage") - 85.0) < 0.01 &&
              !ms->bShowHUD, "12H-3 apply multi-CVar/HUD failed");

        // Enqueue Restore via stop, then arm synchronous `uninstall_mod` on the VERY FIRST `ExecuteConsoleCommand` inside `FlushDeferredRestore`!
        CmdJson(hMod4, R"({"op":"stop","timeout_ms":1000})");
        ms->selfUninstallModOnConsoleCmd = mod4;
        host.pumpEngineTick(1.0f / 60.0f);

        CHECK(!ms->selfDeadlockDetected, "12H-3 reentrant unload during CVar restore deadlocked!");
        CHECK(fnWaitDef(5000) == 1, "12H-3 deferred teardown did not complete!");
        CHECK(ms->activeCallbackCount == 0, "12H-3 callbacks leaked!");
        CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f, "12H-3 FixedFrameRate not restored!");
        CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01, "12H-3 t.MaxFPS not restored!");
        CHECK(std::fabs(host.CvarOr(L"r.VSync") - 1.0) < 0.01, "12H-3 r.VSync not restored!");
        CHECK(std::fabs(host.CvarOr(L"r.ScreenPercentage") - 100.0) < 0.01, "12H-3 r.ScreenPercentage not restored!");
        CHECK(ms->bShowHUD, "12H-3 HUD not restored!");
        std::string stDone = CmdJson(hMod4, R"({"op":"status"})");
        CHECK(Contains(stDone, "\"engine_restore_pending\":false"),
              ("12H-3 expected engine_restore_pending:false, got: " + stDone).c_str());
    }

    // 4a. Round-5 P1 #5: Direct `uecap_shutdown()` called from a background thread WHILE Level-2 GT callbacks are
    //     actively ticking with live engine overrides -> MUST restore engine baseline on GT, seal & unregister
    //     GT callbacks, and drain `inFlight == 0` BEFORE `EngineGtController::ResetAllState()`!
    {
        host.resetState();
        ms = host.getState();
        ms->fixedFrameRate     = 37.0f;
        ms->bUseFixedFrameRate = false;
        ms->currentWorldDt     = 1.0 / 48.0;
        host.setCvar(L"t.MaxFPS", 71.0, true);

        void* mod5 = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod5 != nullptr, "12H-4a start_mod failed");
        host.fireUnrealInit(mod5);
        HMODULE hMod5 = host.getModHandle();
        using PFN_Shut = void(__cdecl*)();
        auto fnShut = reinterpret_cast<PFN_Shut>(GetProcAddress(hMod5, "uecap_shutdown"));
        CHECK(fnShut != nullptr, "Missing uecap_shutdown in 12H-4a");

        CmdJson(hMod5, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case12h_4a.mp4") +
            "\",\"engine_capture_options\":{\"fixed_fps\":48,\"cvars\":{\"t.MaxFPS\":48}}}");
        host.pumpEngineTick(1.0f / 60.0f);
        CHECK(ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 48.0f) < 0.01f, "12H-4a apply failed");

        std::atomic<bool> stopPump{ false };
        std::thread gtPump([&]() {
            while (!stopPump.load(std::memory_order_acquire)) {
                host.pumpEngineTick(1.0f / 60.0f);
                Sleep(2);
            }
        });
        Sleep(15);
        fnShut();
        stopPump.store(true, std::memory_order_release);
        gtPump.join();

        CHECK(ms->activeCallbackCount == 0, "12H-4a direct uecap_shutdown did not unregister Level-2 GT callbacks!");
        CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f,
              "12H-4a direct uecap_shutdown failed to restore FixedFrameRate on GT before detaching!");
        CHECK(std::fabs(host.CvarOr(L"t.MaxFPS") - 71.0) < 0.01,
              "12H-4a direct uecap_shutdown failed to restore t.MaxFPS on GT!");
        host.uninstallMod(mod5);
    }

    // 4b. Round-5 P1 #5: Re-entrant `uecap_shutdown()` from inside an active GT callback AND direct `uecap_shutdown()`
    //     while a GT callback is held in-flight past drain timeout -> MUST fail closed without concurrently calling ResetAllState!
    {
        // Sub-test 4b-i: Re-entrant `uecap_shutdown()` invoked FROM INSIDE a GT callback -> zero deadlock & clean restore!
        host.resetState();
        ms = host.getState();
        ms->fixedFrameRate     = 37.0f;
        ms->bUseFixedFrameRate = false;
        void* mod6 = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod6 != nullptr, "12H-4b-i start_mod failed");
        host.fireUnrealInit(mod6);
        HMODULE hMod6 = host.getModHandle();
        using PFN_Shut    = void(__cdecl*)();
        using PFN_SetMs   = void(__cdecl*)(uint32_t);
        using PFN_GetQ    = uint32_t(__cdecl*)();
        auto fnShut       = reinterpret_cast<PFN_Shut>(GetProcAddress(hMod6, "uecap_shutdown"));
        auto fnSetDrainMs = reinterpret_cast<PFN_SetMs>(GetProcAddress(hMod6, "uecap_set_shutdown_probe_drain_timeout_ms_for_test"));
        auto fnGetQ       = reinterpret_cast<PFN_GetQ>(GetProcAddress(hMod6, "uecap_get_quarantined_runtime_count_for_test"));
        CHECK(fnShut && fnSetDrainMs && fnGetQ, "Missing shutdown exports in 12H-4b");

        CmdJson(hMod6, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case12h_4b1.mp4") +
            "\",\"fixed_fps\":48}");
        host.pumpEngineTick(1.0f / 60.0f);
        CHECK(ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 48.0f) < 0.01f, "12H-4b-i apply failed");
        ms->directShutdownOnNextReflectionCall = true;
        host.pumpEngineTick(1.0f / 60.0f);
        CHECK(!ms->directShutdownOnNextReflectionCall, "12H-4b-i did not reach reentrant shutdown");
        CHECK(!ms->selfDeadlockDetected, "12H-4b-i reentrant uecap_shutdown triggered self-deadlock!");
        CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f,
              "12H-4b-i reentrant uecap_shutdown did not restore FixedFrameRate on outer GT scope exit!");
        host.uninstallMod(mod6);
        fnShut();

        // Sub-test 4c (Round-6 P0 #5): Direct `uecap_shutdown()` while host `UnregisterCallback()` is blocked
        // inside host executor wait -> MUST return within bounded timeout (<1500ms), quarantine runtime,
        // keep `service_ok:true` resources protected, and finish async unregister cleanly once host releases!
        {
            host.resetState();
            ms = host.getState();
            ms->ue4ssInitialized = true;
            void* mod6c = host.loadAndStartMod(mainDll.c_str());
            CHECK(mod6c != nullptr, "12H-4c start_mod failed");

            HANDLE hUnregEnt  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            HANDLE hUnregHold = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            CHECK(hUnregEnt && hUnregHold, "CreateEventW failed in 12H-4c");
            ms->unregisterEnteredEvt      = hUnregEnt;
            ms->holdUnregisterCallbackEvt = hUnregHold;

            const uint32_t qBefore4c = fnGetQ();
            fnSetDrainMs(120);
            const uint64_t t0_4c = GetTickCount64();
            fnShut();
            const uint64_t el4c = GetTickCount64() - t0_4c;
            std::string stWhileUnregBlocked = CmdJson(hMod6, R"({"op":"status"})");
            const uint32_t qAfter4c = fnGetQ();
            const bool unregWasEntered = (WaitForSingleObject(hUnregEnt, 2000) == WAIT_OBJECT_0);

            SetEvent(hUnregHold);
            bool unregDrained = false;
            for (int i = 0; i < 100; ++i) {
                if (ms->activeCallbackCount == 0) {
                    unregDrained = true;
                    break;
                }
                Sleep(20);
            }
            ms->unregisterEnteredEvt      = nullptr;
            ms->holdUnregisterCallbackEvt = nullptr;
            CloseHandle(hUnregEnt);
            CloseHandle(hUnregHold);
            fnSetDrainMs(5000);
            host.uninstallMod(mod6c);
            fnShut();

            CHECK(unregWasEntered, "12H-4c async host UnregisterCallback did not execute!");
            CHECK(el4c < 1500, "12H-4c direct uecap_shutdown hung on blocked host UnregisterCallback!");
            CHECK(qAfter4c > qBefore4c, "12H-4c did not quarantine runtime when host UnregisterCallback timed out!");
            CHECK(Contains(stWhileUnregBlocked, "\"service_ok\":true"),
                  ("12H-4c tore down resources while host UnregisterCallback was still blocked! status=" + stWhileUnregBlocked).c_str());
            CHECK(unregDrained, "12H-4c async host UnregisterCallback did not finish after release!");
        }

        // Sub-test 4b-ii: Direct `uecap_shutdown()` from non-GT thread while GT callback is held in-flight past drain timeout ->
        // MUST fail closed quickly (<1500ms), quarantine undrained runtime, and NOT call EngineGtController::ResetAllState()!
        host.resetState();
        ms = host.getState();
        ms->fixedFrameRate     = 37.0f;
        ms->bUseFixedFrameRate = false;
        host.setCvar(L"t.MaxFPS", 71.0, true);

        void* mod7 = host.loadAndStartMod(mainDll.c_str());
        CHECK(mod7 != nullptr, "12H-4b-ii start_mod failed");
        host.fireUnrealInit(mod7);

        CmdJson(hMod6, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case12h_4b2.mp4") +
            "\",\"engine_capture_options\":{\"fixed_fps\":48,\"cvars\":{\"t.MaxFPS\":48}}}");
        host.pumpEngineTick(1.0f / 60.0f);

        HANDLE hEnt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hRel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(hEnt && hRel, "CreateEventW failed in 12H-4b-ii");
        ms->callbackEnteredHoldEvt = hEnt;
        ms->holdCallbackExitEvt    = hRel;
        CmdJson(hMod6, R"({"op":"stop","timeout_ms":100})");
        std::thread gtHold([&]() { host.pumpEngineTick(1.0f / 60.0f); });
        CHECK(WaitForSingleObject(hEnt, 3000) == WAIT_OBJECT_0, "12H-4b-ii GT thread did not enter callback hold");

        const uint32_t qBefore = fnGetQ();
        fnSetDrainMs(60);
        const uint64_t t0 = GetTickCount64();
        fnShut();
        const uint64_t el = GetTickCount64() - t0;
        std::string stWhileHeld = CmdJson(hMod6, R"({"op":"status"})");
        const uint32_t qAfter = fnGetQ();

        SetEvent(hRel);
        gtHold.join();
        ms->callbackEnteredHoldEvt = nullptr;
        ms->holdCallbackExitEvt    = nullptr;
        CloseHandle(hEnt);
        CloseHandle(hRel);
        fnSetDrainMs(5000);
        host.uninstallMod(mod7);
        fnShut();

        CHECK(el < 1500, "12H-4b-ii direct uecap_shutdown hung while GT callback was held!");
        CHECK(qAfter > qBefore, "12H-4b-ii did not quarantine undrained runtime on shutdown timeout!");
        CHECK(Contains(stWhileHeld, "\"service_ok\":true"),
              ("12H-4b-ii direct uecap_shutdown tore down while GT callback was still in flight! status=" + stWhileHeld).c_str());
    }
    return true;
}

// --- Part A3: Case 12I (PE ABI Gate Negative Tests: Forwarded Optional Exports, Non-Executable RVA, Unterminated Name) ---

bool TestCase12I_PeGateNegatives(const std::filesystem::path& binDir, const std::filesystem::path& mainDll, const std::filesystem::path& workDir) {
    std::printf("[TEST] Case 12I: Offline PE ABI gate negatives (forwarded optional exports, non-exec RVA, unterminated PE name)\n");
    HMODULE hMod = LoadLibraryW(mainDll.c_str());
    CHECK(hMod != nullptr, "Failed to load main.dll");
    using PFN_Ver = int(__cdecl*)(const wchar_t*, char*, int);
    auto fnVer = reinterpret_cast<PFN_Ver>(GetProcAddress(hMod, "uecap_verify_ue4ss_pe_abi"));
    CHECK(fnVer != nullptr, "Missing uecap_verify_ue4ss_pe_abi");

    auto readFileBytes = [](const std::filesystem::path& p, std::vector<uint8_t>& out) -> bool {
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs) return false;
        out.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        return out.size() > 4096;
    };
    auto writeFileBytes = [](const std::filesystem::path& p, const std::vector<uint8_t>& buf) -> bool {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        return ofs.good();
    };
    auto rvaToFileOff = [](const std::vector<uint8_t>& img, uint32_t rva, size_t& outOff) -> bool {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(img.data());
        const auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS64*>(img.data() + dos->e_lfanew);
        const auto* secs = IMAGE_FIRST_SECTION(nt);
        for (uint16_t i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            const uint32_t va = secs[i].VirtualAddress;
            const uint32_t sz = secs[i].SizeOfRawData;
            if (rva >= va && rva < va + sz) {
                outOff = static_cast<size_t>(secs[i].PointerToRawData) + (rva - va);
                return outOff < img.size();
            }
        }
        return false;
    };

    std::vector<uint8_t> orig;
    CHECK(readFileBytes(binDir / L"mock_ue4ss_exp.dll", orig), "Failed to read mock host PE bytes");

    // 1. Forwarded optional exports (`register_on_unreal_init` & `is_ue4ss_initialized` RVA moved inside export dir)
    {
        std::vector<uint8_t> fwd = orig;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(fwd.data());
        const auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS64*>(fwd.data() + dos->e_lfanew);
        const auto& expDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        size_t expOff = 0, namesOff = 0, ordsOff = 0, funcsOff = 0;
        CHECK(rvaToFileOff(fwd, expDir.VirtualAddress, expOff), "expOff");
        const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(fwd.data() + expOff);
        CHECK(rvaToFileOff(fwd, exp->AddressOfNames, namesOff) &&
              rvaToFileOff(fwd, exp->AddressOfNameOrdinals, ordsOff) &&
              rvaToFileOff(fwd, exp->AddressOfFunctions, funcsOff), "export tables");
        const auto* nameRvas = reinterpret_cast<const uint32_t*>(fwd.data() + namesOff);
        const auto* ords     = reinterpret_cast<const uint16_t*>(fwd.data() + ordsOff);
        auto*       funcRvas = reinterpret_cast<uint32_t*>(fwd.data() + funcsOff);
        int patchedOpt = 0;
        for (uint32_t i = 0; i < exp->NumberOfNames; ++i) {
            size_t nOff = 0;
            if (!rvaToFileOff(fwd, nameRvas[i], nOff)) continue;
            const char* nm = reinterpret_cast<const char*>(fwd.data() + nOff);
            if (std::strcmp(nm, "?register_on_unreal_init@CppUserModBase@RC@@IEAAXP6AXPEAV12@@Z@Z") == 0 ||
                std::strcmp(nm, "is_ue4ss_initialized") == 0)
            {
                funcRvas[ords[i]] = expDir.VirtualAddress + 4; // Inside export directory -> forwarder RVA!
                ++patchedOpt;
            }
        }
        CHECK(patchedOpt == 2, "Expected to patch 2 optional exports to forwarders");
        auto fwdPath = workDir / L"pe_neg_forwarded_opt.dll";
        CHECK(writeFileBytes(fwdPath, fwd), "write fwdPath");
        char buf[2048]{};
        int lvl = fnVer(fwdPath.c_str(), buf, sizeof(buf));
        CHECK(lvl == 2 && Contains(buf, "\"has_register_on_unreal_init\":false") && Contains(buf, "\"has_is_ue4ss_initialized\":false"),
              ("Forwarded optional exports were not rejected by gate: " + std::string(buf)).c_str());
    }

    // 2. Non-executable core export RVA (`??0CppUserModBase@RC@@QEAA@XZ` pointed into `.rdata`)
    {
        std::vector<uint8_t> nonExec = orig;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(nonExec.data());
        const auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS64*>(nonExec.data() + dos->e_lfanew);
        const auto* secs = IMAGE_FIRST_SECTION(nt);
        uint32_t rdataRva = 0;
        for (uint16_t i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            if ((secs[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0 &&
                (secs[i].Characteristics & IMAGE_SCN_MEM_READ) != 0 &&
                secs[i].SizeOfRawData >= 128)
            {
                rdataRva = secs[i].VirtualAddress;
                break;
            }
        }
        CHECK(rdataRva != 0, "Could not locate non-executable section");
        const auto& expDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        size_t expOff = 0, namesOff = 0, ordsOff = 0, funcsOff = 0;
        CHECK(rvaToFileOff(nonExec, expDir.VirtualAddress, expOff), "expOff2");
        const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(nonExec.data() + expOff);
        CHECK(rvaToFileOff(nonExec, exp->AddressOfNames, namesOff) &&
              rvaToFileOff(nonExec, exp->AddressOfNameOrdinals, ordsOff) &&
              rvaToFileOff(nonExec, exp->AddressOfFunctions, funcsOff), "export tables2");
        const auto* nameRvas = reinterpret_cast<const uint32_t*>(nonExec.data() + namesOff);
        const auto* ords     = reinterpret_cast<const uint16_t*>(nonExec.data() + ordsOff);
        auto*       funcRvas = reinterpret_cast<uint32_t*>(nonExec.data() + funcsOff);
        bool patchedCtor = false;
        for (uint32_t i = 0; i < exp->NumberOfNames; ++i) {
            size_t nOff = 0;
            if (!rvaToFileOff(nonExec, nameRvas[i], nOff)) continue;
            const char* nm = reinterpret_cast<const char*>(nonExec.data() + nOff);
            if (std::strcmp(nm, "??0CppUserModBase@RC@@QEAA@XZ") == 0) {
                funcRvas[ords[i]] = rdataRva;
                patchedCtor = true;
                break;
            }
        }
        CHECK(patchedCtor, "Could not patch ctor RVA");
        auto nonExecPath = workDir / L"pe_neg_nonexec.dll";
        CHECK(writeFileBytes(nonExecPath, nonExec), "write nonExecPath");
        char buf[2048]{};
        int lvl = fnVer(nonExecPath.c_str(), buf, sizeof(buf));
        CHECK(lvl == 0 && Contains(buf, "cppusermodbase_exports_not_in_executable_section"),
              ("Non-executable core export was not rejected: " + std::string(buf)).c_str());
    }

    // 3. Unterminated export name string reaching section/file EOF (must fail closed with 0 OOB read!)
    {
        std::vector<uint8_t> unterminated = orig;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(unterminated.data());
        const auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS64*>(unterminated.data() + dos->e_lfanew);
        const auto* secs = IMAGE_FIRST_SECTION(nt);
        const uint16_t lastSec = static_cast<uint16_t>(nt->FileHeader.NumberOfSections - 1);
        const uint32_t tailRva = secs[lastSec].VirtualAddress + secs[lastSec].SizeOfRawData - 16;
        const size_t   tailOff = static_cast<size_t>(secs[lastSec].PointerToRawData) + secs[lastSec].SizeOfRawData - 16;
        // Fill last 16 bytes of the file with non-NUL 'A' and truncate file right after!
        std::memset(unterminated.data() + tailOff, 'A', 16);
        unterminated.resize(tailOff + 16);

        const auto& expDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        size_t expOff = 0, namesOff = 0;
        CHECK(rvaToFileOff(unterminated, expDir.VirtualAddress, expOff), "expOff3");
        const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(unterminated.data() + expOff);
        CHECK(rvaToFileOff(unterminated, exp->AddressOfNames, namesOff), "namesOff3");
        auto* nameRvas = reinterpret_cast<uint32_t*>(unterminated.data() + namesOff);
        nameRvas[exp->NumberOfNames / 2] = tailRva; // Binary search hits midpoint immediately!

        auto untermPath = workDir / L"pe_neg_unterminated.dll";
        CHECK(writeFileBytes(untermPath, unterminated), "write untermPath");
        char buf[2048]{};
        int lvl = fnVer(untermPath.c_str(), buf, sizeof(buf));
        CHECK(lvl == 0 && Contains(buf, "corrupt_pe_unterminated_export_name"),
              ("Unterminated PE export name was not rejected cleanly: " + std::string(buf)).c_str());
    }
    return true;
}

// --- Part B: Direct In-Process EngineGtController Cases 11C & 11E + Conflicting Frame-Gen CVar Rejection ---

class DirectMockReflection final : public IEngineReflectionApi {
public:
    bool bUseFixed = false;
    double fixedFps = 37.0;
    double worldDt = 1.0 / 60.0;
    std::map<std::wstring, double> cvars;
    std::wstring lockedCvar;
    std::string liveRes;
    std::string menuRes;
    bool omitSetResSuffix = false;
    bool dropSetRes = false;
    bool hideSetRes = false;
    bool failSetRes = false;
    bool rejectGus = false;
    bool ignoreGus = false;
    std::vector<std::string> gusRequests;
    int sentinelGe = 1, sentinelGi = 2, sentinelWorld = 3, sentinelKsl = 4, sentinelGps = 5;

    bool IsValidObject(void* obj) override { return obj != nullptr; }
    WeakObjectHandle MakeWeak(void* obj) override {
        WeakObjectHandle h{};
        if (obj) {
            h.objectIndex        = static_cast<int32_t>(reinterpret_cast<uintptr_t>(obj) & 0x7FFFFFFF);
            h.objectSerialNumber = 1;
            weakMap[h.objectIndex] = obj;
        }
        return h;
    }
    void* ResolveWeak(WeakObjectHandle h) override {
        if (h.IsNull()) return nullptr;
        auto it = weakMap.find(h.objectIndex);
        return it != weakMap.end() ? it->second : nullptr;
    }
    std::map<int32_t, void*> weakMap;

    void* GetWorldOf(void* obj) override { return obj ? &sentinelWorld : nullptr; }
    std::wstring GetFullName(void*) override { return L"DirectMockObject"; }
    void* FindGameEngine() override { return &sentinelGe; }
    std::vector<void*> FindAllGameInstances() override { return { &sentinelGi }; }
    std::vector<void*> FindAllPlayerControllers() override { return {}; }
    std::vector<void*> FindAllLevelSequenceActors() override { return {}; }
    std::vector<void*> FindAllMovieSceneSlomoTracks() override { return {}; }
    void* FindKismetSystemLibraryCdo() override { return &sentinelKsl; }
    void* FindGameplayStaticsCdo() override { return &sentinelGps; }
    void* FindGameUserSettingsCdo() override { return (liveRes.empty() || forceNullGusCdo) ? nullptr : &sentinelGus; }
    int sentinelGus = 6;
    bool forceNullGusCdo = false;
    bool failGusReadback = false;
    std::function<void()> onRestoreGusDisplay;

    bool ReadEngineFixedFrameRate(void*, bool& u, double& f) override { u = bUseFixed; f = fixedFps; return true; }
    bool WriteEngineFixedFrameRate(void*, bool u, double f) override { bUseFixed = u; fixedFps = f; return true; }
    std::optional<double> ReadCvarFloat(void*, const std::wstring& n) override {
        auto it = cvars.find(n);
        if (it != cvars.end()) return it->second;
        return 0.0;
    }
    bool ExecuteConsoleCommand(void*, void*, const std::wstring& cmd, void*) override {
        size_t sp = cmd.find(L' ');
        if (sp == std::wstring::npos) return false;
        std::wstring k = cmd.substr(0, sp);
        if (k == lockedCvar) return true;
        if (k == L"r.SetRes") {
            if (failSetRes) return false;
            if (!dropSetRes) {
                liveRes.clear();
                for (wchar_t ch : cmd) liveRes.push_back(static_cast<char>(ch));
            }
            return true;
        }
        double v = std::wcstod(cmd.substr(sp + 1).c_str(), nullptr);
        if (k.rfind(L"r.Lumen", 0) == 0) return true;
        cvars[k] = v;
        return true;
    }
    std::optional<int64_t> GetEngineFrameCount(void*) override { return std::nullopt; }
    void* GetPlayerController0(void*, void*) override { return nullptr; }
    void* GetLocalPlayer0Controller(void*) override { return nullptr; }
    bool HasGetWorldDeltaSeconds(void*) override { return true; }
    std::optional<double> GetWorldDeltaSeconds(void*, void*, bool& u) override { u = false; return worldDt; }
    bool HasGetGlobalTimeDilation(void*) override { return true; }
    std::optional<double> GetGlobalTimeDilation(void*, void*) override { return 1.0; }
    bool SetGlobalTimeDilation(void*, void*, double) override { return true; }
    std::optional<double> GetWorldTimeSeconds(void*, void*) override { return std::nullopt; }
    bool ReadOriginalResCmd(void* gus, std::string& out) override {
        if (gus != &sentinelGus || liveRes.empty()) return false;
        out = menuRes.empty() ? liveRes : menuRes;
        return true;
    }
    bool ReadCvarString(void*, const std::wstring& name, std::string& out) override {
        if (name != L"r.SetRes" || liveRes.empty() || hideSetRes) return false;
        out = liveRes.substr(9);
        if (omitSetResSuffix) out.resize(out.find_last_of("0123456789") + 1);
        return true;
    }
    bool enableGusSnap = false;
    int32_t gusResX = 3840, gusResY = 2160, gusMode = 1;
    int32_t gusConfX = 3840, gusConfY = 2160, gusConfMode = 1;
    int32_t gusPrefMode = 1;
    int gusRestoreCalls = 0;

    bool ApplyResolutionViaGus(void* gus, const std::string& cmd) override {
        if (gus != &sentinelGus) return false;
        gusRequests.push_back(cmd);
        if (rejectGus) return false;
        if (!ignoreGus) liveRes = cmd;
        return true;
    }
    bool SnapshotGusDisplaySettings(void* gus, GusDisplaySnapshot& outSnap) override {
        if (!enableGusSnap || failGusReadback || gus != &sentinelGus) return false;
        outSnap = GusDisplaySnapshot{};
        outSnap.valid = true;
        outSnap.resX  = gusResX;
        outSnap.resY  = gusResY;
        outSnap.mode  = gusMode;
        outSnap.fields[0] = { L"LastUserConfirmedResolutionSizeX", gusConfX, true };
        outSnap.fields[1] = { L"LastUserConfirmedResolutionSizeY", gusConfY, true };
        outSnap.fields[2] = { L"LastConfirmedFullscreenMode", gusConfMode, true };
        return true;
    }
    bool RestoreGusDisplaySettings(void* gus, const GusDisplaySnapshot& snap) override {
        if (onRestoreGusDisplay) {
            auto cb = std::move(onRestoreGusDisplay);
            onRestoreGusDisplay = nullptr;
            cb();
        }
        if (!enableGusSnap || gus != &sentinelGus || !snap.valid) return false;
        ++gusRestoreCalls;
        gusResX = snap.resX;
        gusResY = snap.resY;
        gusConfX = snap.fields[0].value;
        gusConfY = snap.fields[1].value;
        gusConfMode = snap.fields[2].value;
        // Mirrors production viewportResizedOnly=true: does NOT overwrite gusMode or gusPrefMode.
        return true;
    }
    void* GetPlayerHud(void*) override { return nullptr; }
    bool ReadHudShowFlag(void*, bool&) override { return false; }
    bool WriteHudShowFlag(void*, bool) override { return false; }
    bool CheckCameraFadeNotActive(void*, bool&, bool&) override { return false; }
    void* GetSequencePlayer(void*) override { return nullptr; }
    bool ReadCameraCutsDisabled(void*, bool&) override { return false; }
    bool WriteCameraCutsDisabled(void*, bool) override { return false; }
};

class DirectMockSink final : public ICaptureHostSink {
public:
    LiveCaptureStatusSnapshot snap{};
    int ackCount = 0;
    bool lastAckApplied = false;
    std::string lastAckErr;
    std::string lastAckCs;

    void NotifyGameTick() override {}
    LiveCaptureStatusSnapshot QueryLiveStatus() override { return snap; }
    bool pendingWinResize = false;
    uint32_t pendingWinW = 0;
    uint32_t pendingWinH = 0;
    std::function<bool(uint64_t, std::string&)> onApplyPendingWinResize;
    bool HasPendingWindowResize(uint64_t) const override { return pendingWinResize; }
    bool GetPendingWindowResizeSize(uint64_t, uint32_t& outW, uint32_t& outH) const override {
        if (!pendingWinResize || pendingWinW == 0u || pendingWinH == 0u) return false;
        outW = pendingWinW;
        outH = pendingWinH;
        return true;
    }
    bool ApplyPendingWindowResizeOnGameThread(uint64_t sid, std::string& outErr) override {
        if (!pendingWinResize) return true;
        pendingWinResize = false;
        return onApplyPendingWinResize ? onApplyPendingWinResize(sid, outErr) : true;
    }
    bool SubmitEngineAck(uint64_t sid, bool applied, const std::string& err, const std::string& detCs) override {
        if (sid != snap.sessionId || snap.state != "starting") return false;
        ++ackCount;
        lastAckApplied = applied;
        lastAckErr     = err;
        lastAckCs      = detCs;
        snap.state     = applied ? "recording" : "failed";
        return true;
    }
};

bool TestRetailProfileHandshake() {
    std::printf("[TEST] Case 11G: optional profile tuning, strict lag/FrameGen, SwapChain gate and restore retries\n");
    DirectMockReflection refl;
    DirectMockSink sink;
    EngineGtController ctrl;
    ctrl.Attach(&refl, &sink);
    double clockSec = 1.0;
    auto tick = [&]() { ctrl.OnGameThreadCallback(true, clockSec += 1.0 / 60.0); };
    auto start = [&](const std::string& opts) {
        ++sink.snap.sessionId;
        sink.snap.state = "starting";
        sink.ackCount = 0;
        sink.lastAckErr.clear();
        ctrl.EnqueueWork({ GtWorkItem::Action::Apply, sink.snap.sessionId, 1, opts });
        tick();
    };
    const std::string original = "r.SetRes 2560x1600wf";
    refl.liveRes = original;
    refl.dropSetRes = true;
    sink.snap.swapchainWidth = 2560;
    sink.snap.swapchainHeight = 1600;
    refl.cvars[L"r.Lumen.Reflections.DownsampleFactor"] = 4;
    refl.cvars[L"r.Lumen.TraceMeshSDFs.Allow"] = 2;
    refl.cvars[L"r.Lumen.ScreenProbeGather.DownsampleFactor"] = 8;
    refl.cvars[L"r.LumenScene.SurfaceCache.AtlasSize"] = 1024;
    refl.cvars[L"r.Streaming.LimitPoolSizeToVRAM"] = 0;
    for (const char* profile : {"master_4k_native", "balanced_hq", "flagship_max", "low_vram_safe", "agent_fast"}) {
        start(std::string("{\"profile\":\"") + profile + "\",\"set_res_4k\":false,\"fixed_fps\":60}");
        tick();
        CHECK(sink.snap.state == "recording" && refl.gusRequests.empty(), profile);
        CHECK(refl.cvars[L"r.Streaming.LimitPoolSizeToVRAM"] == 1, "11G optional tuning not applied");
        CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && refl.cvars[L"r.Streaming.LimitPoolSizeToVRAM"] == 0,
              "11G changed optional tuning was not restored");
    }

    start(R"({"profile":"master_4k_native","fixed_fps":60,"res_cmd":"r.SetRes 1920x1080w"})");
    CHECK(refl.liveRes == "r.SetRes 1920x1080w" && refl.gusRequests.size() == 1, "11G no resolution fallback");
    tick();
    CHECK(!sink.ackCount, "11G CVar readback alone must not acknowledge a resize");
    sink.snap.swapchainWidth = 1920;
    sink.snap.swapchainHeight = 1080;
    tick();
    CHECK(sink.snap.state == "recording" && sink.lastAckApplied, "11G resized SwapChain did not pass");
    refl.ignoreGus = true;
    CHECK(!ctrl.RestoreEngineStateSyncOnGameThread() && ctrl.HasSavedOrDeferredState(),
          "11G silently ignored GUS restore must stay pending");
    refl.ignoreGus = false;
    CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && refl.liveRes == original && refl.gusRequests.back() == original,
          "11G deferred resolution restore failed");

    sink.snap.swapchainWidth = 2560;
    sink.snap.swapchainHeight = 1600;
    start(R"({"profile":"master_4k_native","fixed_fps":60})");
    CHECK(refl.liveRes == "r.SetRes 3840x2160w", "11G implicit 4K did not use GUS");
    for (int i = 0; i < 8; ++i) tick();
    CHECK(sink.snap.state == "failed" && sink.lastAckErr == "swapchain_res_pending" && refl.liveRes == original,
          "11G desktop-limited SwapChain must reject and roll back");

    refl.rejectGus = true;
    start(R"({"res_cmd":"r.SetRes 1920x1080wf"})");
    CHECK(sink.snap.state == "failed" && refl.liveRes == original, "11G rejected fallback passed");
    refl.gusRequests.clear();
    refl.dropSetRes = false;
    start(R"({"res_cmd":"r.SetRes 2560x1600w"})");
    tick();
    CHECK(sink.snap.state == "recording" && ctrl.RestoreEngineStateSyncOnGameThread() &&
          refl.gusRequests.empty() && refl.liveRes == original, "11G normal console path unexpectedly used GUS");

    refl.rejectGus = false;
    refl.hideSetRes = true;
    start(R"({"res_cmd":"r.SetRes 1920x1080w"})");
    sink.snap.swapchainWidth = 1920;
    sink.snap.swapchainHeight = 1080;
    tick();
    CHECK(sink.snap.state == "recording" && ctrl.RestoreEngineStateSyncOnGameThread() &&
          refl.gusRequests.empty() && refl.liveRes == original, "11G unreadable but effective console repeated resize");
    refl.dropSetRes = true;
    sink.snap.swapchainWidth = 2560;
    sink.snap.swapchainHeight = 1600;
    start(R"({"res_cmd":"r.SetRes 1920x1080wf"})");
    tick();
    CHECK(!sink.ackCount && refl.gusRequests.size() == 1 && refl.liveRes == "r.SetRes 1920x1080wf",
          "11G unreadable, ignored console needs a single deferred GUS fallback");
    sink.snap.swapchainWidth = 1920;
    sink.snap.swapchainHeight = 1080;
    tick();
    CHECK(sink.snap.state == "recording" && ctrl.RestoreEngineStateSyncOnGameThread() &&
          refl.gusRequests.size() == 2 && refl.liveRes == original, "11G unreadable mode lost GUS rollback");
    refl.hideSetRes = false;
    refl.failSetRes = true;
    start(R"({"res_cmd":"r.SetRes 1920x1080w"})");
    tick();
    CHECK(sink.snap.state == "recording" && ctrl.RestoreEngineStateSyncOnGameThread() &&
          refl.gusRequests.size() == 4 && refl.liveRes == original, "11G rejected console did not use GUS both ways");

    const wchar_t* fgNames[] = {L"r.Streamline.DLSSG.Enable", L"r.NGX.DLSSG.Enable",
                                L"r.FidelityFX.FI.Enabled", L"r.XeFG.Enabled"};
    for (auto name : fgNames) refl.cvars[name] = 1;
    start(R"({"profile":"agent_fast","fixed_fps":60,"disable_frame_gen":false,"super_realtime":"off"})");
    tick();
    CHECK(sink.snap.state == "recording", "11G explicit FG preservation failed");
    for (auto name : fgNames) CHECK(refl.cvars[name] == 1, "11G profile overrode explicit FG preservation");
    CHECK(ctrl.RestoreEngineStateSyncOnGameThread(), "11G preserve-FG restore failed");
    for (const char* locked : {"r.OneFrameThreadLag", "r.Streamline.DLSSG.Enable", "r.NGX.DLSSG.Enable",
                                "r.FidelityFX.FI.Enabled", "r.XeFG.Enabled"}) {
        refl.lockedCvar.assign(locked, locked + std::strlen(locked));
        refl.cvars[refl.lockedCvar] = 1;
        start(R"({"profile":"master_4k_native","set_res_4k":false,"_det_audio":true,"strict_cvars":false})");
        for (int i = 0; i < 8; ++i) tick();
        CHECK(sink.snap.state == "failed" && sink.lastAckErr == std::string("cvar_mismatch:") + locked, locked);
        CHECK(!ctrl.HasSavedOrDeferredState(), "11G strict rejection left changes pending");
    }

    std::printf("[TEST] Case 11G: suffixless SetRes, live and menu mode inheritance, deferred fallback\n");
    struct ModeCase {
        const char* request;
        const char* mode;
        const char* menu;
        bool dimensionsOnly;
        bool unreadable;
    };
    const ModeCase cases[] = {
        { "r.SetRes 1920x1080", "wf", "r.SetRes 1600x900f", false, false },
        { "1920x1080",          "w",  "r.SetRes 1600x900w", true,  false },
        { "r.SetRes 1920x1080", "f",  "r.SetRes 2560x1600f", false, true },
    };
    refl.failSetRes = false;
    refl.dropSetRes = true;
    for (const auto& tc : cases) {
        const std::string before = std::string("r.SetRes 2560x1600") + tc.mode;
        const std::string target = std::string("r.SetRes 1920x1080") + tc.mode;
        refl.liveRes = before;
        refl.menuRes = tc.menu;
        refl.omitSetResSuffix = tc.dimensionsOnly;
        refl.hideSetRes = tc.unreadable;
        refl.gusRequests.clear();
        sink.snap.swapchainWidth = 2560;
        sink.snap.swapchainHeight = 1600;
        start(std::string("{\"res_cmd\":\"") + tc.request + "\"}");
        CHECK(refl.gusRequests.size() == (tc.unreadable ? 0u : 1u), "11G wrong fallback timing");
        tick();
        CHECK(!sink.ackCount && refl.gusRequests.size() == 1 && refl.gusRequests.front() == target &&
              refl.liveRes == target, "11G missing inherited mode or premature SwapChain ACK");
        sink.snap.swapchainWidth = 1920;
        sink.snap.swapchainHeight = 1080;
        tick();
        CHECK(sink.snap.state == "recording" && sink.lastAckApplied, "11G suffixless resize did not pass");
        CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && !ctrl.HasSavedOrDeferredState() &&
              refl.gusRequests.size() == 2 && refl.gusRequests.back() == before && refl.liveRes == before,
              "11G suffixless resize lost the original live dimensions or mode");
    }
    // Case 11H: Deferred window resize snapshot ordering + OnViewportResized GUS drift suppression
    // + post-restore SyncGusDisplay sweep + user third-resolution disarm + unrelated session retirement.
    std::printf("[TEST] Case 11H: OnViewportResized GUS persistence guard, deferred resize order & user-edit disarm\n");
    refl.enableGusSnap = true;
    refl.dropSetRes = false;
    refl.hideSetRes = false;
    refl.omitSetResSuffix = false;
    refl.rejectGus = false;
    refl.ignoreGus = false;
    refl.menuRes = "r.SetRes 3840x2160wf";
    refl.liveRes = "r.SetRes 3840x2160wf";
    refl.gusResX = refl.gusConfX = 3840;
    refl.gusResY = refl.gusConfY = 2160;
    refl.gusMode = refl.gusConfMode = refl.gusPrefMode = 1;
    refl.gusRestoreCalls = 0;
    sink.snap.swapchainWidth = 3840;
    sink.snap.swapchainHeight = 2160;
    sink.pendingWinResize = true;
    sink.onApplyPendingWinResize = [&](uint64_t, std::string&) {
        // Simulate UE5 synchronous WM_SIZE -> UGameEngine::OnViewportResized poisoning GUS & r.SetRes!
        refl.gusResX = refl.gusConfX = 5120;
        refl.gusResY = refl.gusConfY = 2880;
        refl.liveRes = "r.SetRes 5120x2880w";
        return true;
    };
    start(R"({"res_cmd":"5120x2880w"})");
    CHECK(!sink.pendingWinResize && refl.liveRes == "r.SetRes 5120x2880w", "11H deferred window resize did not apply");
    CHECK(refl.gusResX == 3840 && refl.gusResY == 2160 && refl.gusConfX == 3840 && refl.gusConfY == 2160,
          "11H synchronous OnViewportResized drift was not immediately restored");
    // Simulate a second deferred OnViewportResized tick right before SwapChain verifies at 5120x2880.
    refl.gusResX = refl.gusConfX = 5120;
    refl.gusResY = refl.gusConfY = 2880;
    sink.snap.swapchainWidth = 5120;
    sink.snap.swapchainHeight = 2880;
    tick();
    CHECK(sink.snap.state == "recording" && sink.lastAckApplied &&
          refl.gusResX == 3840 && refl.gusResY == 2160 && refl.gusConfX == 3840 && refl.gusConfY == 2160,
          "11H verify-time OnViewportResized drift was not restored");
    // Restore to wf (where UE5 OnViewportResized does NOT fire back) and verify baseline origResCmd was preserved.
    refl.gusResX = refl.gusConfX = 5120;
    refl.gusResY = refl.gusConfY = 2880;
    CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && !ctrl.HasSavedOrDeferredState() &&
          refl.liveRes == "r.SetRes 3840x2160wf" && ctrl.HasPostRestoreGusGuard() &&
          refl.gusResX == 3840 && refl.gusResY == 2160 && refl.gusConfX == 3840 && refl.gusConfY == 2160,
          "11H restore lost pre-resize origResCmd or left GUS poisoned at 5120x2880");
    // Delayed post-EndSession OnViewportResized drift at 5120x2880 must be swept by SyncGusDisplay.
    refl.gusResX = refl.gusConfX = 5120;
    refl.gusResY = refl.gusConfY = 2880;
    auto syncSig = std::make_shared<RestoreIdleSignal>();
    GtWorkItem syncItem{};
    syncItem.action = GtWorkItem::Action::SyncGusDisplay;
    syncItem.sessionId = sink.snap.sessionId;
    syncItem.doneSignal = syncSig;
    ctrl.EnqueueWork(std::move(syncItem));
    tick();
    CHECK(WaitForSingleObject(static_cast<HANDLE>(syncSig->hEvt), 0) == WAIT_OBJECT_0 &&
          refl.gusResX == 3840 && refl.gusConfX == 3840 && ctrl.HasPostRestoreGusGuard(),
          "11H SyncGusDisplay failed to sweep delayed 5120x2880 drift");
    // A deliberate user change to a third resolution (2560x1440) must immediately disarm without overwriting!
    refl.gusResX = refl.gusConfX = 2560;
    refl.gusResY = refl.gusConfY = 1440;
    tick();
    CHECK(!ctrl.HasPostRestoreGusGuard() && refl.gusResX == 2560 && refl.gusResY == 1440,
          "11H post-restore guard overwrote deliberate user third-resolution change");

    // 11H-b: Starting an unrelated vsync-only session while PostRestoreGusGuard is active must flush & retire it.
    refl.menuRes = "r.SetRes 3840x2160wf";
    refl.liveRes = "r.SetRes 3840x2160wf";
    refl.gusResX = refl.gusConfX = 3840;
    refl.gusResY = refl.gusConfY = 2160;
    refl.gusMode = refl.gusConfMode = refl.gusPrefMode = 1;
    sink.snap.swapchainWidth = 3840;
    sink.snap.swapchainHeight = 2160;
    sink.pendingWinResize = false;
    sink.pendingWinW = sink.pendingWinH = 0;
    start(R"({"res_cmd":"5120x2880w"})");
    sink.snap.swapchainWidth = 5120;
    sink.snap.swapchainHeight = 2880;
    tick();
    CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && ctrl.HasPostRestoreGusGuard(),
          "11H-b failed to arm post-restore guard");
    refl.gusPrefMode = 0; // User changed preferred fullscreen mode to windowed before unrelated session
    start(R"({"vsync":0})");
    tick();
    CHECK(!ctrl.HasPostRestoreGusGuard() && refl.gusPrefMode == 0,
          "11H-b unrelated vsync-only session did not retire guard or mutated PreferredFullscreenMode");
    CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && refl.gusPrefMode == 0,
          "11H-b restoring unrelated session mutated PreferredFullscreenMode");

    // 11H-c: Pure deferred window resize (no origResCmd) captures tempWinW/H so third-resolution edits still disarm guard.
    refl.gusResX = refl.gusConfX = 3840;
    refl.gusResY = refl.gusConfY = 2160;
    sink.snap.swapchainWidth = 3840;
    sink.snap.swapchainHeight = 2160;
    sink.pendingWinResize = true;
    sink.pendingWinW = 5120;
    sink.pendingWinH = 2880;
    sink.onApplyPendingWinResize = [&](uint64_t, std::string&) {
        refl.gusResX = refl.gusConfX = 5120;
        refl.gusResY = refl.gusConfY = 2880;
        return true;
    };
    start(R"({})");
    tick();
    CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && ctrl.HasPostRestoreGusGuard(),
          "11H-c pure deferred window resize did not arm post-restore guard");
    // Drift at tempWinW/H (5120x2880) is swept back to 3840x2160.
    refl.gusResX = refl.gusConfX = 5120;
    refl.gusResY = refl.gusConfY = 2880;
    tick();
    CHECK(refl.gusResX == 3840 && refl.gusResY == 2160 && ctrl.HasPostRestoreGusGuard(),
          "11H-c did not sweep delayed drift matching tempWinW/H");
    // Third resolution (2560x1440) disarms guard cleanly because tempWinW/H populated the size filter!
    refl.gusResX = refl.gusConfX = 2560;
    refl.gusResY = refl.gusConfY = 1440;
    tick();
    CHECK(!ctrl.HasPostRestoreGusGuard() && refl.gusResX == 2560 && refl.gusResY == 1440,
          "11H-c guard without origResCmd lacked size filter and overwrote third resolution");

    // 11H-d (Astra P1-03): User selects a third resolution (2560x1440) *before* the FIRST restore
    // (during Recording / Draining). Restore must NOT revert live r.SetRes or overwrite GUS back to 3840x2160!
    refl.menuRes = "r.SetRes 3840x2160wf";
    refl.liveRes = "r.SetRes 3840x2160wf";
    refl.gusResX = refl.gusConfX = 3840;
    refl.gusResY = refl.gusConfY = 2160;
    sink.snap.swapchainWidth = 3840;
    sink.snap.swapchainHeight = 2160;
    sink.pendingWinResize = false;
    sink.pendingWinW = sink.pendingWinH = 0;
    start(R"({"res_cmd":"5120x2880w"})");
    sink.snap.swapchainWidth = 5120;
    sink.snap.swapchainHeight = 2880;
    tick();
    // Simulate user changing settings in-menu to 2560x1440 before stop/restore runs.
    refl.liveRes = "r.SetRes 2560x1440wf";
    refl.gusResX = refl.gusConfX = 2560;
    refl.gusResY = refl.gusConfY = 1440;
    CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && !ctrl.HasPostRestoreGusGuard() &&
          refl.liveRes == "r.SetRes 2560x1440wf" &&
          refl.gusResX == 2560 && refl.gusResY == 1440 &&
          refl.gusConfX == 2560 && refl.gusConfY == 1440,
          "11H-d pre-restore user third-resolution choice was overwritten on first restore");

    // 11H-e (Astra F-P1-01): Combined real HWND + CaptureWindowSession + EngineGtController third-resolution takeover.
    // Even after a real HWND resize to 5120x2880 (or 1600x900) and a WM_SIZE->OnViewportResized callback,
    // EndSession(&ovr) must NOT snap the HWND back to origWinRect (1280x720) when user switched to 1024x576w!
    {
        struct VpCbCtx { DirectMockReflection* r; bool enabled; } vpCtx{ &refl, false };
        WNDCLASSW wc{};
        wc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            if (m == WM_SIZE) {
                auto* c = reinterpret_cast<VpCbCtx*>(GetWindowLongPtrW(h, GWLP_USERDATA));
                if (c && c->enabled && LOWORD(l) > 0 && HIWORD(l) > 0) {
                    c->r->gusResX = c->r->gusConfX = static_cast<int32_t>(LOWORD(l));
                    c->r->gusResY = c->r->gusConfY = static_cast<int32_t>(HIWORD(l));
                }
            }
            return DefWindowProcW(h, m, w, l);
        };
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"UECap_11He_TakeoverWnd";
        RegisterClassW(&wc);
        RECT wr{ 0, 0, 1280, 720 };
        AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"11He", WS_OVERLAPPEDWINDOW,
                                    40, 40, wr.right - wr.left, wr.bottom - wr.top,
                                    nullptr, nullptr, wc.hInstance, nullptr);
        CHECK(hwnd != nullptr, "11H-e CreateWindowExW failed");
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&vpCtx));
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }

        CaptureWindowSession winSess;
        std::string wErr;
        CHECK(winSess.BeginSession(hwnd, 1600, 900, "current", true, 1280, 720, wErr, false),
              ("11H-e BeginSession failed: " + wErr).c_str());
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }

        refl.menuRes = "r.SetRes 1280x720w";
        refl.liveRes = "r.SetRes 1280x720w";
        refl.gusResX = refl.gusConfX = 1280;
        refl.gusResY = refl.gusConfY = 720;
        refl.gusMode = refl.gusConfMode = refl.gusPrefMode = 2;
        sink.snap.swapchainWidth = 1280;
        sink.snap.swapchainHeight = 720;
        start(R"({"res_cmd":"1600x900w"})");
        sink.snap.swapchainWidth = 1600;
        sink.snap.swapchainHeight = 900;
        tick();

        // User chooses third resolution 1024x576 windowed mid-session.
        refl.liveRes = "r.SetRes 1024x576w";
        refl.gusResX = refl.gusConfX = 1024;
        refl.gusResY = refl.gusConfY = 576;
        refl.gusMode = 2;
        vpCtx.enabled = true;
        winSess.DisarmSizeLock();
        CHECK(ctrl.RestoreEngineStateSyncOnGameThread(), "11H-e GT restore failed");
        const auto to = ctrl.ConsumeUserDisplayTakeover(sink.snap.sessionId);
        CHECK(to.active && to.resX == 1024 && to.resY == 576, "11H-e missing UserDisplayTakeover");
        WindowRestoreOverride ovr{ to.active, to.resX, to.resY, to.mode };
        // F-P1-01 R2: First EndSession(&ovr) deferred from non-owner thread -> restorePending=true,
        // then retry EndSession() WITHOUT &ovr on owner thread MUST still preserve 1024x576!
        winSess.SetDeferCrossThreadEndSession(true);
        bool firstDeferredOk = true;
        std::thread([&]() {
            firstDeferredOk = winSess.EndSession(&ovr);
        }).join();
        CHECK(!firstDeferredOk && winSess.GetSnapshot().restorePending && winSess.GetSnapshot().usedUserTakeover,
              "11H-e deferred cross-thread EndSession(&ovr) did not persist takeover override");
        winSess.SetDeferCrossThreadEndSession(false);
        CHECK(winSess.EndSession(nullptr), "11H-e retry EndSession() without &ovr failed");
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        RECT cr{};
        GetClientRect(hwnd, &cr);
        CHECK((cr.right - cr.left) == 1024 && (cr.bottom - cr.top) == 576 &&
              refl.gusResX == 1024 && refl.gusResY == 576 &&
              !winSess.GetSnapshot().restorePending,
              "11H-e retry EndSession() snapped HWND or GUS back to orig 1280x720 instead of preserving 1024x576");
        // Verify subsequent same-PID session starts cleanly after persisted takeover cleared.
        CHECK(winSess.BeginSession(hwnd, 1280, 720, "current", true, 1024, 576, wErr, false),
              ("11H-e same-PID re-record BeginSession failed: " + wErr).c_str());
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        CHECK(winSess.EndSession(nullptr), "11H-e same-PID re-record EndSession failed");
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        GetClientRect(hwnd, &cr);
        CHECK((cr.right - cr.left) == 1024 && (cr.bottom - cr.top) == 576,
              "11H-e same-PID re-record did not restore back to 1024x576");
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }

    // 11H-f (Astra F-P2-09): Failed GUS restore (null CDO, write-ok + readback-fail, AND SyncGusDisplay failure)
    // MUST retain pending state and refuse premature clean completion!
    {
        refl.enableGusSnap = true;
        refl.forceNullGusCdo = false;
        refl.failGusReadback = false;
        refl.menuRes = "r.SetRes 3840x2160wf";
        refl.liveRes = "r.SetRes 3840x2160wf";
        refl.gusResX = refl.gusConfX = 3840;
        refl.gusResY = refl.gusConfY = 2160;
        refl.gusMode = refl.gusConfMode = refl.gusPrefMode = 1;
        sink.snap.swapchainWidth = 3840;
        sink.snap.swapchainHeight = 2160;
        start(R"({"res_cmd":"5120x2880w"})");
        sink.snap.swapchainWidth = 5120;
        sink.snap.swapchainHeight = 2880;
        tick();
        refl.gusResX = refl.gusConfX = 5120;
        refl.gusResY = refl.gusConfY = 2880;
        // Subcase 1: True null CDO during restore -> must retain pending state.
        refl.forceNullGusCdo = true;
        (void)ctrl.RestoreEngineStateSyncOnGameThread();
        CHECK(ctrl.HasSavedOrDeferredState(), "11H-f dropped pending GUS snapshot when CDO was null");
        refl.forceNullGusCdo = false;
        // Subcase 2: Write succeeds (returns true), but readback SnapshotGusDisplaySettings fails -> must STILL retain pending state!
        refl.failGusReadback = true;
        (void)ctrl.RestoreEngineStateSyncOnGameThread();
        CHECK(ctrl.HasSavedOrDeferredState(), "11H-f treated write-ok + readback-fail as restored!");
        refl.failGusReadback = false;
        CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && !ctrl.HasSavedOrDeferredState() &&
              refl.gusResX == 3840 && refl.gusResY == 2160 && ctrl.HasPostRestoreGusGuard(),
              "11H-f retry after readback recovered did not restore GUS to 3840x2160");
        // Subcase 3: Post-restore SyncGusDisplay surfaces pending state while queued AND on readback fail!
        refl.failGusReadback = true;
        GtWorkItem syncFailItem{};
        syncFailItem.action = GtWorkItem::Action::SyncGusDisplay;
        syncFailItem.sessionId = sink.snap.sessionId;
        ctrl.EnqueueWork(std::move(syncFailItem));
        CHECK(ctrl.HasSavedOrDeferredState(), "11H-f queued SyncGusDisplay did not surface pending restore before GT tick!");
        tick();
        CHECK(ctrl.HasSavedOrDeferredState(), "11H-f SyncGusDisplay readback failure did not surface pending restore!");
        refl.failGusReadback = false;
        GtWorkItem syncOkItem{};
        syncOkItem.action = GtWorkItem::Action::SyncGusDisplay;
        syncOkItem.sessionId = sink.snap.sessionId;
        ctrl.EnqueueWork(std::move(syncOkItem));
        CHECK(ctrl.HasSavedOrDeferredState(), "11H-f queued recovery SyncGusDisplay did not stay pending before GT tick");
        tick();
        CHECK(!ctrl.HasSavedOrDeferredState(), "11H-f SyncGusDisplay recovery did not clear pending restore");
        // Subcase 4 (F-P2-09 R3): OnReflectionDetaching while SyncGusDisplay is queued with a live waiter
        // MUST signal doneSignal ONLY AFTER promoting guard + syncing atomic pending flag, AND must preserve
        // temp/orig size filters across promotion so a user third-resolution menu edit while detached is NOT clobbered!
        {
            auto detachSig = std::make_shared<RestoreIdleSignal>();
            GtWorkItem syncDetachItem{};
            syncDetachItem.action = GtWorkItem::Action::SyncGusDisplay;
            syncDetachItem.sessionId = sink.snap.sessionId;
            syncDetachItem.doneSignal = detachSig;
            ctrl.EnqueueWork(std::move(syncDetachItem));
            CHECK(ctrl.HasSavedOrDeferredState(), "11H-f queued SyncGusDisplay before detach must be pending");
            std::atomic<bool> waiterSawPending{ false };
            std::atomic<bool> waiterWoke{ false };
            std::thread waiter([&]() {
                if (WaitForSingleObject(static_cast<HANDLE>(detachSig->hEvt), 3000u) == WAIT_OBJECT_0) {
                    waiterSawPending.store(ctrl.HasSavedOrDeferredState(), std::memory_order_release);
                    waiterWoke.store(true, std::memory_order_release);
                }
            });
            Sleep(10);
            ctrl.OnReflectionDetaching(&refl);
            waiter.join();
            CHECK(waiterWoke.load(std::memory_order_acquire) && waiterSawPending.load(std::memory_order_acquire) &&
                  ctrl.HasSavedOrDeferredState(),
                  "11H-f OnReflectionDetaching woke SyncGusDisplay waiter BEFORE pending deferred state was visible!");
            // Simulate user menu third-resolution edit (1920x1080) while detached: re-attached restore MUST preserve it!
            refl.gusResX = refl.gusConfX = 1920;
            refl.gusResY = refl.gusConfY = 1080;
            refl.gusMode = refl.gusConfMode = 2;
            ctrl.Attach(&refl, &sink);
            CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && !ctrl.HasSavedOrDeferredState() &&
                  refl.gusResX == 1920 && refl.gusResY == 1080,
                  "11H-f re-attached promoted deferred guard clobbered user third-resolution 1920x1080!");
            const auto detTakeover = ctrl.ConsumeUserDisplayTakeover(0);
            CHECK(detTakeover.active && detTakeover.resX == 1920 && detTakeover.resY == 1080,
                  "11H-f promoted deferred guard did not record user third-resolution takeover");
        }
        // Subcase 5 (F-P2-09 R3): Re-entrant unload while post-restore guard sweep fails readback
        // MUST preserve failed snapshot in m_deferredRestore on ScopedGtOpDepth unwind (not drop it)!
        {
            refl.menuRes = "r.SetRes 3840x2160wf";
            refl.liveRes = "r.SetRes 3840x2160wf";
            refl.gusResX = refl.gusConfX = 3840;
            refl.gusResY = refl.gusConfY = 2160;
            refl.gusMode = refl.gusConfMode = refl.gusPrefMode = 1;
            sink.snap.swapchainWidth = 3840;
            sink.snap.swapchainHeight = 2160;
            start(R"({"res_cmd":"5120x2880w"})");
            sink.snap.swapchainWidth = 5120;
            sink.snap.swapchainHeight = 2880;
            tick();
            refl.gusResX = refl.gusConfX = 5120;
            refl.gusResY = refl.gusConfY = 2880;
            CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && ctrl.HasPostRestoreGusGuard(),
                  "11H-f subcase 5 failed to arm post-restore guard");
            refl.failGusReadback = true;
            refl.onRestoreGusDisplay = [&]() {
                // Simulate re-entrant uninstall_mod firing from inside reflection during guard sweep!
                (void)ctrl.RequestOrRunUnloadRestoreOnGameThread();
            };
            GtWorkItem syncReentrant{};
            syncReentrant.action = GtWorkItem::Action::SyncGusDisplay;
            syncReentrant.sessionId = sink.snap.sessionId;
            ctrl.EnqueueWork(std::move(syncReentrant));
            tick();
            CHECK(ctrl.HasSavedOrDeferredState(),
                  "11H-f subcase 5 re-entrant unload unwind dropped failed post-restore guard snapshot!");
            refl.failGusReadback = false;
            CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && !ctrl.HasSavedOrDeferredState() &&
                  refl.gusResX == 3840 && refl.gusResY == 2160,
                  "11H-f subcase 5 recovery after re-entrant unload failed to restore 3840x2160");
        }
        // Subcase 6 (F-P2-09 R4): Guard expiry coinciding with re-entrant unload + readback failure MUST preserve
        // guard snapshot for ScopedGtOpDepth unwind instead of clearing it at expiry!
        {
            refl.menuRes = "r.SetRes 3840x2160wf";
            refl.liveRes = "r.SetRes 3840x2160wf";
            refl.gusResX = refl.gusConfX = 3840;
            refl.gusResY = refl.gusConfY = 2160;
            refl.gusMode = refl.gusConfMode = refl.gusPrefMode = 1;
            sink.snap.swapchainWidth = 3840;
            sink.snap.swapchainHeight = 2160;
            start(R"({"res_cmd":"5120x2880w"})");
            sink.snap.swapchainWidth = 5120;
            sink.snap.swapchainHeight = 2880;
            tick();
            refl.gusResX = refl.gusConfX = 5120;
            refl.gusResY = refl.gusConfY = 2880;
            CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && ctrl.HasPostRestoreGusGuard(),
                  "11H-f subcase 6 failed to arm post-restore guard");
            // Exhaust 7 of the 8 armed guard ticks so the very next tick hits remainingTicks == 0 expiry!
            for (int t = 0; t < 7; ++t) tick();
            CHECK(ctrl.HasPostRestoreGusGuard(), "11H-f subcase 6 guard expired earlier than expected");
            refl.failGusReadback = true;
            refl.onRestoreGusDisplay = [&]() {
                (void)ctrl.RequestOrRunUnloadRestoreOnGameThread();
            };
            tick(); // Final expiry sweep + re-entrant unload!
            CHECK(ctrl.HasSavedOrDeferredState(),
                  "11H-f subcase 6 guard expiry + re-entrant unload dropped failed snapshot!");
            refl.failGusReadback = false;
            CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && !ctrl.HasSavedOrDeferredState() &&
                  refl.gusResX == 3840 && refl.gusResY == 2160,
                  "11H-f subcase 6 recovery after expiry+reentry failed");
        }
        // Subcase 7 (F-P2-09 R4): Original live resolution (2560x1440) differs from pending GUS menu resolution
        // (3840x2160); live r.SetRes restores cleanly, first GUS restore fails readback, then GUS reads 2560x1440 ->
        // retry MUST preserve origWinW/H (2560x1440) filter and restore 3840x2160 instead of misclassifying as 3rd res!
        {
            refl.menuRes = "r.SetRes 3840x2160wf";
            refl.liveRes = "r.SetRes 2560x1440w";
            refl.gusResX = refl.gusConfX = 3840;
            refl.gusResY = refl.gusConfY = 2160;
            refl.gusMode = refl.gusConfMode = refl.gusPrefMode = 1;
            sink.snap.swapchainWidth = 2560;
            sink.snap.swapchainHeight = 1440;
            start(R"({"res_cmd":"5120x2880w"})");
            sink.snap.swapchainWidth = 5120;
            sink.snap.swapchainHeight = 2880;
            tick();
            refl.failGusReadback = true;
            (void)ctrl.RestoreEngineStateSyncOnGameThread();
            CHECK(ctrl.HasSavedOrDeferredState() && refl.liveRes == "r.SetRes 2560x1440w",
                  "11H-f subcase 7 should keep pending GUS restore after live r.SetRes restored 2560x1440");
            // Simulate viewport resize callback writing the restored live 2560x1440 into GUS before retry!
            refl.gusResX = refl.gusConfX = 2560;
            refl.gusResY = refl.gusConfY = 1440;
            refl.failGusReadback = false;
            CHECK(ctrl.RestoreEngineStateSyncOnGameThread() && !ctrl.HasSavedOrDeferredState() &&
                  refl.gusResX == 3840 && refl.gusResY == 2160,
                  "11H-f subcase 7 misclassified original live 2560x1440 as user third resolution and dropped 3840x2160 menu!");
        }
    }

    sink.pendingWinResize = false;
    sink.pendingWinW = sink.pendingWinH = 0;
    sink.onApplyPendingWinResize = nullptr;
    refl.enableGusSnap = false;
    return true;
}

bool TestCases11CAnd11E_ContinuousVramAndEviction() {
    std::printf("[TEST] Cases 11C & 11E: Continuous 2-96 GiB VRAM scaling, UC-5 eviction & conflicting frame-gen CVar rejection\n");
    DirectMockReflection refl;
    DirectMockSink sink;
    EngineGtController ctrl;
    ctrl.Attach(&refl, &sink);

    refl.cvars[L"r.VSync"] = 1;
    refl.cvars[L"t.MaxFPS"] = 71;
    refl.cvars[L"t.UnfocusedFrameRateLimit"] = 30;
    refl.cvars[L"r.ScreenPercentage"] = 75;
    refl.cvars[L"r.MaterialQualityLevel"] = 2;
    refl.cvars[L"r.SkeletalMeshLODBias"] = 1;
    refl.cvars[L"r.Streaming.LimitPoolSizeToVRAM"] = 0;

    uint64_t nextSid = 1;
    double simClock = 1.0;

    // Conflicting `disable_frame_gen:true` + non-zero `cvars["r.Streamline.DLSSG.Enable"]=1` MUST reject immediately!
    {
        sink.snap.sessionId = nextSid++;
        sink.snap.state     = "starting";
        sink.ackCount       = 0;
        ctrl.EnqueueWork({ GtWorkItem::Action::Apply, sink.snap.sessionId, 1,
                           R"({"disable_frame_gen":true,"cvars":{"r.Streamline.DLSSG.Enable":1}})" });
        ctrl.OnGameThreadCallback(true, simClock += 0.016);
        CHECK(sink.ackCount == 1 && !sink.lastAckApplied && Contains(sink.lastAckErr, "conflicting_frame_gen_cvar"),
              ("Expected conflicting_frame_gen_cvar rejection, got: " + sink.lastAckErr).c_str());
    }

    auto runApplyAndRestore = [&](const std::string& optsJson, double& outPool) {
        sink.snap.sessionId = nextSid++;
        sink.snap.state     = "starting";
        sink.ackCount       = 0;
        ctrl.EnqueueWork({ GtWorkItem::Action::Apply, sink.snap.sessionId, 1, optsJson });
        ctrl.OnGameThreadCallback(true, simClock += 0.016);
        outPool = refl.cvars[L"r.Streaming.PoolSize"];
        ctrl.RestoreEngineStateSyncOnGameThread();
    };

    double prevLow = 0.0, prevFlag = 0.0;
    for (double capMib : { 2048.0, 5632.0, 9728.0, 15360.0, 32768.0, 98304.0 }) {
        sink.snap.swapchainWidth  = 2560;
        sink.snap.swapchainHeight = 1440;
        sink.snap.swapchainFormat = "B8G8R8A8_UNORM";
        sink.snap.vramMib         = capMib;
        sink.snap.vramBudgetMib   = capMib;
        sink.snap.vramUsageMib    = std::floor(capMib * 0.30);
        refl.cvars[L"r.Streaming.PoolSize"] = std::floor(capMib * 0.20);

        double lowPool = 0.0, flagPool = 0.0;
        runApplyAndRestore(R"({"profile":"low_vram_safe","fixed_fps":60})", lowPool);
        runApplyAndRestore(R"({"profile":"flagship_max","fixed_fps":60})", flagPool);
        CHECK(lowPool >= 64.0 && lowPool <= std::floor(capMib * 0.20), "Invalid low_vram_safe pool");
        CHECK(flagPool > lowPool && flagPool <= std::floor(capMib * 0.55), "Invalid flagship_max pool");
        CHECK(lowPool > prevLow && flagPool > prevFlag, "PoolSize must scale strictly monotonically");
        prevLow = lowPool;
        prevFlag = flagPool;
    }

    sink.snap.swapchainWidth = 3840; sink.snap.swapchainHeight = 2160;
    sink.snap.vramMib = 49152; sink.snap.vramBudgetMib = 49152; sink.snap.vramUsageMib = 8192;
    refl.cvars[L"r.Streaming.PoolSize"] = 4096;
    double p512 = 0.0;
    runApplyAndRestore(R"({"fixed_fps":60,"cvars":{"r.Streaming.PoolSize":512}})", p512);
    CHECK(std::fabs(p512 - 512.0) < 0.01, "Explicit PoolSize=512 on 48 GiB must stay 512");

    for (const char* prof : { "low_vram_safe", "balanced_hq", "master_4k_native" }) {
        sink.snap.vramMib = 8192; sink.snap.vramBudgetMib = 8192; sink.snap.vramUsageMib = 8192;
        refl.cvars[L"r.Streaming.PoolSize"] = 1024;
        double p = 0.0;
        runApplyAndRestore(std::string("{\"profile\":\"") + prof + "\",\"set_res_4k\":false,\"fixed_fps\":60}", p);
        CHECK(std::fabs(p - 40.0) < 0.01, "Expected exact 40 MiB clamp (not 64!)");
    }
    sink.snap.vramMib = 6720; sink.snap.vramBudgetMib = 6720; sink.snap.vramUsageMib = 6720;
    refl.cvars[L"r.Streaming.PoolSize"] = 838;
    double p31 = 0.0;
    runApplyAndRestore(R"({"profile":"low_vram_safe","fixed_fps":60})", p31);
    CHECK(std::fabs(p31 - 31.0) < 0.01, "Expected exact 31 MiB clamp");

    sink.snap.vramUsageMib = 5926;
    refl.cvars[L"r.Streaming.PoolSize"] = 40;
    double p27 = 0.0;
    runApplyAndRestore(R"({"profile":"low_vram_safe","fixed_fps":60})", p27);
    CHECK(std::fabs(p27 - 27.0) < 0.01, "Expected exact 27 MiB clamp");

    sink.snap.swapchainWidth = 3840; sink.snap.swapchainHeight = 2160;
    sink.snap.swapchainFormat = "B8G8R8A8_UNORM"; sink.snap.swapchainColorSpace = 0;
    sink.snap.vramMib = 12282; sink.snap.vramBudgetMib = 11226; sink.snap.vramUsageMib = 11150;
    refl.cvars[L"r.Streaming.PoolSize"] = 4096;
    refl.cvars[L"r.Streaming.LimitPoolSizeToVRAM"] = 0;
    sink.snap.sessionId = nextSid++; sink.snap.state = "starting"; sink.ackCount = 0;
    ctrl.EnqueueWork({ GtWorkItem::Action::Apply, sink.snap.sessionId, 1, R"({"profile":"balanced_hq","fixed_fps":60})" });
    ctrl.OnGameThreadCallback(true, simClock += 0.016);
    CHECK(refl.cvars[L"r.Streaming.PoolSize"] < 4096 && std::fabs(refl.cvars[L"r.Streaming.LimitPoolSizeToVRAM"] - 1.0) < 0.01, "balanced_hq shrink");
    ctrl.OnGameThreadCallback(true, simClock += 0.016);
    CHECK(sink.ackCount == 0 && sink.snap.state == "starting", "Verify Tick 1 must wait");
    ctrl.OnGameThreadCallback(true, simClock += 0.016);
    CHECK(sink.ackCount == 0 && sink.snap.state == "starting", "Verify Tick 2 must wait");
    sink.snap.vramUsageMib = 7800;
    ctrl.OnGameThreadCallback(true, simClock += 0.016);
    CHECK(sink.ackCount == 1 && sink.snap.state == "recording", "Verify Tick 3 must unlock after eviction");
    ctrl.EnqueueWork({ GtWorkItem::Action::Restore, sink.snap.sessionId, 1, "" });
    ctrl.OnGameThreadCallback(true, simClock += 0.016);
    CHECK(std::fabs(refl.cvars[L"r.Streaming.PoolSize"] - 4096.0) < 0.01 &&
          std::fabs(refl.cvars[L"r.Streaming.LimitPoolSizeToVRAM"]) < 0.01, "11E rollback failed");

    sink.snap.vramUsageMib = 11180;
    sink.snap.sessionId = nextSid++; sink.snap.state = "starting"; sink.ackCount = 0;
    ctrl.EnqueueWork({ GtWorkItem::Action::Apply, sink.snap.sessionId, 1, R"({"profile":"balanced_hq","fixed_fps":60})" });
    ctrl.OnGameThreadCallback(true, simClock += 0.016);
    for (int vt = 1; vt <= 4; ++vt) {
        ctrl.OnGameThreadCallback(true, simClock += 0.016);
        CHECK(sink.ackCount == 0, "Expected settle wait on verify ticks 1..4");
    }
    ctrl.OnGameThreadCallback(true, simClock += 0.016);
    CHECK(sink.ackCount == 1 && sink.snap.state == "recording", "Verify Tick 5 bounded unlock failed");
    ctrl.RestoreEngineStateSyncOnGameThread();

    auto verifyGap = [&](const char* label, uint32_t scW, uint32_t scH, const char* fmt, int cs,
                         double tightFree, double ampleFree, const std::string& extraFields) -> bool
    {
        refl.cvars[L"r.Streaming.PoolSize"] = -1.0;
        sink.snap.swapchainWidth      = scW;
        sink.snap.swapchainHeight     = scH;
        sink.snap.swapchainFormat     = fmt;
        sink.snap.swapchainColorSpace = cs;
        sink.snap.vramUsageMib        = 11226.0 - tightFree;
        sink.snap.sessionId           = nextSid++;
        sink.snap.state               = "starting";
        sink.ackCount                 = 0;
        std::string opts = std::string("{\"profile\":\"balanced_hq\",\"fixed_fps\":60") + extraFields + "}";
        ctrl.EnqueueWork({ GtWorkItem::Action::Apply, sink.snap.sessionId, 1, opts });
        ctrl.OnGameThreadCallback(true, simClock += 0.016);
        CHECK(refl.cvars[L"r.Streaming.PoolSize"] > 0.0, label);
        ctrl.OnGameThreadCallback(true, simClock += 0.016);
        CHECK(sink.ackCount == 0 && sink.snap.state == "starting", label);
        sink.snap.vramUsageMib = 11226.0 - ampleFree;
        ctrl.OnGameThreadCallback(true, simClock += 0.016);
        CHECK(sink.ackCount == 1 && sink.snap.state == "recording", label);
        ctrl.EnqueueWork({ GtWorkItem::Action::Restore, sink.snap.sessionId, 1, "" });
        ctrl.OnGameThreadCallback(true, simClock += 0.016);
        CHECK(std::fabs(refl.cvars[L"r.Streaming.PoolSize"] - (-1.0)) < 0.01, "Expected rollback to exact -1 PoolSize");
        return true;
    };

    CHECK(verifyGap("4k_fp16_gap", 3840, 2160, "R16G16B16A16_FLOAT", 0, 250, 406, ""), "4k_fp16_gap");
    CHECK(verifyGap("1080p_to_4k_out", 1920, 1080, "B8G8R8A8_UNORM", 0, 200, 350, R"(,"output_width":3840,"output_height":2160)"), "1080p_to_4k_out");
    CHECK(verifyGap("4k_r10_to_8bit", 3840, 2160, "R10G10B10A2_UNORM", 0, 270, 360, R"(,"allow_10bit":false)"), "4k_r10_to_8bit");
    CHECK(verifyGap("4k_bool_temporal_aq", 3840, 2160, "B8G8R8A8_UNORM", 0, 265, 340, R"(,"temporal_aq":true)"), "4k_bool_temporal_aq");
    CHECK(verifyGap("4k_hdr10_default_tonemap", 3840, 2160, "R10G10B10A2_UNORM", 12, 270, 360, ""), "4k_hdr10_default_tonemap");
    CHECK(verifyGap("4k_hdr10_auto_cs_tonemap", 3840, 2160, "R10G10B10A2_UNORM", 12, 270, 360, R"(,"source_color_space":"auto")"), "4k_hdr10_auto_cs_tonemap");

    return true;
}

// --- Part C: Case 12D (`deploy.ps1` Fail-Closed Preflight, Atomic Swap Rollback & Upgrade Cleanup) ---

bool TestCase12D_DeployFailClosedAndAtomicSwap(
    const std::filesystem::path& repoRoot,
    const std::filesystem::path& binDir,
    const std::filesystem::path& workDir,
    const wchar_t*               validHostDllName = L"mock_ue4ss_exp.dll")
{
    std::printf("[TEST] Case 12D: deploy.ps1 4-scenario fail-closed preflight, locked-file rollback & legacy cleanup\n");
    const auto deployPs1 = repoRoot / L"deploy.ps1";

    // Scenario 1: Target UE4SS.dll is bad_abi -> MUST fail closed and touch ZERO files!
    {
        auto ue4ss = workDir / L"deploy_s1_bad_abi" / L"ue4ss";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(ue4ss / L"Mods");
        std::filesystem::copy_file(binDir / L"mock_ue4ss_bad_abi.dll", ue4ss / L"UE4SS.dll");
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\"";
        int rc = RunHiddenProcess(cmd);
        CHECK(rc != 0, "deploy.ps1 must fail on bad_abi UE4SS.dll without -Force");
        CHECK(!std::filesystem::exists(ue4ss / L"Mods" / L"UECapture" / L"dlls" / L"main.dll"), "bad_abi reject must not deploy main.dll");
    }

    // Scenario 2: Missing Python executable -> MUST fail closed (NOT silently skip preflight!)
    {
        auto ue4ss = workDir / L"deploy_s2_no_py" / L"ue4ss";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(ue4ss / L"Mods");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() +
                           L"\" -PythonExe \"Z:\\nonexistent_python_uecap.exe\"";
        int rc = RunHiddenProcess(cmd);
        CHECK(rc != 0, "deploy.ps1 must fail closed when Python preflight interpreter is missing");
        CHECK(!std::filesystem::exists(ue4ss / L"Mods" / L"UECapture" / L"dlls" / L"main.dll"), "Failed preflight must not deploy main.dll");
    }

    // Scenario 3: Locked existing `dlls/main.dll` -> deploy fails cleanly and leaves existing installation + mods.txt intact!
    {
        auto ue4ss = workDir / L"deploy_s3_locked" / L"ue4ss";
        auto dstMod = ue4ss / L"Mods" / L"UECapture";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(dstMod / L"dlls");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        {
            std::ofstream(dstMod / L"dlls" / L"main.dll") << "PREVIOUS_BINARY_SENTINEL";
            std::ofstream(ue4ss / L"Mods" / L"mods.txt") << "UECapture : 0\r\n";
        }
        HANDLE hLock = CreateFileW((dstMod / L"dlls" / L"main.dll").c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(hLock != INVALID_HANDLE_VALUE, "Failed to lock sentinel main.dll");
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\"";
        int rc = RunHiddenProcess(cmd);
        CloseHandle(hLock);
        CHECK(rc != 0, "deploy.ps1 must fail when live main.dll is exclusively locked");
        std::ifstream fDll(dstMod / L"dlls" / L"main.dll");
        std::string dllText((std::istreambuf_iterator<char>(fDll)), std::istreambuf_iterator<char>());
        CHECK(dllText == "PREVIOUS_BINARY_SENTINEL", "Locked-file failure corrupted existing main.dll!");
        std::ifstream fMods(ue4ss / L"Mods" / L"mods.txt");
        std::string modsText((std::istreambuf_iterator<char>(fMods)), std::istreambuf_iterator<char>());
        CHECK(Contains(modsText, "UECapture : 0"), "Locked-file failure mutated mods.txt!");
        CHECK(!std::filesystem::exists(ue4ss / L"Mods" / L"UECapture.__staging__"), "Leftover staging dir after failure");
        CHECK(!std::filesystem::exists(ue4ss / L"Mods" / L"UECapture.__backup__"), "Leftover backup dir after failure");
    }

    // Scenario 4: Clean upgrade from legacy Lua/bin install with valid UE4SS.dll -> removes legacy files, enables mods.txt!
    {
        auto ue4ss = workDir / L"deploy_s4_upgrade" / L"ue4ss";
        auto legacyMod = ue4ss / L"Mods" / L"UECapture";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(legacyMod / L"scripts");
        std::filesystem::create_directories(legacyMod / L"bin");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        {
            std::ofstream(legacyMod / L"scripts" / L"main.lua") << "-- stale\n";
            std::ofstream(legacyMod / L"scripts" / L"ue_capture_client.lua") << "-- stale\n";
            std::ofstream(legacyMod / L"bin" / L"ue_capture.dll") << "stale";
            std::ofstream(ue4ss / L"Mods" / L"mods.txt") << "UECapture : 0\r\n";
        }
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\"";
        std::string diag;
        int rc = RunHiddenProcess(cmd, 30000, &diag);
        CHECK(rc == 0, ("deploy.ps1 clean upgrade exited non-zero rc=" + std::to_string(rc) + " out=" + diag).c_str());
        CHECK(std::filesystem::is_regular_file(legacyMod / L"dlls" / L"main.dll"), "deploy.ps1 did not copy dlls/main.dll");
        CHECK(std::filesystem::is_regular_file(legacyMod / L"enabled.txt"), "deploy.ps1 did not copy enabled.txt");
        CHECK(!std::filesystem::exists(legacyMod / L"scripts" / L"main.lua"), "Stale scripts/main.lua was not removed!");
        CHECK(!std::filesystem::exists(legacyMod / L"scripts" / L"ue_capture_client.lua"), "Stale scripts/ue_capture_client.lua was not removed!");
        CHECK(!std::filesystem::exists(legacyMod / L"bin" / L"ue_capture.dll"), "Stale bin/ue_capture.dll was not removed!");
        CHECK(!std::filesystem::exists(ue4ss / L"Mods" / L"UECapture.__staging__"), "Leftover staging dir");
        CHECK(!std::filesystem::exists(ue4ss / L"Mods" / L"UECapture.__backup__"), "Leftover backup dir");

        std::ifstream ifs(ue4ss / L"Mods" / L"mods.txt");
        std::string modsTxt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(Contains(modsTxt, "UECapture : 1"), ("mods.txt not enabled: " + modsTxt).c_str());
    }

    // Scenario 5 (Round-3 P1 #10): Official v3.0.1 flat layout (`Binaries\Win64\UE4SS.dll` + `Mods`, NO `ue4ss\` wrapper!)
    {
        auto gameRoot = workDir / L"deploy_s5_flat_v301";
        auto flatWin64 = gameRoot / L"TestGame" / L"Binaries" / L"Win64";
        std::filesystem::remove_all(gameRoot);
        std::filesystem::create_directories(flatWin64 / L"Mods");
        std::filesystem::copy_file(binDir / L"mock_ue4ss_v301.dll", flatWin64 / L"UE4SS.dll");
        {
            std::ofstream(flatWin64 / L"Mods" / L"mods.txt") << "Keybinds : 1\r\nUECapture : 0\r\n";
        }
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + gameRoot.wstring() + L"\"";
        std::string diag;
        int rc = RunHiddenProcess(cmd, 30000, &diag);
        CHECK(rc == 0, ("deploy.ps1 failed on official v3.0.1 flat Binaries\\Win64 layout! rc=" + std::to_string(rc) + " out=" + diag).c_str());
        CHECK(std::filesystem::is_regular_file(flatWin64 / L"Mods" / L"UECapture" / L"dlls" / L"main.dll"),
              "deploy.ps1 did not deploy main.dll into flat v3.0.1 Mods\\UECapture");
        std::ifstream ifs(flatWin64 / L"Mods" / L"mods.txt");
        std::string modsTxt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(Contains(modsTxt, "UECapture : 1") && Contains(modsTxt, "Keybinds : 1"),
              ("Flat v3.0.1 mods.txt corrupted: " + modsTxt).c_str());
    }

    // Scenario 6 (Round-3 P1 #10): Interrupted prior deployment recovery (`UECapture` absent, ONLY `UECapture.__backup__`
    // + `mods.txt.__backup__` + `UECapture.__txn__` present) -> MUST recover original backup & user files instead of deleting!
    {
        auto ue4ss = workDir / L"deploy_s6_interrupted_recovery" / L"ue4ss";
        auto modsDir = ue4ss / L"Mods";
        auto backupMod = modsDir / L"UECapture.__backup__";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(backupMod / L"dlls");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        {
            std::ofstream(backupMod / L"dlls" / L"main.dll") << "OLD_MAIN";
            std::ofstream(backupMod / L"user_custom_preset.json") << "{\"keep\":true}";
            std::ofstream(modsDir / L"mods.txt.__backup__") << "OtherMod : 1\r\nUECapture : 0\r\n";
            std::ofstream(modsDir / L"UECapture.__txn__") << "commit";
        }
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\"";
        std::string diag;
        int rc = RunHiddenProcess(cmd, 30000, &diag);
        CHECK(rc == 0, ("deploy.ps1 interrupted-backup recovery failed! rc=" + std::to_string(rc) + " out=" + diag).c_str());
        CHECK(std::filesystem::is_regular_file(modsDir / L"UECapture" / L"dlls" / L"main.dll"),
              "Recovered deploy missing new dlls/main.dll");
        CHECK(std::filesystem::is_regular_file(modsDir / L"UECapture" / L"user_custom_preset.json"),
              "Interrupted deploy deleted unique backup instead of preserving user_custom_preset.json!");
        std::ifstream ifs(modsDir / L"mods.txt");
        std::string modsTxt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(Contains(modsTxt, "OtherMod : 1") && Contains(modsTxt, "UECapture : 1"),
              ("Interrupted mods.txt recovery failed: " + modsTxt).c_str());
        CHECK(!std::filesystem::exists(modsDir / L"UECapture.__txn__") &&
              !std::filesystem::exists(modsDir / L"UECapture.__backup__") &&
              !std::filesystem::exists(modsDir / L"mods.txt.__backup__"),
              "Leftover transaction/backup artifacts after clean recovery");
    }

    // Scenario 6e (Astra F-P2-25): Fresh install interrupted after promoting staging dir and before committing.
    // (A) When EVERY file in Mods/UECapture is cryptographically proven to match stagedFiles SHA-256 -> removes partial dir cleanly!
    // (B) When an unowned user file OR externally replaced main.dll appears after crash -> MUST fail closed and PRESERVE user files!
    {
        auto ue4ss = workDir / L"deploy_s6e_fresh_partial" / L"ue4ss";
        auto modsDir = ue4ss / L"Mods";
        auto dstMod = modsDir / L"UECapture";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(dstMod / L"dlls");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        // SHA-256("PARTIAL_NEW") = B7D0A7F157E2F7C5CECEB65686239D5D2F1C1D249218B5B87A612FB0D0B10B32 (computed via PowerShell in-situ or known constant)
        // Use empty file ("") -> SHA-256 = E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855 for exact deterministic test!
        const char* kEmptySha = "E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855";
        {
            std::ofstream(dstMod / L"dlls" / L"main.dll", std::ios::binary);
            std::ofstream(dstMod / L"enabled.txt", std::ios::binary);
            std::ofstream(modsDir / L"UECapture.__txn__")
                << "{\"stage\":\"committing\",\"preExisted\":false,\"targetDllSha\":\"" << kEmptySha
                << "\",\"hadModsTxt\":false,\"stagedFiles\":{\"dlls\\\\main.dll\":\"" << kEmptySha
                << "\",\"enabled.txt\":\"" << kEmptySha << "\"}}";
        }
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\"";
        std::string diag;
        int rc = RunHiddenProcess(cmd, 30000, &diag);
        CHECK(rc == 0, ("deploy.ps1 Scenario 6e(A) proven fresh-install partial recovery failed! rc=" + std::to_string(rc) + " out=" + diag).c_str());
        CHECK(std::filesystem::is_regular_file(dstMod / L"dlls" / L"main.dll") &&
              std::filesystem::file_size(dstMod / L"dlls" / L"main.dll") > 0 &&
              !std::filesystem::exists(modsDir / L"UECapture.__txn__"),
              "deploy.ps1 Scenario 6e(A) missing clean deploy or left txn marker");
    }
    {
        // Scenario 6f (Astra F-P2-25 P1): Fresh-install recovery MUST refuse deletion and preserve newly added user_custom_preset.json
        // AND externally replaced main.dll (SHA != targetDllSha), even with -Force!
        auto ue4ss = workDir / L"deploy_s6f_fresh_conflict" / L"ue4ss";
        auto modsDir = ue4ss / L"Mods";
        auto dstMod = modsDir / L"UECapture";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(dstMod / L"dlls");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        const char* kEmptySha = "E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855";
        {
            std::ofstream(dstMod / L"dlls" / L"main.dll", std::ios::binary) << "USER_REPLACED_DLL";
            std::ofstream(dstMod / L"user_custom_preset.json", std::ios::binary) << "{\"keep\":true}";
            std::ofstream(modsDir / L"UECapture.__txn__")
                << "{\"stage\":\"committing\",\"preExisted\":false,\"targetDllSha\":\"" << kEmptySha
                << "\",\"hadModsTxt\":false,\"stagedFiles\":{\"dlls\\\\main.dll\":\"" << kEmptySha << "\"}}";
        }
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\" -Force";
        std::string diag;
        int rc = RunHiddenProcess(cmd, 30000, &diag);
        CHECK(rc != 0, ("deploy.ps1 Scenario 6f MUST fail closed on unowned/modified files during fresh-install recovery! out=" + diag).c_str());
        CHECK(std::filesystem::is_regular_file(dstMod / L"user_custom_preset.json"),
              "deploy.ps1 Scenario 6f DELETED user_custom_preset.json during fresh-install recovery!");
        std::ifstream dllIfs(dstMod / L"dlls" / L"main.dll", std::ios::binary);
        std::string dllBody((std::istreambuf_iterator<char>(dllIfs)), std::istreambuf_iterator<char>());
        CHECK(dllBody == "USER_REPLACED_DLL",
              "deploy.ps1 Scenario 6f overwrote/deleted externally replaced main.dll!");
        CHECK(std::filesystem::exists(modsDir / L"UECapture.__txn__"),
              "deploy.ps1 Scenario 6f cleared txn marker despite conflict!");
        std::printf("[Case 12D] Scenario 6e+6f fresh-install ownership proof & user-file preservation PASS\n");
    }

    // Scenario 6b (Round-4 P1 #10): Interrupted BEFORE commit marker (partial `mods.txt.__backup_tmp__` AND stale
    // uncommitted `mods.txt.__backup__` present WITHOUT `UECapture.__txn__`, while live `mods.txt` is intact) ->
    // MUST NEVER overwrite healthy live `mods.txt` with partial/stale backup!
    {
        auto ue4ss = workDir / L"deploy_s6b_partial_backup" / L"ue4ss";
        auto modsDir = ue4ss / L"Mods";
        auto dstMod = modsDir / L"UECapture";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(dstMod / L"dlls");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        {
            std::ofstream(dstMod / L"dlls" / L"main.dll") << "OLD_MAIN";
            std::ofstream(modsDir / L"mods.txt") << "HealthyMod : 1\r\nUECapture : 0\r\n";
            std::ofstream(modsDir / L"mods.txt.__backup_tmp__") << "CORRUPT_HALF";
            std::ofstream(modsDir / L"mods.txt.__backup__") << "STALE_NO_TXN";
        }
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\"";
        std::string diag;
        int rc = RunHiddenProcess(cmd, 30000, &diag);
        CHECK(rc == 0, ("deploy.ps1 Scenario 6b (partial backup without txn marker) failed! rc=" + std::to_string(rc) + " out=" + diag).c_str());
        std::ifstream ifs(modsDir / L"mods.txt");
        std::string modsTxt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(Contains(modsTxt, "HealthyMod : 1") && Contains(modsTxt, "UECapture : 1") &&
              !Contains(modsTxt, "CORRUPT_HALF") && !Contains(modsTxt, "STALE_NO_TXN"),
              ("Scenario 6b overwrote healthy live mods.txt with uncommitted backup: " + modsTxt).c_str());
        CHECK(!std::filesystem::exists(modsDir / L"mods.txt.__backup_tmp__") &&
              !std::filesystem::exists(modsDir / L"mods.txt.__backup__"),
              "Scenario 6b left backup scratch files behind");
    }

    // Scenario 6c (Round-4 P1 #10): Commit AND rollback BOTH fail (`mods.txt` locked with FILE_SHARE_READ so
    // `File.Copy` succeeds, `File.Replace` fails, AND rollback `File.Replace` ALSO fails!) ->
    // MUST preserve `UECapture.__txn__` AND `mods.txt.__backup__` on disk so subsequent retry after unlock recovers cleanly!
    {
        auto ue4ss = workDir / L"deploy_s6c_rollback_fail" / L"ue4ss";
        auto modsDir = ue4ss / L"Mods";
        auto dstMod = modsDir / L"UECapture";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(dstMod / L"dlls");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        {
            std::ofstream(dstMod / L"dlls" / L"main.dll") << "OLD_MAIN";
            std::ofstream(dstMod / L"user_custom_preset.json") << "{\"keep_6c\":true}";
            std::ofstream(modsDir / L"mods.txt") << "LockedOtherMod : 1\r\nUECapture : 0\r\n";
        }
        HANDLE hLockModsTxt = CreateFileW(
            (modsDir / L"mods.txt").c_str(),
            GENERIC_READ,
            FILE_SHARE_READ, // Allows Read/Copy, blocks File.Replace on BOTH commit AND rollback!
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        CHECK(hLockModsTxt != INVALID_HANDLE_VALUE, "Failed to open FILE_SHARE_READ lock on mods.txt");

        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\"";
        int rcFail = RunHiddenProcess(cmd);
        CHECK(rcFail != 0, "deploy.ps1 Scenario 6c MUST fail when mods.txt replace is blocked!");
        CHECK(std::filesystem::exists(modsDir / L"UECapture.__txn__"),
              "Scenario 6c cleared UECapture.__txn__ despite incomplete rollback!");
        CHECK(std::filesystem::exists(modsDir / L"mods.txt.__backup__"),
              "Scenario 6c deleted mods.txt.__backup__ despite incomplete rollback!");

        CloseHandle(hLockModsTxt);

        // Retry after releasing lock -> MUST recover cleanly and complete upgrade!
        std::string diagRetry;
        const auto retryStartMs = GetTickCount64();
        int rcRetry = RunHiddenProcess(cmd, 30000, &diagRetry);
        std::printf("[Case 12D] Scenario 6c retry after unlock rc=%d elapsed_ms=%llu\n",
                    rcRetry, static_cast<unsigned long long>(GetTickCount64() - retryStartMs));
        CHECK(rcRetry == 0, ("deploy.ps1 Scenario 6c retry after unlock failed! rc=" + std::to_string(rcRetry) + " out=" + diagRetry).c_str());
        CHECK(std::filesystem::is_regular_file(dstMod / L"user_custom_preset.json"),
              "Scenario 6c lost user_custom_preset.json after recovery!");
        std::ifstream ifs(modsDir / L"mods.txt");
        std::string modsTxt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(Contains(modsTxt, "LockedOtherMod : 1") && Contains(modsTxt, "UECapture : 1"),
              ("Scenario 6c mods.txt not recovered properly: " + modsTxt).c_str());
        CHECK(!std::filesystem::exists(modsDir / L"UECapture.__txn__") &&
              !std::filesystem::exists(modsDir / L"UECapture.__backup__") &&
              !std::filesystem::exists(modsDir / L"mods.txt.__backup__"),
              "Scenario 6c left backup/txn artifacts after clean retry");
    }

    // Scenario 6d (Round-5 P1 #10): Interrupted AFTER commit succeeded (`UECapture.__txn__` == "committed", live
    // `UECapture` & `mods.txt` already updated, leftover `UECapture.__backup__` + `mods.txt.__backup__` present) ->
    // MUST finish post-commit cleanup cleanly WITHOUT rolling back committed state or blocking upgrade!
    {
        auto ue4ss = workDir / L"deploy_s6d_committed_cleanup" / L"ue4ss";
        auto modsDir = ue4ss / L"Mods";
        auto dstMod = modsDir / L"UECapture";
        auto backupMod = modsDir / L"UECapture.__backup__";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(dstMod / L"dlls");
        std::filesystem::create_directories(backupMod / L"dlls");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        {
            std::ofstream(dstMod / L"dlls" / L"main.dll") << "COMMITTED_NEW_MAIN";
            std::ofstream(dstMod / L"committed_user.json") << "{\"committed\":true}";
            std::ofstream(backupMod / L"dlls" / L"main.dll") << "STALE_OLD_MAIN";
            std::ofstream(modsDir / L"mods.txt") << "CommittedOtherMod : 1\r\nUECapture : 1\r\n";
            std::ofstream(modsDir / L"mods.txt.__backup__") << "StaleOldMod : 1\r\nUECapture : 0\r\n";
            std::ofstream(modsDir / L"UECapture.__txn__") << "committed";
        }
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\"";
        std::string diag;
        int rc = RunHiddenProcess(cmd, 30000, &diag);
        CHECK(rc == 0, ("deploy.ps1 Scenario 6d (interrupted post-commit cleanup) failed! rc=" + std::to_string(rc) + " out=" + diag).c_str());
        CHECK(std::filesystem::is_regular_file(dstMod / L"committed_user.json"),
              "Scenario 6d rolled back committed live directory instead of completing post-commit cleanup!");
        std::ifstream ifs(modsDir / L"mods.txt");
        std::string modsTxt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(Contains(modsTxt, "CommittedOtherMod : 1") && Contains(modsTxt, "UECapture : 1") &&
              !Contains(modsTxt, "StaleOldMod"),
              ("Scenario 6d rolled back committed mods.txt instead of finishing cleanup: " + modsTxt).c_str());
        CHECK(!std::filesystem::exists(modsDir / L"UECapture.__txn__") &&
              !std::filesystem::exists(modsDir / L"UECapture.__backup__") &&
              !std::filesystem::exists(modsDir / L"mods.txt.__backup__"),
              "Scenario 6d left backup/txn artifacts behind");
    }

    // Scenario 6e (Round-5 P1 #10): Failed transaction recovery WITH `-Force` -> `-Force` MUST ONLY affect ABI
    // preflight and MUST NEVER bypass filesystem transaction recovery failure or delete unrecovered backups!
    {
        auto ue4ss = workDir / L"deploy_s6e_force_recovery_fail" / L"ue4ss";
        auto modsDir = ue4ss / L"Mods";
        auto dstMod = modsDir / L"UECapture";
        auto backupMod = modsDir / L"UECapture.__backup__";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(dstMod / L"dlls");
        std::filesystem::create_directories(backupMod / L"dlls");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        {
            std::ofstream(dstMod / L"dlls" / L"main.dll") << "PARTIAL_LIVE";
            std::ofstream(backupMod / L"dlls" / L"main.dll") << "ORIG_BACKUP";
            std::ofstream(backupMod / L"preserve_6e.json") << "{\"keep_6e\":true}";
            std::ofstream(modsDir / L"mods.txt") << "PartialMods : 1\r\nUECapture : 1\r\n";
            std::ofstream(modsDir / L"mods.txt.__backup__") << "OriginalMod6e : 1\r\nUECapture : 0\r\n";
            std::ofstream(modsDir / L"UECapture.__txn__") << "committing";
        }
        HANDLE hLockModsTxt = CreateFileW(
            (modsDir / L"mods.txt").c_str(),
            GENERIC_READ,
            FILE_SHARE_READ,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        CHECK(hLockModsTxt != INVALID_HANDLE_VALUE, "Scenario 6e failed to lock mods.txt");

        std::wstring cmdForce = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                                deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\" -Force";
        int rcForce = RunHiddenProcess(cmdForce);
        CHECK(rcForce != 0, "deploy.ps1 -Force MUST still fail hard when transaction recovery fails!");
        CHECK(std::filesystem::exists(modsDir / L"UECapture.__txn__"),
              "Scenario 6e -Force deleted UECapture.__txn__ despite failed recovery!");
        CHECK(std::filesystem::exists(modsDir / L"mods.txt.__backup__"),
              "Scenario 6e -Force deleted mods.txt.__backup__ despite failed recovery!");

        CloseHandle(hLockModsTxt);

        std::wstring cmdRetry = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                                deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\"";
        std::string diagRetry;
        int rcRetry = RunHiddenProcess(cmdRetry, 30000, &diagRetry);
        CHECK(rcRetry == 0, ("Scenario 6e retry after unlock failed! rc=" + std::to_string(rcRetry) + " out=" + diagRetry).c_str());
        CHECK(std::filesystem::is_regular_file(dstMod / L"preserve_6e.json"),
              "Scenario 6e lost backup user file after recovery!");
        std::ifstream ifs(modsDir / L"mods.txt");
        std::string modsTxt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(Contains(modsTxt, "OriginalMod6e : 1") && Contains(modsTxt, "UECapture : 1"),
              ("Scenario 6e failed to recover OriginalMod6e from backup: " + modsTxt).c_str());
    }

    // Scenario 7: Valid 0-byte empty & whitespace-only `Mods/mods.txt` + legacy Lua/bin upgrade inside a bracketed path (`[UE5]`)
    {
        auto ue4ss = workDir / L"deploy_s7_empty_mods_[UE5]" / L"ue4ss";
        auto modsDir = ue4ss / L"Mods";
        auto dstMod = modsDir / L"UECapture";
        std::filesystem::remove_all(ue4ss.parent_path());
        std::filesystem::create_directories(dstMod / L"scripts");
        std::filesystem::create_directories(dstMod / L"bin");
        std::filesystem::copy_file(binDir / validHostDllName, ue4ss / L"UE4SS.dll");
        {
            std::ofstream(dstMod / L"scripts" / L"main.lua") << "-- legacy lua";
            std::ofstream(dstMod / L"scripts" / L"ue_capture_client.lua") << "-- legacy client";
            std::ofstream(dstMod / L"bin" / L"ue_capture.dll") << "LEGACY_BIN";
            // Explicitly create 0-byte empty Mods/mods.txt
            std::ofstream emptyMods(modsDir / L"mods.txt", std::ios::binary | std::ios::trunc);
        }
        CHECK(std::filesystem::file_size(modsDir / L"mods.txt") == 0, "Scenario 7 expected 0-byte mods.txt");

        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           deployPs1.wstring() + L"\" -GameOrUe4ssDir \"" + ue4ss.wstring() + L"\"";
        std::string diag;
        int rc = RunHiddenProcess(cmd, 30000, &diag);
        CHECK(rc == 0, ("deploy.ps1 Scenario 7 (0-byte mods.txt + bracket path) failed! rc=" + std::to_string(rc) + " out=" + diag).c_str());
        CHECK(std::filesystem::is_regular_file(dstMod / L"dlls" / L"main.dll") &&
              std::filesystem::is_regular_file(dstMod / L"enabled.txt"),
              "Scenario 7 did not deploy pure C++ mod files!");
        CHECK(!std::filesystem::exists(dstMod / L"scripts" / L"main.lua") &&
              !std::filesystem::exists(dstMod / L"scripts" / L"ue_capture_client.lua") &&
              !std::filesystem::exists(dstMod / L"bin" / L"ue_capture.dll"),
              "Scenario 7 failed to clean legacy Lua/bin artifacts!");
        {
            std::ifstream ifs(modsDir / L"mods.txt", std::ios::binary);
            std::string modsTxt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            CHECK(modsTxt == "UECapture : 1\r\n", ("Scenario 7 unexpected mods.txt content: [" + modsTxt + "]").c_str());
        }

        // Also verify whitespace-only mods.txt produces clean "UECapture : 1\r\n" without leading blank lines!
        {
            std::ofstream wsMods(modsDir / L"mods.txt", std::ios::binary | std::ios::trunc);
            wsMods << "   \r\n\t\r\n";
        }
        diag.clear();
        int rcWs = RunHiddenProcess(cmd, 30000, &diag);
        CHECK(rcWs == 0, ("deploy.ps1 Scenario 7 (whitespace-only mods.txt) failed! rc=" + std::to_string(rcWs) + " out=" + diag).c_str());
        {
            std::ifstream ifs(modsDir / L"mods.txt", std::ios::binary);
            std::string modsTxt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            CHECK(modsTxt == "UECapture : 1\r\n", ("Scenario 7 whitespace mods.txt content mismatch: [" + modsTxt + "]").c_str());
        }
    }
    return true;
}

// --- Part D: Case 12E (`EarlyObserver` LateAttachFallback Timeout & Reentry Safety) ---

bool TestCase12E_LateProbeTimeoutSafety(const std::filesystem::path& mainDll, const std::filesystem::path& workDir) {
    std::printf("[TEST] Case 12E: EarlyObserver LateAttachFallback timeout heap-state safety, reentry rejection & drain\n");
    HMODULE hMod = LoadLibraryW(mainDll.c_str());
    CHECK(hMod != nullptr, "Failed to load main.dll");

    using PFN_Init            = int(__cdecl*)(const wchar_t*);
    using PFN_Shut            = void(__cdecl*)();
    using PFN_SetDelay        = void(__cdecl*)(uint32_t);
    using PFN_RunLate         = int(__cdecl*)(int, uint32_t);
    using PFN_SetShutDrainMs  = void(__cdecl*)(uint32_t);

    auto fnInit          = reinterpret_cast<PFN_Init>(GetProcAddress(hMod, "uecap_initialize"));
    auto fnShut          = reinterpret_cast<PFN_Shut>(GetProcAddress(hMod, "uecap_shutdown"));
    auto fnSetDelay      = reinterpret_cast<PFN_SetDelay>(GetProcAddress(hMod, "uecap_set_late_probe_delay_ms_for_test"));
    auto fnRunLate       = reinterpret_cast<PFN_RunLate>(GetProcAddress(hMod, "uecap_run_late_probe_for_test"));
    auto fnSetShutDrain  = reinterpret_cast<PFN_SetShutDrainMs>(GetProcAddress(hMod, "uecap_set_shutdown_probe_drain_timeout_ms_for_test"));
    CHECK(fnInit && fnShut && fnSetDelay && fnRunLate && fnSetShutDrain, "Missing late-probe test exports");

    fnInit(workDir.c_str());
    fnSetDelay(500); // Exceeds 150ms wait budget!
    int rc1 = fnRunLate(1, 150);
    CHECK(rc1 == 0, "Delayed 500ms late probe must time out at 150ms and return 0 cleanly");
    // Re-enter immediately while previous probe thread is still sleeping in heap shared_ptr state:
    int rc2 = fnRunLate(1, 150);
    CHECK(rc2 == 0, "Competing second late probe while first is still active must be rejected without interleaving");

    // Round-3 P1 #1: Shutdown with short drain budget WHILE old probe is still draining, then immediately restart!
    // Must NOT latch late fallback as permanently done; once old probe exits, worker retries cleanly!
    fnSetShutDrain(25);
    fnShut();
    fnSetDelay(0); // Next generation probe runs normally once old probe finishes draining
    fnInit(workDir.c_str());
    std::string stDuring = CmdJson(hMod, R"({"op":"status"})");
    // Wait for old delayed probe to exit + worker thread to complete automatic retry
    bool recovered = false;
    for (int i = 0; i < 40; ++i) {
        Sleep(40);
        std::string stNow = CmdJson(hMod, R"({"op":"status"})");
        if (Contains(stNow, "\"late_fallback_retry_pending\":false") &&
            Contains(stNow, "\"hooks_installed\":true") &&
            Contains(stNow, "\"service_ok\":true"))
        {
            recovered = true;
            break;
        }
    }
    fnSetShutDrain(5000);
    CHECK(recovered, ("Next-generation retry after shutdown with draining probe did not recover; initial=" + stDuring).c_str());
    fnShut();

    // Round-4 P1 #1: Run clean child process (`--late-probe-worker-child`, ZERO prior swapchain hooks!) proving:
    //   1. Production `WorkerThreadProc` launches Gen-1 delayed probe;
    //   2. `Shutdown()` cancels Gen-1 BEFORE waiting on `WorkerThreadProc` (returns quickly, not wedged);
    //   3. Restarting while Gen-1 is still sleeping prevents Gen-1 from committing hooks;
    //   4. After Gen-1 exits cancelled (`late_probe_cancelled_count >= 1`), production `WorkerThreadProc` actually
    //      launches and completes fresh Gen-2 (`late_probe_completed_gen >= 2`)!
    {
        wchar_t selfPath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
        std::wstring cmd = std::wstring(L"\"") + selfPath + L"\" --late-probe-worker-child \"" +
                           (workDir / L"case12e_worker_child").wstring() + L"\"";
        int childRc = RunHiddenProcess(cmd, 20000);
        CHECK(childRc == 0, ("LateProbe worker-initiated child exited with code " + std::to_string(childRc)).c_str());
    }
    return true;
}

// --- Part E: Case 12F (`minhook_lite` Deterministic CAS / SetThreadContext Rollback & MultiDetourGroup 5-Slot Test) ---

volatile int g_mhSink = 0;

__declspec(noinline) int __cdecl TargetFn0(int x) { g_mhSink += 1; return x * 2 + 100; }
__declspec(noinline) int __cdecl TargetFn1(int x) { g_mhSink += 2; return x * 2 + 101; }
__declspec(noinline) int __cdecl TargetFn2(int x) { g_mhSink += 3; return x * 2 + 102; }
__declspec(noinline) int __cdecl TargetFn3(int x) { g_mhSink += 4; return x * 2 + 103; }
__declspec(noinline) int __cdecl TargetFn4(int x) { g_mhSink += 5; return x * 2 + 104; }
__declspec(noinline) int __cdecl TargetFnQuarA(int x) { g_mhSink += 6; return x * 2 + 200; }
__declspec(noinline) int __cdecl TargetFnQuarB(int x) { g_mhSink += 7; return x * 2 + 201; }

using PFN_TargetInt = int(__cdecl*)(int);
hook::MultiDetourGroup<PFN_TargetInt, 8> g_testGroup{};
hook::MultiDetourGroup<PFN_TargetInt, 8> g_quarantineGroup{};

template <size_t Slot>
int __cdecl TargetHookThunk(int x) {
    auto orig = g_testGroup.GetOrig(Slot);
    return orig ? (orig(x) + static_cast<int>((Slot + 1) * 1000)) : -1;
}

template <size_t Slot>
int __cdecl QuarantineHookThunk(int x) {
    auto orig = g_quarantineGroup.GetOrig(Slot);
    return orig ? (orig(x) + static_cast<int>((Slot + 1) * 1000)) : -1;
}

void CompetingAfterCasOverlayCallback(void* target, void* userCtx) {
    // Simulates a racing overlay patching over our newly installed E9 jump BEFORE SetThreadContext fails,
    // causing rollback CAS to lose entry ownership and forcing slot quarantine!
    auto* saved = static_cast<uint8_t*>(userCtx);
    DWORD oldProt = 0;
    if (VirtualProtect(target, 16, PAGE_EXECUTE_READWRITE, &oldProt)) {
        *saved = *static_cast<uint8_t*>(target);
        *static_cast<uint8_t*>(target) = static_cast<uint8_t>((*saved) ^ 0x01u);
        FlushInstructionCache(GetCurrentProcess(), target, 16);
        VirtualProtect(target, 16, oldProt, &oldProt);
    }
}

void CompetingCasFaultCallback(void* target, void* userCtx) {
    // Simulate a competing hook modifying the entry byte right before our atomic CAS,
    // saving the original byte so the test can restore it cleanly after CAS rejects!
    auto* saved = static_cast<uint8_t*>(userCtx);
    DWORD oldProt = 0;
    if (VirtualProtect(target, 16, PAGE_EXECUTE_READWRITE, &oldProt)) {
        *saved = *static_cast<uint8_t*>(target);
        *static_cast<uint8_t*>(target) = static_cast<uint8_t>((*saved) ^ 0xFFu);
        FlushInstructionCache(GetCurrentProcess(), target, 16);
        VirtualProtect(target, 16, oldProt, &oldProt);
    }
}

bool TestCase12F_MinHookFaultsAndMultiSlots() {
    std::printf("[TEST] Case 12F: minhook_lite CAS failure, SetThreadContext rollback & 5-slot MultiDetourGroup isolation\n");
    void* target0 = reinterpret_cast<void*>(&TargetFn0);
    uint8_t origBytes[16]{};
    std::memcpy(origBytes, target0, sizeof(origBytes));

    // 1. Fault injection: competing CAS failure -> InstallDetour returns false and leaves competing byte untouched!
    uint8_t savedByte = 0;
    hook::SetTestFaultInjection(&CompetingCasFaultCallback, &savedByte, false);
    hook::DetourSlot dFail{};
    void* origFn = nullptr;
    CHECK(!hook::InstallDetour(target0, reinterpret_cast<void*>(&TargetHookThunk<0>), dFail, &origFn),
          "CAS fault injection must fail InstallDetour");
    // Restore the simulated competing hook's byte so TargetFn0 is back to original before continuing
    {
        DWORD oldProt = 0;
        if (VirtualProtect(target0, 16, PAGE_EXECUTE_READWRITE, &oldProt)) {
            *static_cast<uint8_t*>(target0) = savedByte;
            FlushInstructionCache(GetCurrentProcess(), target0, 16);
            VirtualProtect(target0, 16, oldProt, &oldProt);
        }
    }
    CHECK(std::memcmp(origBytes, target0, sizeof(origBytes)) == 0, "CAS failure left unexpected target bytes!");
    CHECK(TargetFn0(5) == 110, "TargetFn0 corrupted after CAS failure");

    // 1b. Round-5 P1 #3: Competing modification AFTER snapshot capture (`snap`) and BEFORE `BuildAtomicPatch5FromSnapshot` ->
    //     CAS descriptor MUST derive expected bytes strictly from `snap` (never re-read mutated live bytes!), so CAS MUST FAIL!
    {
        uint8_t savedSnapByte = 0;
        hook::SetTestAfterSnapshotInjection(&CompetingCasFaultCallback, &savedSnapByte);
        hook::DetourSlot dSnapFail{};
        void* origSnap = nullptr;
        const bool snapOk = hook::InstallDetour(target0, reinterpret_cast<void*>(&TargetHookThunk<0>), dSnapFail, &origSnap);
        hook::SetTestAfterSnapshotInjection(nullptr, nullptr);
        {
            DWORD oldProt = 0;
            if (VirtualProtect(target0, 16, PAGE_EXECUTE_READWRITE, &oldProt)) {
                *static_cast<uint8_t*>(target0) = savedSnapByte;
                FlushInstructionCache(GetCurrentProcess(), target0, 16);
                VirtualProtect(target0, 16, oldProt, &oldProt);
            }
        }
        CHECK(!snapOk, "Post-snapshot pre-CAS-descriptor modification MUST fail CAS (never re-read live bytes into expected CAS)!");
        CHECK(origSnap == nullptr, "Pre-CAS failure must not leave published trampoline in origSnap");
        CHECK(std::memcmp(origBytes, target0, sizeof(origBytes)) == 0, "Post-snapshot CAS rejection left unexpected target bytes!");
        CHECK(TargetFn0(5) == 110, "TargetFn0 corrupted after post-snapshot CAS rejection");
    }

    // 2. Fault injection: SetThreadContext failure after CAS -> atomic CAS rollback restores target bytes!
    hook::SetTestFaultInjection(nullptr, nullptr, true);
    CHECK(!hook::InstallDetour(target0, reinterpret_cast<void*>(&TargetHookThunk<0>), dFail, &origFn),
          "SetThreadContext fault injection must fail InstallDetour");
    CHECK(std::memcmp(origBytes, target0, sizeof(origBytes)) == 0, "SetThreadContext failure failed to roll back target bytes!");
    CHECK(TargetFn0(5) == 110, "TargetFn0 corrupted after SetThreadContext rollback");

    // 2b. Round-4 P1 #3: Deterministically exercise partial RIP relocation rollback (at least 1 thread RIP
    //     rewritten via SetThreadContext, 2nd thread hits failAtIndex=1, target atomically restored, 1st thread RIP
    //     rolled back, AND published trampoline RETAINED — never freed — for any post-snapshot relay callers!).
    {
        uint8_t* spinStub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        CHECK(spinStub != nullptr, "VirtualAlloc for spinStub failed");
        // 0..2: cmp byte ptr [rcx], 0 (80 39 00), 3..4: je -5 (74 FB -> +0) [copied=5, 100% of spin loop inside [0,5)!], 5: ret (C3)
        const uint8_t kSpinCode[6] = { 0x80, 0x39, 0x00, 0x74, 0xFB, 0xC3 };
        std::memcpy(spinStub, kSpinCode, sizeof(kSpinCode));
        FlushInstructionCache(GetCurrentProcess(), spinStub, sizeof(kSpinCode));

        using PFN_Spin = void(__cdecl*)(volatile uint8_t*);
        auto fnSpin = reinterpret_cast<PFN_Spin>(spinStub);
        volatile uint8_t stopFlag = 0;
        std::atomic<int> readyCount{ 0 };
        std::vector<std::thread> spinners;
        for (int s = 0; s < 4; ++s) {
            spinners.emplace_back([&]() {
                readyCount.fetch_add(1, std::memory_order_release);
                fnSpin(&stopFlag);
            });
        }
        while (readyCount.load(std::memory_order_acquire) < 4) Sleep(1);
        Sleep(10);

        hook::DetourSlot dPartial{};
        void* origPartial = nullptr;
        hook::SetTestFaultInjectionEx(nullptr, nullptr, nullptr, nullptr, 1); // Succeed thread 0, fail thread 1!
        bool partialRes = hook::InstallDetour(spinStub, reinterpret_cast<void*>(&TargetHookThunk<7>), dPartial, &origPartial);
        hook::SetTestFaultInjection(nullptr, nullptr, false);
        const hook::TestRelocStats stats = hook::GetLastTestRelocStats();

        stopFlag = 1;
        for (auto& t : spinners) t.join();
        VirtualFree(spinStub, 0, MEM_RELEASE);

        CHECK(!partialRes, "Partial RIP fault injection (failAtIndex=1) must fail InstallDetour");
        CHECK(stats.stagedCount >= 2, "Expected >=2 spinner threads staged inside [spinStub, spinStub+5)!");
        CHECK(stats.appliedBeforeFail == 1, "Expected exactly 1 thread RIP SetThreadContext to succeed before failAtIndex=1!");
        CHECK(stats.rolledBackCount == 1, "Expected the 1 applied thread RIP rewrite to be rolled back!");
        CHECK(stats.targetPublished && stats.targetRestored && stats.trampolineRetained,
              "Expected target published -> atomically restored -> published trampoline retained!");
        CHECK(origPartial != nullptr, "Published trampoline MUST be retained in origPartial (never cleared/freed after publish)!");
        CHECK(dPartial.slotRetired.load(std::memory_order_acquire) && !dPartial.quarantined.load(std::memory_order_acquire),
              "Clean entry+RIP rollback must retire slot without permanently quarantining target!");
    }

    // 2c-pre. Verify MultiDetourGroup retires slot 0 on clean CommitRelocations rollback while allowing target retry in slot 1!
    {
        static hook::MultiDetourGroup<PFN_TargetInt, 8> s_retireGroup{};
        void* const rThunks[8] = {
            reinterpret_cast<void*>(&QuarantineHookThunk<0>),
            reinterpret_cast<void*>(&QuarantineHookThunk<1>),
            reinterpret_cast<void*>(&QuarantineHookThunk<2>),
            reinterpret_cast<void*>(&QuarantineHookThunk<3>),
            reinterpret_cast<void*>(&QuarantineHookThunk<4>),
            reinterpret_cast<void*>(&QuarantineHookThunk<5>),
            reinterpret_cast<void*>(&QuarantineHookThunk<6>),
            reinterpret_cast<void*>(&QuarantineHookThunk<7>),
        };
        uint8_t* retryStub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        CHECK(retryStub != nullptr, "VirtualAlloc retryStub failed");
        // mov eax, ecx (89 C8); add eax, 7 (83 C0 07); ret (C3) -> copied=5
        const uint8_t kAdd7[6] = { 0x89, 0xC8, 0x83, 0xC0, 0x07, 0xC3 };
        std::memcpy(retryStub, kAdd7, sizeof(kAdd7));
        FlushInstructionCache(GetCurrentProcess(), retryStub, sizeof(kAdd7));

        hook::SetTestFaultInjection(nullptr, nullptr, true); // Fail CommitRelocations cleanly at idx=0
        bool firstTry = s_retireGroup.InstallUnique(retryStub, rThunks);
        hook::SetTestFaultInjection(nullptr, nullptr, false);
        CHECK(!firstTry, "Clean CommitRelocations fault must fail InstallUnique");
        CHECK(s_retireGroup.count.load(std::memory_order_acquire) == 1, "Retired slot 0 must advance count to 1");
        CHECK(s_retireGroup.targets[0] == nullptr, "Cleanly restored target must leave targets[0] null for retry");
        CHECK(s_retireGroup.origFns[0].load(std::memory_order_acquire) != nullptr, "Retired slot 0 must retain published trampoline");
        CHECK(std::memcmp(retryStub, kAdd7, sizeof(kAdd7)) == 0, "retryStub bytes must be restored cleanly");

        bool secondTry = s_retireGroup.InstallUnique(retryStub, rThunks);
        CHECK(secondTry && s_retireGroup.count.load(std::memory_order_acquire) == 2 && s_retireGroup.targets[1] == retryStub,
              "Retry on restored target must succeed in fresh slot 1 without reusing retired slot 0!");
        hook::RemoveDetour(s_retireGroup.slots[1]);
        VirtualFree(retryStub, 0, MEM_RELEASE);
    }

    // 2d. Round-5 P1 #3: Verify aligned 8B (`+0`, `+3`) & aligned 16B CMPXCHG16B (`+5`, `+7`) install/remove succeed,
    //     while cross-16B (`+13`) AND true cross-64B-cache-line (`+61`, spanning `[page+61 .. page+66)` across the
    //     64-byte cache-line boundary!) fail closed with `PermanentUnsupported` (zero unaligned atomic CAS / split-lock!).
    {
        uint8_t* page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        CHECK(page != nullptr, "VirtualAlloc alignment test page failed");
        std::memset(page, 0x90, 4096);
        const uint8_t kAdd11[6] = { 0x89, 0xC8, 0x83, 0xC0, 0x0B, 0xC3 }; // mov eax,ecx; add eax,11; ret (copied=5)

        struct AlignCase { size_t offset; uint8_t expectedMode; };
        const AlignCase validCases[4] = { { 0, 0 }, { 3, 0 }, { 5, 1 }, { 7, 1 } };
        for (size_t k = 0; k < 4; ++k) {
            uint8_t* fnAddr = page + ((k + 1) * 64) + validCases[k].offset;
            std::memcpy(fnAddr, kAdd11, sizeof(kAdd11));
            FlushInstructionCache(GetCurrentProcess(), fnAddr, sizeof(kAdd11));
            hook::DetourSlot slot{};
            void* origPtr = nullptr;
            CHECK(hook::InstallDetour(fnAddr, reinterpret_cast<void*>(&TargetHookThunk<6>), slot, &origPtr),
                  "Aligned 8B/16B atomic InstallDetour failed");
            CHECK(slot.patchMode == validCases[k].expectedMode, "Unexpected aligned atomic patchMode");
            auto origFnCall = reinterpret_cast<PFN_TargetInt>(origPtr);
            CHECK(origFnCall(10) == 21, "Aligned trampoline invocation returned wrong result");
            CHECK(hook::RemoveDetour(slot), "Aligned RemoveDetour failed");
            CHECK(std::memcmp(fnAddr, kAdd11, sizeof(kAdd11)) == 0, "Aligned RemoveDetour failed to restore bytes");
            auto directCall = reinterpret_cast<PFN_TargetInt>(fnAddr);
            CHECK(directCall(10) == 21, "Restored aligned stub returned wrong result");
        }

        // Reject cross-16B (+13) AND true cross-64B-cache-line (+61 -> bytes [61..65] cross offset 64!) fail-closed!
        const size_t rejectOffsets[2] = { 13, 61 };
        for (size_t r = 0; r < 2; ++r) {
            uint8_t* fnAddr = page + (512 + r * 128) + rejectOffsets[r];
            std::memcpy(fnAddr, kAdd11, sizeof(kAdd11));
            FlushInstructionCache(GetCurrentProcess(), fnAddr, sizeof(kAdd11));
            hook::DetourSlot slot{};
            void* origPtr = nullptr;
            CHECK(!hook::InstallDetour(fnAddr, reinterpret_cast<void*>(&TargetHookThunk<6>), slot, &origPtr),
                  "Cross-16B / cross-64B-cache-line unaligned target MUST fail closed!");
            CHECK(slot.lastFailReason == hook::DetourFailureReason::PermanentUnsupported,
                  "Cross-16B / cross-64B-cache-line target MUST report PermanentUnsupported!");
            CHECK(origPtr == nullptr, "Rejected unaligned target must not publish a trampoline!");
            CHECK(std::memcmp(fnAddr, kAdd11, sizeof(kAdd11)) == 0, "Rejected unaligned target bytes were mutated!");
        }

        // Reject target at +11 whose first instruction is 7 bytes (`sub rsp, 0x28` = 48 81 EC 28 00 00 00):
        // relocated window [11..18) exceeds the 16B aligned CAS block (`11 + 7 = 18 > 16`) -> MUST fail closed!
        {
            static const uint8_t kSubRsp7[15] = {
                0x48, 0x81, 0xEC, 0x28, 0x00, 0x00, 0x00, // sub rsp, 0x28 (7 bytes)
                0x48, 0x81, 0xC4, 0x28, 0x00, 0x00, 0x00, // add rsp, 0x28 (7 bytes)
                0xC3                                      // ret
            };
            uint8_t* fnAddr = page + 1024 + 11;
            std::memcpy(fnAddr, kSubRsp7, sizeof(kSubRsp7));
            FlushInstructionCache(GetCurrentProcess(), fnAddr, sizeof(kSubRsp7));
            hook::DetourSlot slot{};
            void* origPtr = nullptr;
            CHECK(!hook::InstallDetour(fnAddr, reinterpret_cast<void*>(&TargetHookThunk<6>), slot, &origPtr),
                  "Target at +11 with 7-byte relocated instruction (crossing 16B CAS block) MUST fail closed!");
            CHECK(slot.lastFailReason == hook::DetourFailureReason::PermanentUnsupported,
                  "Uncoverable relocated tail MUST report PermanentUnsupported!");
            CHECK(origPtr == nullptr, "Rejected uncoverable tail must not publish a trampoline!");
            CHECK(std::memcmp(fnAddr, kSubRsp7, sizeof(kSubRsp7)) == 0, "Rejected target bytes were mutated!");
        }
        VirtualFree(page, 0, MEM_RELEASE);
    }

    // 2c. Round-3 P1 #3: Published trampoline rollback CAS loses ownership -> slot 0 MUST be quarantined (never reused!),
    //     origFns[0] preserved, and next distinct target installed into slot 1!
    {
        void* const qThunks[8] = {
            reinterpret_cast<void*>(&QuarantineHookThunk<0>),
            reinterpret_cast<void*>(&QuarantineHookThunk<1>),
            reinterpret_cast<void*>(&QuarantineHookThunk<2>),
            reinterpret_cast<void*>(&QuarantineHookThunk<3>),
            reinterpret_cast<void*>(&QuarantineHookThunk<4>),
            reinterpret_cast<void*>(&QuarantineHookThunk<5>),
            reinterpret_cast<void*>(&QuarantineHookThunk<6>),
            reinterpret_cast<void*>(&QuarantineHookThunk<7>),
        };
        uint8_t savedQuarA[16]{};
        std::memcpy(savedQuarA, reinterpret_cast<void*>(&TargetFnQuarA), sizeof(savedQuarA));
        uint8_t overlayByte = 0;
        hook::SetTestFaultInjectionEx(nullptr, nullptr, &CompetingAfterCasOverlayCallback, &overlayByte, 0);
        bool qOk = g_quarantineGroup.InstallUnique(reinterpret_cast<void*>(&TargetFnQuarA), qThunks);
        hook::SetTestFaultInjection(nullptr, nullptr, false);

        CHECK(!qOk, "Post-CAS ownership loss + SetThreadContext failure must return false");
        CHECK(g_quarantineGroup.slots[0].quarantined.load(std::memory_order_acquire),
              "Slot 0 must be marked quarantined when rollback CAS loses ownership!");
        CHECK(g_quarantineGroup.count.load(std::memory_order_acquire) == 1,
              "MultiDetourGroup must consume slot 0 on quarantine so it can NEVER be reused!");
        void* preservedOrig0 = g_quarantineGroup.origFns[0].load(std::memory_order_acquire);
        CHECK(preservedOrig0 != nullptr, "Quarantined slot 0 must preserve its published trampoline in origFns[0]!");

        // Install a second distinct target -> MUST land in slot 1 and NEVER overwrite origFns[0]!
        CHECK(g_quarantineGroup.InstallUnique(reinterpret_cast<void*>(&TargetFnQuarB), qThunks),
              "Subsequent InstallUnique after quarantine must succeed in slot 1");
        CHECK(g_quarantineGroup.count.load(std::memory_order_acquire) == 2, "Slot count must advance to 2");
        CHECK(g_quarantineGroup.origFns[0].load(std::memory_order_acquire) == preservedOrig0,
              "Quarantined slot 0 origFns[0] was clobbered by subsequent install!");
        CHECK(TargetFnQuarB(5) == 2211, "Slot 1 hook dispatch mismatch after slot 0 quarantine");

        // Restore TargetFnQuarA original prologue bytes cleanly for process hygiene
        DWORD oldProt = 0;
        if (VirtualProtect(reinterpret_cast<void*>(&TargetFnQuarA), sizeof(savedQuarA), PAGE_EXECUTE_READWRITE, &oldProt)) {
            std::memcpy(reinterpret_cast<void*>(&TargetFnQuarA), savedQuarA, sizeof(savedQuarA));
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(&TargetFnQuarA), sizeof(savedQuarA));
            VirtualProtect(reinterpret_cast<void*>(&TargetFnQuarA), sizeof(savedQuarA), oldProt, &oldProt);
        }
    }

    hook::SetTestFaultInjection(nullptr, nullptr, false);

    // 3. MultiDetourGroup with 5 distinct targets (beyond old 4-slot cap) with zero cross-talk!
    void* targets[5] = {
        reinterpret_cast<void*>(&TargetFn0),
        reinterpret_cast<void*>(&TargetFn1),
        reinterpret_cast<void*>(&TargetFn2),
        reinterpret_cast<void*>(&TargetFn3),
        reinterpret_cast<void*>(&TargetFn4),
    };
    void* const thunks[8] = {
        reinterpret_cast<void*>(&TargetHookThunk<0>),
        reinterpret_cast<void*>(&TargetHookThunk<1>),
        reinterpret_cast<void*>(&TargetHookThunk<2>),
        reinterpret_cast<void*>(&TargetHookThunk<3>),
        reinterpret_cast<void*>(&TargetHookThunk<4>),
        reinterpret_cast<void*>(&TargetHookThunk<5>),
        reinterpret_cast<void*>(&TargetHookThunk<6>),
        reinterpret_cast<void*>(&TargetHookThunk<7>),
    };
    for (int i = 0; i < 5; ++i) {
        CHECK(g_testGroup.InstallUnique(targets[i], thunks), "MultiDetourGroup::InstallUnique failed for slot");
    }
    CHECK(TargetFn0(5) == 1110, "Slot 0 hook dispatch mismatch");
    CHECK(TargetFn1(5) == 2111, "Slot 1 hook dispatch mismatch");
    CHECK(TargetFn2(5) == 3112, "Slot 2 hook dispatch mismatch");
    CHECK(TargetFn3(5) == 4113, "Slot 3 hook dispatch mismatch");
    CHECK(TargetFn4(5) == 5114, "Slot 4 hook dispatch mismatch");
    return true;
}

// --- Part F: Case 12G (`EarlyObserver` Cold-Start Lazy LoadLibraryExW & WASAPI eRender vs eCapture/Loopback) ---

volatile int g_mockAudioSink = 0;

// In-process synthetic COM WASAPI endpoints so Case 12G exercises EarlyObserver's REAL production vtable
// detours (`EnumAudioEndpoints`, `GetDefaultAudioEndpoint`, `GetDevice`, `Item`, `Activate`, `Initialize`,
// `QueryDeviceIsRenderEndpoint`, `IsKnownOrVerifiedRenderClient`, and `AUDCLNT_STREAMFLAGS_LOOPBACK` filtering)
// WITHOUT EVER opening the user's real physical microphone (`eCapture`) or triggering OS/AV privacy alerts!
class MockAudioRenderClient final : public IAudioRenderClient {
public:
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
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    __declspec(noinline) STDMETHODIMP GetBuffer(UINT32 n, BYTE** pp) override { g_mockAudioSink += 101 + static_cast<int>(n & 0xF); if (pp) *pp = nullptr; return E_NOTIMPL; }
    __declspec(noinline) STDMETHODIMP ReleaseBuffer(UINT32 n, DWORD f) override { g_mockAudioSink += 103 + static_cast<int>((n + f) & 0xF); return E_NOTIMPL; }

private:
    volatile LONG m_ref = 1;
};

class MockAudioClient final : public IAudioClient3 {
public:
    explicit MockAudioClient(bool isRender) : m_isRender(isRender) {}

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
        g_mockAudioSink += 107;
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    __declspec(noinline) STDMETHODIMP Initialize(
        AUDCLNT_SHAREMODE shareMode, DWORD streamFlags, REFERENCE_TIME bufDur,
        REFERENCE_TIME periodicity, const WAVEFORMATEX* fmt, LPCGUID sessionGuid) override
    {
        g_mockAudioSink += (m_isRender ? 17 : 19) + static_cast<int>(shareMode) +
                           static_cast<int>(streamFlags & 0xFF) +
                           static_cast<int>((bufDur + periodicity) & 0x7);
        if (!fmt) return E_POINTER;
        (void)sessionGuid;
        m_initialized = true;
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetBufferSize(UINT32* p) override { g_mockAudioSink += 109; if (!p) return E_POINTER; *p = 480; return S_OK; }
    STDMETHODIMP GetStreamLatency(REFERENCE_TIME* p) override { if (!p) return E_POINTER; *p = 100000; return S_OK; }
    __declspec(noinline) STDMETHODIMP GetCurrentPadding(UINT32* p) override { g_mockAudioSink += 113; if (!p) return E_POINTER; *p = 0; return S_OK; }
    STDMETHODIMP IsFormatSupported(AUDCLNT_SHAREMODE, const WAVEFORMATEX*, WAVEFORMATEX**) override { return S_OK; }
    STDMETHODIMP GetMixFormat(WAVEFORMATEX**) override { return E_NOTIMPL; }
    STDMETHODIMP GetDevicePeriod(REFERENCE_TIME*, REFERENCE_TIME*) override { return E_NOTIMPL; }
    __declspec(noinline) STDMETHODIMP Start() override { g_mockAudioSink += 127; return S_OK; }
    __declspec(noinline) STDMETHODIMP Stop() override { g_mockAudioSink += 131; return S_OK; }
    __declspec(noinline) STDMETHODIMP Reset() override { g_mockAudioSink += 137; return S_OK; }
    __declspec(noinline) STDMETHODIMP SetEventHandle(HANDLE h) override { g_mockAudioSink += 139 + (h ? 1 : 0); return S_OK; }
    __declspec(noinline) STDMETHODIMP GetService(REFIID riid, void** ppv) override {
        g_mockAudioSink += 149;
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (!m_initialized) return AUDCLNT_E_NOT_INITIALIZED;
        if (riid == __uuidof(IAudioRenderClient)) {
            if (!m_isRender) return AUDCLNT_E_WRONG_ENDPOINT_TYPE;
            *ppv = new MockAudioRenderClient();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    // IAudioClient2
    STDMETHODIMP IsOffloadCapable(AUDIO_STREAM_CATEGORY, BOOL* pbOffloadCapable) override {
        if (!pbOffloadCapable) return E_POINTER;
        *pbOffloadCapable = FALSE;
        return S_OK;
    }
    STDMETHODIMP SetClientProperties(const AudioClientProperties*) override { return S_OK; }
    STDMETHODIMP GetBufferSizeLimits(const WAVEFORMATEX*, BOOL, REFERENCE_TIME*, REFERENCE_TIME*) override { return E_NOTIMPL; }
    // IAudioClient3
    STDMETHODIMP GetSharedModeEnginePeriod(const WAVEFORMATEX*, UINT32*, UINT32*, UINT32*, UINT32*) override { return E_NOTIMPL; }
    STDMETHODIMP GetCurrentSharedModeEnginePeriod(WAVEFORMATEX**, UINT32*) override { return E_NOTIMPL; }
    __declspec(noinline) STDMETHODIMP InitializeSharedAudioStream(
        DWORD streamFlags, UINT32 periodInFrames, const WAVEFORMATEX* fmt, LPCGUID sessionGuid) override
    {
        g_mockAudioSink += (m_isRender ? 43 : 47) + static_cast<int>(streamFlags & 0xFF) + static_cast<int>(periodInFrames & 0xFF);
        if (!fmt) return E_POINTER;
        (void)sessionGuid;
        m_initialized = true;
        return S_OK;
    }

private:
    volatile LONG m_ref         = 1;
    bool          m_isRender    = false;
    bool          m_initialized = false;
};

// Distinct-vtable microphone-only synthetic IAudioClient3 so Case 12G proves ZERO extra QueryInterface
// calls and ZERO vtable detour installation on microphone clients when sharing a completion handler class!
class MockMicOnlyAudioClient final : public IAudioClient3 {
public:
    std::atomic<uint32_t> totalQiCalls{ 0 };
    std::atomic<uint32_t> qiAudioClientCalls{ 0 };

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        totalQiCalls.fetch_add(1, std::memory_order_acq_rel);
        if (riid == __uuidof(IAudioClient)) {
            qiAudioClientCalls.fetch_add(1, std::memory_order_acq_rel);
        }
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
        g_mockAudioSink += 151;
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    __declspec(noinline) STDMETHODIMP Initialize(
        AUDCLNT_SHAREMODE shareMode, DWORD streamFlags, REFERENCE_TIME bufDur,
        REFERENCE_TIME periodicity, const WAVEFORMATEX* fmt, LPCGUID sessionGuid) override
    {
        g_mockAudioSink += 71 + static_cast<int>(shareMode) + static_cast<int>(streamFlags & 0xFF) +
                           static_cast<int>((bufDur + periodicity) & 0x7);
        (void)sessionGuid;
        if (!fmt) return E_POINTER;
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetBufferSize(UINT32* p) override { g_mockAudioSink += 157; if (!p) return E_POINTER; *p = 480; return S_OK; }
    STDMETHODIMP GetStreamLatency(REFERENCE_TIME* p) override { if (!p) return E_POINTER; *p = 100000; return S_OK; }
    __declspec(noinline) STDMETHODIMP GetCurrentPadding(UINT32* p) override { g_mockAudioSink += 163; if (!p) return E_POINTER; *p = 0; return S_OK; }
    STDMETHODIMP IsFormatSupported(AUDCLNT_SHAREMODE, const WAVEFORMATEX*, WAVEFORMATEX**) override { return S_OK; }
    STDMETHODIMP GetMixFormat(WAVEFORMATEX**) override { return E_NOTIMPL; }
    STDMETHODIMP GetDevicePeriod(REFERENCE_TIME*, REFERENCE_TIME*) override { return E_NOTIMPL; }
    __declspec(noinline) STDMETHODIMP Start() override { g_mockAudioSink += 167; return S_OK; }
    __declspec(noinline) STDMETHODIMP Stop() override { g_mockAudioSink += 173; return S_OK; }
    __declspec(noinline) STDMETHODIMP Reset() override { g_mockAudioSink += 179; return S_OK; }
    __declspec(noinline) STDMETHODIMP SetEventHandle(HANDLE h) override { g_mockAudioSink += 181 + (h ? 2 : 0); return S_OK; }
    __declspec(noinline) STDMETHODIMP GetService(REFIID, void** ppv) override {
        g_mockAudioSink += 191;
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        return AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    }
    STDMETHODIMP IsOffloadCapable(AUDIO_STREAM_CATEGORY, BOOL* pbOffloadCapable) override {
        if (!pbOffloadCapable) return E_POINTER;
        *pbOffloadCapable = FALSE;
        return S_OK;
    }
    STDMETHODIMP SetClientProperties(const AudioClientProperties*) override { return S_OK; }
    STDMETHODIMP GetBufferSizeLimits(const WAVEFORMATEX*, BOOL, REFERENCE_TIME*, REFERENCE_TIME*) override { return E_NOTIMPL; }
    STDMETHODIMP GetSharedModeEnginePeriod(const WAVEFORMATEX*, UINT32*, UINT32*, UINT32*, UINT32*) override { return E_NOTIMPL; }
    STDMETHODIMP GetCurrentSharedModeEnginePeriod(WAVEFORMATEX**, UINT32*) override { return E_NOTIMPL; }
    __declspec(noinline) STDMETHODIMP InitializeSharedAudioStream(
        DWORD streamFlags, UINT32 periodInFrames, const WAVEFORMATEX* fmt, LPCGUID sessionGuid) override
    {
        g_mockAudioSink += 73 + static_cast<int>(streamFlags & 0xFF) + static_cast<int>(periodInFrames & 0xFF);
        (void)sessionGuid;
        if (!fmt) return E_POINTER;
        return S_OK;
    }

private:
    volatile LONG m_ref = 1;
};

class MockActivateAsyncOp final : public IActivateAudioInterfaceAsyncOperation {
public:
    explicit MockActivateAsyncOp(bool isRender) : m_unk(static_cast<IAudioClient*>(new MockAudioClient(isRender))) {}
    explicit MockActivateAsyncOp(IUnknown* customClient) : m_unk(customClient) {
        if (m_unk) m_unk->AddRef();
    }
    ~MockActivateAsyncOp() { if (m_unk) m_unk->Release(); }

    std::atomic<uint32_t> getResultCalls{ 0 };

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceAsyncOperation)) {
            *ppv = static_cast<IActivateAudioInterfaceAsyncOperation*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP GetActivateResult(HRESULT* activateResult, IUnknown** activatedInterface) override {
        getResultCalls.fetch_add(1, std::memory_order_acq_rel);
        if (activateResult) *activateResult = S_OK;
        if (activatedInterface) {
            m_unk->AddRef();
            *activatedInterface = m_unk;
        }
        return S_OK;
    }

private:
    volatile LONG m_ref = 1;
    IUnknown*     m_unk = nullptr;
};

MockActivateAsyncOp* g_nextSyntheticAsyncOp = nullptr;

HRESULT WINAPI SyntheticActivateAudioAsyncBackend(
    LPCWSTR /*deviceInterfacePath*/,
    REFIID /*riid*/,
    PROPVARIANT* /*activationParams*/,
    IActivateAudioInterfaceCompletionHandler* completionHandler,
    IActivateAudioInterfaceAsyncOperation** activationOperation)
{
    if (!completionHandler || !activationOperation || !g_nextSyntheticAsyncOp) return E_INVALIDARG;
    g_nextSyntheticAsyncOp->AddRef();
    *activationOperation = g_nextSyntheticAsyncOp;
    completionHandler->ActivateCompleted(g_nextSyntheticAsyncOp);
    return S_OK;
}

class MockActivateCompletionHandler final : public IActivateAudioInterfaceCompletionHandler {
public:
    MockActivateCompletionHandler()
        : realOpDoneEvt(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~MockActivateCompletionHandler() {
        if (realOpDoneEvt) CloseHandle(realOpDoneEvt);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    __declspec(noinline) STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
        g_mockAudioSink += 53;
        if (!op) return E_POINTER;
        HRESULT hrRes = E_FAIL;
        Microsoft::WRL::ComPtr<IUnknown> unk;
        if (SUCCEEDED(op->GetActivateResult(&hrRes, &unk)) && SUCCEEDED(hrRes) && unk) {
            unk.As(&lastClient);
        }
        if (realOpDoneEvt) SetEvent(realOpDoneEvt);
        return S_OK;
    }
    Microsoft::WRL::ComPtr<IAudioClient3> lastClient;
    HANDLE realOpDoneEvt = nullptr;

private:
    volatile LONG m_ref = 1;
};

// Distinct vtable class for excluded capture-interface ActivateAudioInterfaceAsync path test!
class MockCaptureCompletionHandler final : public IActivateAudioInterfaceCompletionHandler {
public:
    MockCaptureCompletionHandler()
        : realOpDoneEvt(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~MockCaptureCompletionHandler() {
        if (realOpDoneEvt) CloseHandle(realOpDoneEvt);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    __declspec(noinline) STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
        g_mockAudioSink += 59;
        if (!op) return E_POINTER;
        HRESULT hrRes = E_FAIL;
        Microsoft::WRL::ComPtr<IUnknown> unk;
        if (SUCCEEDED(op->GetActivateResult(&hrRes, &unk)) && SUCCEEDED(hrRes) && unk) {
            unk.As(&lastClient);
        }
        if (realOpDoneEvt) SetEvent(realOpDoneEvt);
        return S_OK;
    }
    Microsoft::WRL::ComPtr<IAudioClient3> lastClient;
    HANDLE realOpDoneEvt = nullptr;

private:
    volatile LONG m_ref = 1;
};

class MockMMDevice final : public IMMDevice, public IMMEndpoint {
public:
    explicit MockMMDevice(EDataFlow flow) : m_flow(flow) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMDevice)) {
            *ppv = static_cast<IMMDevice*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IMMEndpoint)) {
            *ppv = static_cast<IMMEndpoint*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    __declspec(noinline) STDMETHODIMP Activate(
        REFIID iid, DWORD clsCtx, PROPVARIANT* actParams, void** ppInterface) override
    {
        g_mockAudioSink += 23 + static_cast<int>(m_flow) + static_cast<int>(clsCtx & 0xF);
        (void)actParams;
        if (!ppInterface) return E_POINTER;
        *ppInterface = nullptr;
        if (iid == __uuidof(IAudioClient) || iid == __uuidof(IAudioClient2) || iid == __uuidof(IAudioClient3)) {
            *ppInterface = static_cast<IAudioClient3*>(new MockAudioClient(m_flow == eRender));
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP OpenPropertyStore(DWORD, IPropertyStore**) override { return E_NOTIMPL; }
    STDMETHODIMP GetId(LPWSTR*) override { return E_NOTIMPL; }
    STDMETHODIMP GetState(DWORD* pdwState) override {
        if (!pdwState) return E_POINTER;
        *pdwState = DEVICE_STATE_ACTIVE;
        return S_OK;
    }
    STDMETHODIMP GetDataFlow(EDataFlow* pDataFlow) override {
        if (!pDataFlow) return E_POINTER;
        *pDataFlow = m_flow;
        return S_OK;
    }

private:
    volatile LONG m_ref  = 1;
    EDataFlow     m_flow = eRender;
};

class MockMMDeviceCollection final : public IMMDeviceCollection {
public:
    explicit MockMMDeviceCollection(std::vector<MockMMDevice*> devs) : m_devs(std::move(devs)) {
        for (auto* d : m_devs) if (d) d->AddRef();
    }
    ~MockMMDeviceCollection() {
        for (auto* d : m_devs) if (d) d->Release();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMDeviceCollection)) {
            *ppv = static_cast<IMMDeviceCollection*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    STDMETHODIMP GetCount(UINT* pcDevices) override {
        if (!pcDevices) return E_POINTER;
        *pcDevices = static_cast<UINT>(m_devs.size());
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP Item(UINT nDevice, IMMDevice** ppDevice) override {
        g_mockAudioSink += 29 + static_cast<int>(nDevice);
        if (!ppDevice) return E_POINTER;
        *ppDevice = nullptr;
        if (nDevice >= m_devs.size() || !m_devs[nDevice]) return E_INVALIDARG;
        m_devs[nDevice]->AddRef();
        *ppDevice = static_cast<IMMDevice*>(m_devs[nDevice]);
        return S_OK;
    }

private:
    volatile LONG              m_ref = 1;
    std::vector<MockMMDevice*> m_devs;
};

class MockMMDeviceEnumerator final : public IMMDeviceEnumerator {
public:
    MockMMDeviceEnumerator()
        : m_capDev(new MockMMDevice(eCapture))
        , m_renDev(new MockMMDevice(eRender))
    {}
    ~MockMMDeviceEnumerator() {
        if (m_capDev) m_capDev->Release();
        if (m_renDev) m_renDev->Release();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMDeviceEnumerator)) {
            *ppv = static_cast<IMMDeviceEnumerator*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    __declspec(noinline) STDMETHODIMP EnumAudioEndpoints(
        EDataFlow dataFlow, DWORD dwStateMask, IMMDeviceCollection** ppDevices) override
    {
        g_mockAudioSink += 31 + static_cast<int>(dataFlow) + static_cast<int>(dwStateMask & 0xF);
        if (!ppDevices) return E_POINTER;
        std::vector<MockMMDevice*> list;
        if (dataFlow == eCapture) list = { m_capDev };
        else if (dataFlow == eRender) list = { m_renDev };
        else list = { m_capDev, m_renDev };
        *ppDevices = new MockMMDeviceCollection(std::move(list));
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetDefaultAudioEndpoint(
        EDataFlow dataFlow, ERole role, IMMDevice** ppEndpoint) override
    {
        g_mockAudioSink += 37 + static_cast<int>(dataFlow) + static_cast<int>(role);
        if (!ppEndpoint) return E_POINTER;
        MockMMDevice* chosen = (dataFlow == eCapture) ? m_capDev : m_renDev;
        chosen->AddRef();
        *ppEndpoint = static_cast<IMMDevice*>(chosen);
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetDevice(LPCWSTR pwstrId, IMMDevice** ppDevice) override {
        g_mockAudioSink += 41 + (pwstrId ? static_cast<int>(pwstrId[0] & 0xF) : 0);
        if (!ppDevice) return E_POINTER;
        MockMMDevice* chosen = (pwstrId && std::wcsstr(pwstrId, L"cap") != nullptr) ? m_capDev : m_renDev;
        chosen->AddRef();
        *ppDevice = static_cast<IMMDevice*>(chosen);
        return S_OK;
    }
    STDMETHODIMP RegisterEndpointNotificationCallback(IMMNotificationClient*) override { return E_NOTIMPL; }
    STDMETHODIMP UnregisterEndpointNotificationCallback(IMMNotificationClient*) override { return E_NOTIMPL; }

private:
    volatile LONG m_ref    = 1;
    MockMMDevice* m_capDev = nullptr;
    MockMMDevice* m_renDev = nullptr;
};

int RunEarlyObserverChildMode(const std::filesystem::path& binDir, const std::filesystem::path& mainDll) {
    // Verify `d3d11.dll`, `d3d12.dll`, and `mmdevapi.dll` are ALL NOT yet loaded in this fresh cold child process!
    if (GetModuleHandleW(L"d3d11.dll") != nullptr ||
        GetModuleHandleW(L"d3d12.dll") != nullptr ||
        GetModuleHandleW(L"mmdevapi.dll") != nullptr)
    {
        std::fprintf(stderr, "[12G-child] d3d11/d3d12/mmdevapi already loaded before cold-start!\n");
        return 11;
    }

    MockHostBindings v301;
    if (!v301.Load(binDir / L"mock_ue4ss_v301.dll")) {
        std::fprintf(stderr, "[12G-child] Failed to load mock_ue4ss_v301.dll\n");
        return 12;
    }
    v301.resetState();
    v301.getState()->ue4ssInitialized = false; // Cold-start path (`InitializeEarlyFromMod(..., false)`)!
    void* mod = v301.loadAndStartMod(mainDll.c_str());
    if (!mod) {
        std::fprintf(stderr, "[12G-child] cold-start start_mod failed\n");
        return 13;
    }
    HMODULE hMod = v301.getModHandle();
    if (!hMod) return 14;

    // Cold-start MUST NOT eagerly load `d3d11.dll`, `d3d12.dll`, or `mmdevapi.dll`!
    if (GetModuleHandleW(L"d3d11.dll") != nullptr ||
        GetModuleHandleW(L"d3d12.dll") != nullptr ||
        GetModuleHandleW(L"mmdevapi.dll") != nullptr)
    {
        std::fprintf(stderr, "[12G-child] start_mod eagerly loaded d3d11/d3d12/mmdevapi!\n");
        return 15;
    }

    // Part 0a (Round-4 Coverage Gap 1): TRANSITIVE dependency load (`mock_transitive_gfx_importer.dll` statically
    // imports `d3d11.dll`, while its own filename does NOT contain `d3d11`!) MUST arm D3D11 creation hooks BEFORE
    // LoadLibraryExW returns so the VERY FIRST `D3D11CreateDevice` + `CreateSwapChainForHwnd` is observed!
    {
        auto transPath = binDir / L"mock_transitive_gfx_importer.dll";
        HMODULE hTrans = LoadLibraryExW(transPath.c_str(), nullptr, 0);
        if (!hTrans) {
            std::fprintf(stderr, "[12G-child] LoadLibraryExW(mock_transitive_gfx_importer.dll) failed (%lu)\n", GetLastError());
            return 31;
        }
        HMODULE hD11 = GetModuleHandleW(L"d3d11.dll");
        if (!hD11) {
            std::fprintf(stderr, "[12G-child] Transitive helper DLL did not pull in d3d11.dll!\n");
            return 31;
        }
        auto fnD11Create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(hD11, "D3D11CreateDevice"));
        HMODULE hDxgi = GetModuleHandleW(L"dxgi.dll");
        using PFN_Fac1 = HRESULT(WINAPI*)(REFIID, void**);
        auto fnFac1 = hDxgi ? reinterpret_cast<PFN_Fac1>(GetProcAddress(hDxgi, "CreateDXGIFactory1")) : nullptr;
        if (!fnD11Create || !fnFac1) {
            std::fprintf(stderr, "[12G-child] Missing D3D11CreateDevice / CreateDXGIFactory1\n");
            return 32;
        }

        Microsoft::WRL::ComPtr<ID3D11Device> dev11;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx11;
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr11 = fnD11Create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev11, &fl, &ctx11);
        if (FAILED(hr11) || !dev11) {
            std::fprintf(stderr, "[12G-child] Cold first D3D11CreateDevice(WARP) failed: 0x%08X\n", static_cast<unsigned>(hr11));
            return 33;
        }

        WNDCLASSEXW wc{ sizeof(WNDCLASSEXW) };
        wc.lpfnWndProc   = DefWindowProcW;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"UECapCold12GWndCls";
        RegisterClassExW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
        Microsoft::WRL::ComPtr<IDXGIFactory2> fac2;
        Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
        if (SUCCEEDED(fnFac1(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(fac2.GetAddressOf()))) && fac2 && hwnd) {
            DXGI_SWAP_CHAIN_DESC1 sd{};
            sd.Width       = 64;
            sd.Height      = 64;
            sd.Format      = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc  = { 1, 0 };
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.BufferCount = 2;
            sd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            fac2->CreateSwapChainForHwnd(dev11.Get(), hwnd, &sd, nullptr, nullptr, &sc1);
        }
        std::string stGfx = CmdJson(hMod, R"({"op":"status"})");
        if (!sc1 || !Contains(stGfx, "\"graphics_observer_mode\":\"early_creation_observed\"") ||
            !Contains(stGfx, "\"hooks_installed\":true") ||
            ExtractU64Field(stGfx, "observed_d3d11_devices") < 1)
        {
            std::fprintf(stderr, "[12G-child] Transitive D3D11 creation was NOT observed! status=%s\n", stGfx.c_str());
            if (hwnd) DestroyWindow(hwnd);
            return 34;
        }
        sc1.Reset();
        fac2.Reset();
        ctx11.Reset();
        dev11.Reset();
        if (hwnd) DestroyWindow(hwnd);

        // Part 0b (Round-5 Coverage Gap 1 & #3): Cold extensionless `LoadLibraryExW(L"d3d12")` WITH injected one-shot
        // transient `InstallDetour` failure -> MUST deterministically hit `D3D12CreateDevice` slot 0, retire slot 0
        // WITHOUT overwriting `origFns[0]` even while a surviving slot-0 caller is still in flight, retry into fresh
        // slot 1 (`origFns[1] != origFns[0]`), and observe BOTH the surviving slot-0 call AND the new slot-1 device+queue!
        using PFN_ArmTransient = void(__cdecl*)();
        using PFN_SetSlot0Hold = void(__cdecl*)(void*, void*);
        using PFN_QueryD12     = int(__cdecl*)(uint32_t*, int*, int*, void**, void**);
        using PFN_InvokeSlot0  = long(__cdecl*)(void*, uint32_t, const void*, void**);
        auto fnArmTransient = reinterpret_cast<PFN_ArmTransient>(GetProcAddress(hMod, "uecap_arm_transient_detour_fault_once_for_test"));
        auto fnSetSlot0Hold = reinterpret_cast<PFN_SetSlot0Hold>(GetProcAddress(hMod, "uecap_set_d3d12_slot0_hold_for_test"));
        auto fnQueryD12     = reinterpret_cast<PFN_QueryD12>(GetProcAddress(hMod, "uecap_query_d3d12_export_slots_for_test"));
        auto fnInvokeSlot0  = reinterpret_cast<PFN_InvokeSlot0>(GetProcAddress(hMod, "uecap_invoke_d3d12_create_slot0_for_test"));
        if (!fnArmTransient || !fnSetSlot0Hold || !fnQueryD12 || !fnInvokeSlot0) {
            std::fprintf(stderr, "[12G-child] Missing D3D12 multi-slot export test helpers\n");
            return 35;
        }
        // Settle any already-loaded system modules (e.g. combase/dxgi/d3d11) BEFORE arming transient fault so the
        // injected fault is guaranteed to land specifically on `d3d12.dll!D3D12CreateDevice` slot 0!
        LoadLibraryExW(L"kernel32", nullptr, 0);
        fnArmTransient();
        HMODULE hD12 = LoadLibraryExW(L"d3d12", nullptr, 0);
        if (!hD12) {
            std::fprintf(stderr, "[12G-child] LoadLibraryExW(L\"d3d12\") failed\n");
            return 35;
        }
        uint32_t cntAfterFail = 0;
        int s0RetAfterFail = 0, s1InstAfterFail = 0;
        void* orig0AfterFail = nullptr;
        void* orig1AfterFail = nullptr;
        fnQueryD12(&cntAfterFail, &s0RetAfterFail, &s1InstAfterFail, &orig0AfterFail, &orig1AfterFail);
        if (cntAfterFail != 1 || s0RetAfterFail != 1 || s1InstAfterFail != 0 || orig0AfterFail == nullptr) {
            std::fprintf(stderr, "[12G-child] Transient fault did NOT deterministically hit & retire D3D12CreateDevice slot 0! cnt=%u s0Ret=%d s1Inst=%d orig0=%p\n",
                         cntAfterFail, s0RetAfterFail, s1InstAfterFail, orig0AfterFail);
            return 35;
        }

        // Obtain WARP adapter up front if needed so BOTH slot-0 surviving call and slot-1 retry call succeed reliably!
        Microsoft::WRL::ComPtr<IDXGIFactory4> fac4;
        Microsoft::WRL::ComPtr<IDXGIAdapter> warpAdapter;
        if (fnFac1 && SUCCEEDED(fnFac1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(fac4.GetAddressOf()))) && fac4) {
            fac4->EnumWarpAdapter(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(warpAdapter.GetAddressOf()));
        }

        // Launch a surviving Attempt-1 caller into `Thunk_D3D12CreateDevice<0>`, paused BEFORE loading `origFns[0]`!
        HANDLE hSlot0Entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hSlot0Hold    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hSlot0Entered || !hSlot0Hold) return 35;
        fnSetSlot0Hold(hSlot0Entered, hSlot0Hold);

        Microsoft::WRL::ComPtr<ID3D12Device> dev12Slot0;
        HRESULT hrSlot0 = E_FAIL;
        std::thread slot0Caller([&]() {
            hrSlot0 = static_cast<HRESULT>(fnInvokeSlot0(
                warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, &__uuidof(ID3D12Device),
                reinterpret_cast<void**>(dev12Slot0.GetAddressOf())));
        });
        if (WaitForSingleObject(hSlot0Entered, 3000) != WAIT_OBJECT_0) {
            SetEvent(hSlot0Hold);
            slot0Caller.join();
            fnSetSlot0Hold(nullptr, nullptr);
            CloseHandle(hSlot0Entered);
            CloseHandle(hSlot0Hold);
            std::fprintf(stderr, "[12G-child] Surviving slot-0 D3D12 caller did not reach hold barrier!\n");
            return 35;
        }

        // WHILE slot-0 caller is STILL alive on stack, trigger retry -> MUST install into fresh slot 1 without touching orig0!
        LoadLibraryExW(L"kernel32", nullptr, 0);
        uint32_t cntAfterRetry = 0;
        int s0RetAfterRetry = 0, s1InstAfterRetry = 0;
        void* orig0AfterRetry = nullptr;
        void* orig1AfterRetry = nullptr;
        fnQueryD12(&cntAfterRetry, &s0RetAfterRetry, &s1InstAfterRetry, &orig0AfterRetry, &orig1AfterRetry);
        SetEvent(hSlot0Hold);
        slot0Caller.join();
        fnSetSlot0Hold(nullptr, nullptr);
        CloseHandle(hSlot0Entered);
        CloseHandle(hSlot0Hold);

        if (cntAfterRetry != 2 || s0RetAfterRetry != 1 || s1InstAfterRetry != 1 ||
            orig0AfterRetry != orig0AfterFail || orig1AfterRetry == nullptr || orig1AfterRetry == orig0AfterFail)
        {
            std::fprintf(stderr, "[12G-child] D3D12 retry clobbered slot 0 or failed slot 1! cnt=%u s0Ret=%d s1Inst=%d orig0=%p->%p orig1=%p\n",
                         cntAfterRetry, s0RetAfterRetry, s1InstAfterRetry, orig0AfterFail, orig0AfterRetry, orig1AfterRetry);
            return 35;
        }
        if (FAILED(hrSlot0) || !dev12Slot0) {
            std::fprintf(stderr, "[12G-child] Surviving slot-0 D3D12 caller failed through retained orig0! hr=0x%08X\n",
                         static_cast<unsigned>(hrSlot0));
            return 35;
        }

        auto fnD12Create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(hD12, "D3D12CreateDevice"));
        Microsoft::WRL::ComPtr<ID3D12Device> dev12;
        HRESULT hr12 = fnD12Create
            ? fnD12Create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(dev12.GetAddressOf()))
            : E_FAIL;
        if (FAILED(hr12) || !dev12) {
            if (warpAdapter && fnD12Create) {
                hr12 = fnD12Create(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(dev12.GetAddressOf()));
            }
        }
        if (FAILED(hr12) || !dev12) {
            std::fprintf(stderr, "[12G-child] Cold D3D12CreateDevice (HW+WARP) failed: 0x%08X\n", static_cast<unsigned>(hr12));
            return 35;
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> q12;
        if (FAILED(dev12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(q12.GetAddressOf()))) || !q12) {
            std::fprintf(stderr, "[12G-child] Cold first D3D12 CreateCommandQueue failed\n");
            return 35;
        }
        std::string stD12 = CmdJson(hMod, R"({"op":"status"})");
        if (ExtractU64Field(stD12, "observed_d3d12_devices") < 2 ||
            ExtractU64Field(stD12, "observed_d3d12_queues") < 1 ||
            !Contains(stD12, "\"queue_signal_hook_active\":true"))
        {
            std::fprintf(stderr, "[12G-child] Cold D3D12 device/queue (slot0+slot1) was NOT observed! status=%s\n", stD12.c_str());
            return 35;
        }
    }

    // Part 1: Deterministic in-process synthetic COM tests for eCapture (microphone) & LOOPBACK rejection
    // (exercises EarlyObserver's REAL production vtable thunks with ZERO real microphone/capture device opens!).
    using PFN_BindEnum = void(__cdecl*)(void*);
    auto fnBindEnum = reinterpret_cast<PFN_BindEnum>(GetProcAddress(hMod, "uecap_bind_mmdevice_enumerator_for_test"));
    if (!fnBindEnum) {
        std::fprintf(stderr, "[12G-child] Missing uecap_bind_mmdevice_enumerator_for_test export\n");
        return 21;
    }

    WAVEFORMATEX synthWf{};
    synthWf.wFormatTag      = WAVE_FORMAT_IEEE_FLOAT;
    synthWf.nChannels       = 2;
    synthWf.nSamplesPerSec  = 48000;
    synthWf.wBitsPerSample  = 32;
    synthWf.nBlockAlign     = 8;
    synthWf.nAvgBytesPerSec = 48000 * 8;

    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> mockEnum;
    mockEnum.Attach(new MockMMDeviceEnumerator());
    fnBindEnum(mockEnum.Get());

    // 1a. Capture (microphone) endpoint via GetDefaultAudioEndpoint(eCapture) MUST NOT increment observed_audio_streams!
    {
        Microsoft::WRL::ComPtr<IMMDevice> capDev;
        Microsoft::WRL::ComPtr<IAudioClient> capClient;
        if (FAILED(mockEnum->GetDefaultAudioEndpoint(eCapture, eConsole, &capDev)) || !capDev ||
            FAILED(capDev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(capClient.GetAddressOf()))) || !capClient ||
            FAILED(capClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, &synthWf, nullptr)))
        {
            std::fprintf(stderr, "[12G-child] Synthetic eCapture(default) setup failed\n");
            return 22;
        }
        uint64_t afterCap1 = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "observed_audio_streams");
        if (afterCap1 != 0) {
            std::fprintf(stderr, "[12G-child] Synthetic eCapture(default) falsely incremented observed_audio_streams=%llu!\n",
                         static_cast<unsigned long long>(afterCap1));
            return 17;
        }
    }

    // 1b. EnumAudioEndpoints(eAll) -> Item(1) [eRender] binds the SHARED IMMDevice & IAudioClient vtables;
    //     AUDCLNT_STREAMFLAGS_LOOPBACK on eRender MUST NOT increment observed_audio_streams!
    {
        Microsoft::WRL::ComPtr<IMMDeviceCollection> mockColl;
        Microsoft::WRL::ComPtr<IMMDevice> renDev;
        Microsoft::WRL::ComPtr<IAudioClient> lbClient;
        if (FAILED(mockEnum->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, &mockColl)) || !mockColl ||
            FAILED(mockColl->Item(1, &renDev)) || !renDev ||
            FAILED(renDev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(lbClient.GetAddressOf()))) || !lbClient ||
            FAILED(lbClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000, 0, &synthWf, nullptr)))
        {
            std::fprintf(stderr, "[12G-child] Synthetic LOOPBACK setup failed\n");
            return 23;
        }
        uint64_t afterLb = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "observed_audio_streams");
        if (afterLb != 0) {
            std::fprintf(stderr, "[12G-child] AUDCLNT_STREAMFLAGS_LOOPBACK falsely incremented observed_audio_streams=%llu!\n",
                         static_cast<unsigned long long>(afterLb));
            return 18;
        }
    }

    // 1c. Shared-vtable eCapture rejection AFTER IMMDevice::Activate & IAudioClient::Initialize are BOTH hooked
    //     (verifies QueryDeviceIsRenderEndpoint AND IsKnownOrVerifiedRenderClient reject capture clients!).
    {
        Microsoft::WRL::ComPtr<IMMDevice> capById;
        Microsoft::WRL::ComPtr<IAudioClient> capClient2;
        if (FAILED(mockEnum->GetDevice(L"mock_cap_0", &capById)) || !capById ||
            FAILED(capById->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(capClient2.GetAddressOf()))) || !capClient2 ||
            FAILED(capClient2->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, &synthWf, nullptr)))
        {
            std::fprintf(stderr, "[12G-child] Synthetic shared-vtable eCapture setup failed\n");
            return 24;
        }
        std::string stCap = CmdJson(hMod, R"({"op":"status"})");
        if (ExtractU64Field(stCap, "observed_audio_streams") != 0 ||
            !Contains(stCap, "\"audio_observer_mode\":\"observer_armed_waiting\""))
        {
            std::fprintf(stderr, "[12G-child] Shared-vtable eCapture falsely observed: %s\n", stCap.c_str());
            return 17;
        }
    }

    // Still zero eager `mmdevapi.dll` load before the game loads it!
    if (GetModuleHandleW(L"mmdevapi.dll") != nullptr) {
        std::fprintf(stderr, "[12G-child] Synthetic COM filter tests unexpectedly loaded mmdevapi.dll!\n");
        return 15;
    }

    // Part 2: Simulate the game dynamically loading real `mmdevapi` (extensionless!) AFTER `start_mod()`,
    // strictly exercising `eRender` playback ONLY (ZERO real `eCapture` microphone or loopback streams!).
    HMODULE hMm = LoadLibraryExW(L"mmdevapi", nullptr, 0);
    if (!hMm) {
        std::fprintf(stderr, "[12G-child] LoadLibraryExW(L\"mmdevapi\") failed\n");
        return 16;
    }

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hrEnum = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.GetAddressOf()));

    bool sawRenderDevice = false;
    if (SUCCEEDED(hrEnum) && enumerator) {
        // Real eRender playback stream via `EnumAudioEndpoints(eRender)` -> `Item(0)` -> `IAudioClient::Initialize` MUST increment!
        Microsoft::WRL::ComPtr<IMMDeviceCollection> coll;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll)) && coll) {
            UINT cnt = 0;
            if (SUCCEEDED(coll->GetCount(&cnt)) && cnt > 0) {
                Microsoft::WRL::ComPtr<IMMDevice> renItem;
                if (SUCCEEDED(coll->Item(0, &renItem)) && renItem) {
                    Microsoft::WRL::ComPtr<IAudioClient> renClient;
                    if (SUCCEEDED(renItem->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(renClient.GetAddressOf()))) && renClient) {
                        WAVEFORMATEX* wf = nullptr;
                        if (SUCCEEDED(renClient->GetMixFormat(&wf)) && wf) {
                            if (SUCCEEDED(renClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, wf, nullptr))) {
                                sawRenderDevice = true;
                            }
                            CoTaskMemFree(wf);
                        }
                    }
                }
            }
        }
    }

    std::string st = CmdJson(hMod, R"({"op":"status"})");
    uint64_t obsAud = ExtractU64Field(st, "observed_audio_streams");
    if (sawRenderDevice) {
        if (!Contains(st, "\"audio_observer_mode\":\"early_wasapi_observed\"")) {
            std::fprintf(stderr, "[12G-child] Expected early_wasapi_observed after eRender stream: %s\n", st.c_str());
            return 19;
        }
        if (obsAud < 1) {
            std::fprintf(stderr, "[12G-child] Real eRender EnumAudioEndpoints->Item->Initialize was NOT observed! status=%s\n", st.c_str());
            return 20;
        }
    } else if (!Contains(st, "\"audio_observer_mode\":\"observer_armed_waiting\"")) {
        std::fprintf(stderr, "[12G-child] Unexpected headless audio_observer_mode: %s\n", st.c_str());
        return 19;
    }

    // 1d. Synthetic positive eRender control + IAudioClient3::InitializeSharedAudioStream +
    //     IActivateAudioInterfaceCompletionHandler::ActivateCompleted (both eRender accept & eCapture reject)!
    {
        Microsoft::WRL::ComPtr<IMMDevice> mockRen;
        Microsoft::WRL::ComPtr<IAudioClient> mockRenClient;
        if (FAILED(mockEnum->GetDefaultAudioEndpoint(eRender, eConsole, &mockRen)) || !mockRen ||
            FAILED(mockRen->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(mockRenClient.GetAddressOf()))) || !mockRenClient ||
            FAILED(mockRenClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, &synthWf, nullptr)))
        {
            std::fprintf(stderr, "[12G-child] Synthetic eRender positive control setup failed\n");
            return 25;
        }
        std::string stAfter = CmdJson(hMod, R"({"op":"status"})");
        if (ExtractU64Field(stAfter, "observed_audio_streams") != obsAud + 1 ||
            !Contains(stAfter, "\"audio_observer_mode\":\"early_wasapi_observed\""))
        {
            std::fprintf(stderr, "[12G-child] Synthetic eRender positive control was NOT observed: %s\n", stAfter.c_str());
            return 26;
        }
        uint64_t expectedObs = obsAud + 1;

        // 1e. IAudioClient3::InitializeSharedAudioStream (vtable slot 20): eCapture rejected, eRender accepted (+1)!
        Microsoft::WRL::ComPtr<IAudioClient3> ac3Cap, ac3Ren;
        Microsoft::WRL::ComPtr<IMMDevice> mockCap;
        if (FAILED(mockEnum->GetDefaultAudioEndpoint(eCapture, eConsole, &mockCap)) || !mockCap ||
            FAILED(mockCap->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ac3Cap.GetAddressOf()))) || !ac3Cap ||
            FAILED(ac3Cap->InitializeSharedAudioStream(0, 480, &synthWf, nullptr)))
        {
            std::fprintf(stderr, "[12G-child] Synthetic IAudioClient3 eCapture setup failed\n");
            return 27;
        }
        if (ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "observed_audio_streams") != expectedObs) {
            std::fprintf(stderr, "[12G-child] IAudioClient3::InitializeSharedAudioStream eCapture falsely incremented!\n");
            return 28;
        }
        if (FAILED(mockRen->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ac3Ren.GetAddressOf()))) || !ac3Ren ||
            FAILED(ac3Ren->InitializeSharedAudioStream(0, 480, &synthWf, nullptr)))
        {
            std::fprintf(stderr, "[12G-child] Synthetic IAudioClient3 eRender setup failed\n");
            return 29;
        }
        expectedObs += 1;
        if (ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "observed_audio_streams") != expectedObs) {
            std::fprintf(stderr, "[12G-child] IAudioClient3::InitializeSharedAudioStream eRender was NOT observed!\n");
            return 30;
        }

        // 1f. Round-4 Coverage Gap 1: Invoke REAL production `mmdevapi.dll!ActivateAudioInterfaceAsync` (ZERO
        //     `uecap_bind_activate_completion_handler_for_test` shortcut!):
        //     - Excluded capture GUID `{2EEF81BE-33FA-4800-9670-1CD474972C3F}` MUST NOT hook `MockCaptureCompletionHandler`!
        //     - Render GUID `{E6327CAD-DCEC-4949-AE8A-991E976A79D2}` MUST go through `Hook_ActivateAudioInterfaceAsync`,
        //       bind `MockActivateCompletionHandler::ActivateCompleted`, reject `opCap`, and accept `opRen` (+1)!
        using PFN_ActAsync = HRESULT(WINAPI*)(LPCWSTR, REFIID, PROPVARIANT*, IActivateAudioInterfaceCompletionHandler*, IActivateAudioInterfaceAsyncOperation**);
        auto fnActAsync = reinterpret_cast<PFN_ActAsync>(GetProcAddress(hMm, "ActivateAudioInterfaceAsync"));
        if (!fnActAsync) {
            std::fprintf(stderr, "[12G-child] Missing ActivateAudioInterfaceAsync in mmdevapi.dll\n");
            return 36;
        }

        Microsoft::WRL::ComPtr<IActivateAudioInterfaceAsyncOperation> opCap, opRen;
        opCap.Attach(new MockActivateAsyncOp(false));
        opRen.Attach(new MockActivateAsyncOp(true));

        // 1f-neg: Excluded capture/microphone & Process_Loopback interface paths through REAL detoured
        // `mmdevapi.dll!ActivateAudioInterfaceAsync` with test short-circuit enabled -> verifies production
        // `IsExcludedAudioInterfacePath` intercepts and skips binding `MockCaptureCompletionHandler` WITHOUT
        // forwarding `{2eef81be-...}` or loopback activation into `mmdevapi.dll` (zero physical mic/AV alert)!
        {
            using PFN_SetShortExcl = void(__cdecl*)(int);
            using PFN_GetExclCnt   = uint32_t(__cdecl*)();
            auto fnSetShortExcl = reinterpret_cast<PFN_SetShortExcl>(GetProcAddress(hMod, "uecap_set_short_circuit_excluded_audio_async_for_test"));
            auto fnGetExclCnt   = reinterpret_cast<PFN_GetExclCnt>(GetProcAddress(hMod, "uecap_get_excluded_audio_async_count_for_test"));
            if (!fnSetShortExcl || !fnGetExclCnt) {
                std::fprintf(stderr, "[12G-child] Missing excluded audio async short-circuit exports\n");
                return 36;
            }
            const uint32_t exclBefore = fnGetExclCnt();
            fnSetShortExcl(1);

            Microsoft::WRL::ComPtr<MockCaptureCompletionHandler> capHandler;
            capHandler.Attach(new MockCaptureCompletionHandler());
            Microsoft::WRL::ComPtr<IActivateAudioInterfaceAsyncOperation> realCapOp;
            const HRESULT hrCapAct = fnActAsync(
                L"\\\\?\\SWD#MMDEVAPI#synthetic_nonexistent#{2eef81be-33fa-4800-9670-1cd474972c3f}",
                __uuidof(IAudioClient), nullptr, capHandler.Get(), &realCapOp);
            const HRESULT hrLoopAct = fnActAsync(
                L"VAD\\Process_Loopback",
                __uuidof(IAudioClient), nullptr, capHandler.Get(), &realCapOp);

            fnSetShortExcl(0);

            if (hrCapAct != HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) ||
                hrLoopAct != HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) ||
                fnGetExclCnt() < exclBefore + 2)
            {
                std::fprintf(stderr, "[12G-child] Excluded ActivateAudioInterfaceAsync detour did not intercept capture/loopback paths! hrCap=0x%08X hrLoop=0x%08X cnt=%u\n",
                             static_cast<unsigned>(hrCapAct), static_cast<unsigned>(hrLoopAct), fnGetExclCnt());
                return 36;
            }
            void** capVt = *reinterpret_cast<void***>(static_cast<IActivateAudioInterfaceCompletionHandler*>(capHandler.Get()));
            if (static_cast<const uint8_t*>(capVt[3])[0] == 0xE9) {
                std::fprintf(stderr, "[12G-child] Excluded capture ActivateAudioInterfaceAsync path unexpectedly hooked MockCaptureCompletionHandler!\n");
                return 36;
            }
        }

        // 1f-shared (Round-6 Microphone Zero-Touch): Exercise REAL detoured `mmdevapi.dll!ActivateAudioInterfaceAsync`
        // via hardware-isolated synthetic completion backend with ONE SHARED `MockActivateCompletionHandler` class/instance:
        //   - Render path (`DEVINTERFACE_AUDIO_RENDER`) wraps per-operation `RenderActivationCompletionProxy` WITHOUT
        //     mutating the shared handler's vtable, binds render IAudioClient, and increments `observed_audio_streams` (+1);
        //   - Reusing the EXACT SAME handler instance (and a sibling instance of the same C++ class) for microphone
        //     (`DEVINTERFACE_AUDIO_CAPTURE`), `VAD\Process_Loopback`, and unrecognized paths forwards raw handler untouched:
        //     ZERO extra `GetActivateResult`, ZERO extra `QueryInterface`, ZERO vtable hooks on `MockMicOnlyAudioClient`!
        using PFN_SetAsyncBackend = void(__cdecl*)(void*);
        auto fnSetAsyncBackend = reinterpret_cast<PFN_SetAsyncBackend>(
            GetProcAddress(hMod, "uecap_set_test_activate_audio_async_backend_for_test"));
        if (!fnSetAsyncBackend) {
            std::fprintf(stderr, "[12G-child] Missing uecap_set_test_activate_audio_async_backend_for_test\n");
            return 36;
        }
        fnSetAsyncBackend(reinterpret_cast<void*>(&SyntheticActivateAudioAsyncBackend));

        Microsoft::WRL::ComPtr<MockActivateCompletionHandler> sharedHandler;
        sharedHandler.Attach(new MockActivateCompletionHandler());
        Microsoft::WRL::ComPtr<MockActivateCompletionHandler> siblingHandler;
        siblingHandler.Attach(new MockActivateCompletionHandler());

        // Step A: Confirmed render endpoint request -> observed (+1), handler vtable untouched (`!= 0xE9`)!
        {
            Microsoft::WRL::ComPtr<MockActivateAsyncOp> renAsyncOp;
            renAsyncOp.Attach(new MockActivateAsyncOp(true));
            g_nextSyntheticAsyncOp = renAsyncOp.Get();
            Microsoft::WRL::ComPtr<IActivateAudioInterfaceAsyncOperation> outOp;
            HRESULT hrRenAct = fnActAsync(
                L"\\\\?\\SWD#MMDEVAPI#synthetic_render#{e6327cad-dcec-4949-ae8a-991e976a79d2}",
                __uuidof(IAudioClient), nullptr, sharedHandler.Get(), &outOp);
            g_nextSyntheticAsyncOp = nullptr;

            void** renVt = *reinterpret_cast<void***>(static_cast<IActivateAudioInterfaceCompletionHandler*>(sharedHandler.Get()));
            if (FAILED(hrRenAct) || static_cast<const uint8_t*>(renVt[3])[0] == 0xE9) {
                fnSetAsyncBackend(nullptr);
                std::fprintf(stderr, "[12G-child] Render ActivateAudioInterfaceAsync failed or unexpectedly detoured shared handler vtable!\n");
                return 36;
            }
            if (!sharedHandler->lastClient ||
                FAILED(sharedHandler->lastClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, &synthWf, nullptr)))
            {
                fnSetAsyncBackend(nullptr);
                std::fprintf(stderr, "[12G-child] Async ActivateCompleted eRender Initialize failed\n");
                return 39;
            }
            expectedObs += 1;
            if (ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "observed_audio_streams") != expectedObs) {
                fnSetAsyncBackend(nullptr);
                std::fprintf(stderr, "[12G-child] Async ActivateCompleted eRender was NOT observed!\n");
                return 40;
            }
        }

        // Step B: Excluded microphone, Process_Loopback, and unknown paths on the SAME shared handler instance
        // AND sibling instance -> strictly ZERO extra GetActivateResult, ZERO extra QueryInterface, ZERO vtable hooks!
        struct NonRenderCase {
            const wchar_t*                     path;
            MockActivateCompletionHandler*     handler;
            const char*                        label;
        };
        const NonRenderCase nonRenderCases[3] = {
            { L"\\\\?\\SWD#MMDEVAPI#synthetic_mic#{2eef81be-33fa-4800-9670-1cd474972c3f}", sharedHandler.Get(),  "mic_same_instance" },
            { L"VAD\\Process_Loopback",                                                     siblingHandler.Get(), "loopback_same_class" },
            { L"\\\\?\\SWD#MMDEVAPI#unknown_custom_endpoint",                               sharedHandler.Get(),  "unknown_same_instance" },
        };
        for (const auto& tc : nonRenderCases) {
            Microsoft::WRL::ComPtr<MockMicOnlyAudioClient> micClient;
            micClient.Attach(new MockMicOnlyAudioClient());
            Microsoft::WRL::ComPtr<MockActivateAsyncOp> nonRenOp;
            nonRenOp.Attach(new MockActivateAsyncOp(static_cast<IAudioClient*>(micClient.Get())));
            tc.handler->lastClient.Reset();
            g_nextSyntheticAsyncOp = nonRenOp.Get();

            Microsoft::WRL::ComPtr<IActivateAudioInterfaceAsyncOperation> outOp;
            HRESULT hrAct = fnActAsync(tc.path, __uuidof(IAudioClient), nullptr, tc.handler, &outOp);
            g_nextSyntheticAsyncOp = nullptr;

            void** micVt = *reinterpret_cast<void***>(static_cast<IAudioClient3*>(micClient.Get()));
            const bool vtableHooked = (static_cast<const uint8_t*>(micVt[3])[0] == 0xE9) ||
                                      (static_cast<const uint8_t*>(micVt[20])[0] == 0xE9);
            if (FAILED(hrAct) || !tc.handler->lastClient ||
                nonRenOp->getResultCalls.load(std::memory_order_acquire) != 1 ||
                micClient->qiAudioClientCalls.load(std::memory_order_acquire) != 0 ||
                micClient->totalQiCalls.load(std::memory_order_acquire) != 1 ||
                vtableHooked)
            {
                fnSetAsyncBackend(nullptr);
                std::fprintf(stderr,
                    "[12G-child] Shared-handler zero-touch violated on %s! getRes=%u qiAC=%u qiTot=%u hooked=%d\n",
                    tc.label,
                    nonRenOp->getResultCalls.load(),
                    micClient->qiAudioClientCalls.load(),
                    micClient->totalQiCalls.load(),
                    vtableHooked ? 1 : 0);
                return 38;
            }
            if (FAILED(tc.handler->lastClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, &synthWf, nullptr)) ||
                ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "observed_audio_streams") != expectedObs)
            {
                fnSetAsyncBackend(nullptr);
                std::fprintf(stderr, "[12G-child] Non-render %s falsely incremented observed_audio_streams!\n", tc.label);
                return 38;
            }
        }
        fnSetAsyncBackend(nullptr);
    }

    mockEnum.Reset();
    enumerator.Reset();
    if (SUCCEEDED(hrCo)) CoUninitialize();
    v301.uninstallMod(mod);
    using PFN_Shut = void(__cdecl*)();
    if (auto fnShut = reinterpret_cast<PFN_Shut>(GetProcAddress(hMod, "uecap_shutdown"))) {
        fnShut();
    }
    return 0;
}

bool TestCase12G_ColdStartLazyLoadAndWasapiRenderFilter() {
    std::printf("[TEST] Case 12G: Cold-start LoadLibraryExW lazy hook + WASAPI eRender vs eCapture/Loopback (clean child process)\n");
    wchar_t selfPath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
    std::wstring cmd = std::wstring(L"\"") + selfPath + L"\" --early-observer-child";
    int rc = RunHiddenProcess(cmd, 20000);
    CHECK(rc == 0, ("EarlyObserver cold-start child exited with code " + std::to_string(rc)).c_str());
    return true;
}

int RunLateProbeWorkerChildMode(const std::filesystem::path& mainDll, const std::filesystem::path& workDir) {
    std::filesystem::create_directories(workDir);
    HMODULE hMod = LoadLibraryW(mainDll.c_str());
    if (!hMod) return 51;

    using PFN_InitEarly      = int(__cdecl*)(const wchar_t*);
    using PFN_Shut           = void(__cdecl*)();
    using PFN_SetDelay       = void(__cdecl*)(uint32_t);
    using PFN_NotifyInit     = void(__cdecl*)();
    using PFN_SetBarriers    = void(__cdecl*)(void*, void*, void*, void*);

    auto fnInitEarly   = reinterpret_cast<PFN_InitEarly>(GetProcAddress(hMod, "uecap_initialize_early_for_test"));
    auto fnShut        = reinterpret_cast<PFN_Shut>(GetProcAddress(hMod, "uecap_shutdown"));
    auto fnSetDelay    = reinterpret_cast<PFN_SetDelay>(GetProcAddress(hMod, "uecap_set_late_probe_delay_ms_for_test"));
    auto fnSetShutMs   = reinterpret_cast<PFN_SetDelay>(GetProcAddress(hMod, "uecap_set_shutdown_probe_drain_timeout_ms_for_test"));
    auto fnSetPostMs   = reinterpret_cast<PFN_SetDelay>(GetProcAddress(hMod, "uecap_set_post_init_late_fallback_delay_ms_for_test"));
    auto fnNotifyInit  = reinterpret_cast<PFN_NotifyInit>(GetProcAddress(hMod, "uecap_notify_unreal_init_for_test"));
    auto fnSetBarriers = reinterpret_cast<PFN_SetBarriers>(GetProcAddress(hMod, "uecap_set_late_probe_barriers_for_test"));
    if (!fnInitEarly || !fnShut || !fnSetDelay || !fnSetShutMs || !fnSetPostMs || !fnNotifyInit || !fnSetBarriers) {
        return 52;
    }

    // Part A (Round-5 P1 #1 Window 1): Hold WorkerThreadProc inside `RunIsolatedLateAttachFallback` BEFORE `m_probeMu`
    // registration while `Shutdown()` runs -> `m_acceptingLateProbes == false` MUST prevent spawning a post-shutdown probe!
    {
        HANDLE hPreReached = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hPreHold    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hPreReached || !hPreHold) return 56;
        fnSetDelay(0);
        fnSetPostMs(10);
        fnSetBarriers(hPreReached, hPreHold, nullptr, nullptr);
        fnInitEarly(workDir.c_str());
        fnNotifyInit();
        if (WaitForSingleObject(hPreReached, 3000) != WAIT_OBJECT_0) {
            SetEvent(hPreHold);
            fnSetBarriers(nullptr, nullptr, nullptr, nullptr);
            CloseHandle(hPreReached);
            CloseHandle(hPreHold);
            std::fprintf(stderr, "[12E-child] WorkerThreadProc did not reach pre-registration barrier!\n");
            return 56;
        }
        const uint64_t t0 = GetTickCount64();
        std::thread shutT([&]() { fnShut(); });
        Sleep(40); // Ensure Shutdown() ran RequestCancelActiveLateProbe() (`m_acceptingLateProbes = false`)!
        SetEvent(hPreHold);
        shutT.join();
        const uint64_t preShutMs = GetTickCount64() - t0;
        fnSetBarriers(nullptr, nullptr, nullptr, nullptr);
        CloseHandle(hPreReached);
        CloseHandle(hPreHold);
        if (preShutMs > 1000) {
            std::fprintf(stderr, "[12E-child] Pre-registration Shutdown() blocked %llu ms!\n", static_cast<unsigned long long>(preShutMs));
            return 57;
        }
    }

    // Part B (Round-5 P1 #1 Window 2): Hold Gen-1 probe thread inside `BindSwapChainVtable` COM phase (blocking!).
    // Call `Shutdown()` WHILE Gen-1 remains blocked -> `Shutdown()` MUST wake WorkerThreadProc and return in <500ms
    // BEFORE Gen-1 exits (proving `RequestCancelActiveLateProbe` never waits on COM/`m_bindCommitLock`!), and once
    // Gen-2 starts and Gen-1 is released, Gen-1 MUST fail stale generation check while Gen-2 completes!
    HANDLE hBindReached = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE hBindHold    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hBindReached || !hBindHold) return 58;
    fnSetDelay(0);
    fnSetPostMs(10);
    fnSetBarriers(nullptr, nullptr, hBindReached, hBindHold);
    fnInitEarly(workDir.c_str());
    fnNotifyInit();

    if (WaitForSingleObject(hBindReached, 5000) != WAIT_OBJECT_0) {
        SetEvent(hBindHold);
        fnSetBarriers(nullptr, nullptr, nullptr, nullptr);
        CloseHandle(hBindReached);
        CloseHandle(hBindHold);
        std::fprintf(stderr, "[12E-child] Gen-1 probe did not reach BindSwapChainVtable COM barrier!\n");
        return 53;
    }

    std::string stGen1 = CmdJson(hMod, R"({"op":"status"})");
    const uint64_t gen1Id = ExtractU64Field(stGen1, "late_probe_generation");
    if (gen1Id < 1 || !Contains(stGen1, "\"late_probe_active\":true")) {
        SetEvent(hBindHold);
        fnSetBarriers(nullptr, nullptr, nullptr, nullptr);
        CloseHandle(hBindReached);
        CloseHandle(hBindHold);
        std::fprintf(stderr, "[12E-child] Unexpected Gen-1 status at COM barrier: %s\n", stGen1.c_str());
        return 53;
    }

    // Call Shutdown() WHILE `hBindHold` is STILL UNSIGNALED (Gen-1 probe thread cannot exit yet!).
    fnSetShutMs(30);
    const uint64_t t0 = GetTickCount64();
    fnShut();
    const uint64_t shutElapsedMs = GetTickCount64() - t0;
    if (shutElapsedMs > 500) {
        SetEvent(hBindHold);
        fnSetBarriers(nullptr, nullptr, nullptr, nullptr);
        CloseHandle(hBindReached);
        CloseHandle(hBindHold);
        std::fprintf(stderr, "[12E-child] Shutdown() blocked %llu ms while Gen-1 was held in COM phase!\n",
                     static_cast<unsigned long long>(shutElapsedMs));
        return 54;
    }

    // Clear barriers for Gen-2, restart immediately WHILE Gen-1 is STILL held, then release Gen-1!
    fnSetBarriers(nullptr, nullptr, nullptr, nullptr);
    fnSetDelay(0);
    fnSetPostMs(15);
    fnInitEarly(workDir.c_str());
    fnNotifyInit();
    SetEvent(hBindHold);

    bool gen2Done = false;
    std::string lastSt;
    for (int i = 0; i < 60; ++i) {
        Sleep(40);
        lastSt = CmdJson(hMod, R"({"op":"status"})");
        const uint64_t completedGen = ExtractU64Field(lastSt, "late_probe_completed_gen");
        const uint64_t cancelledCnt = ExtractU64Field(lastSt, "late_probe_cancelled_count");
        if (cancelledCnt >= 1 && completedGen > gen1Id &&
            Contains(lastSt, "\"graphics_observer_mode\":\"late_attach_vtable_probe\"") &&
            Contains(lastSt, "\"hooks_installed\":true") &&
            Contains(lastSt, "\"late_fallback_retry_pending\":false"))
        {
            gen2Done = true;
            break;
        }
    }
    CloseHandle(hBindReached);
    CloseHandle(hBindHold);
    fnSetShutMs(5000);
    fnShut();
    if (!gen2Done) {
        std::fprintf(stderr, "[12E-child] Gen-2 worker probe did not complete after Gen-1 COM-barrier cancellation! last=%s\n", lastSt.c_str());
        return 55;
    }
    return 0;
}

class DirectLifoCamSeqRefl : public ICamSeqReflectionApi {
public:
    struct Obj { int id = 0; std::wstring name; int32_t sf = 0; int32_t df = 200; float subf = 0.0f; bool cutsDis = false; };
    struct Fn  { int kind = 0; }; // 1=SetRange, 2=SetCuts, 3=SetVt, 4=Destroy, 5=BeginSpawn, 6=FinSpawn, 7=SetLocRot, 8=GetStart, 9=GetCur, 10=GetEnd, 11=GetVt, 12=GetCuts
    struct Prop { int offset = 0; std::wstring cls; std::wstring nm; };

    Obj pc{ 1, L"PC_0" };
    Obj pawn{ 2, L"Pawn_0" };
    Obj world{ 3, L"World_0" };
    Obj world2{ 8, L"World_1" };
    Obj gps{ 4, L"GameplayStatics" };
    Obj camCls{ 5, L"CameraActorCls" };
    Obj spawnedCam{ 6, L"SpawnedCam" };
    Obj seqPlayer{ 7, L"SeqPlayer_0" };
    Obj* curVtPtr = &pawn;
    bool gcSpawnedCam = false;
    bool failStructLayout = false;
    bool failRestoreFrameRange = false;
    bool failSetVtRestore = false;
    bool failSetPlaybackPosCall = false;
    bool noopSetPlaybackPos = false;
    bool inWorld2 = false;
    std::function<void()> onSetVtRestoreCallback;

    Fn fnSetRange{ 1 }, fnSetCuts{ 2 }, fnSetVt{ 3 }, fnDestroy{ 4 };
    Fn fnBeginSpawn{ 5 }, fnFinSpawn{ 6 }, fnSetLocRot{ 7 };
    Fn fnGetStart{ 8 }, fnGetCur{ 9 }, fnGetEnd{ 10 }, fnGetVt{ 11 }, fnIsCuts{ 12 }, fnSetPos{ 13 };

    Prop pRetObj{ 0, L"ObjectProperty", L"ReturnValue" };
    Prop pBeginCtx{ 0, L"ObjectProperty", L"WorldContextObject" };
    Prop pBeginCls{ 8, L"ObjectProperty", L"ActorClass" };
    Prop pBeginRet{ 24, L"ObjectProperty", L"ReturnValue" };
    Prop pFinActor{ 8, L"ObjectProperty", L"Actor" };
    Prop pSetVtTarget{ 0, L"ObjectProperty", L"NewViewTarget" };
    Prop pSetCutsVal{ 0, L"BoolProperty", L"bDisable" };
    Prop pIsCutsRet{ 0, L"BoolProperty", L"ReturnValue" };
    Prop pRangeStart{ 0, L"IntProperty", L"StartFrame" };
    Prop pRangeDur{ 4, L"IntProperty", L"Duration" };
    Prop pRangeSub{ 8, L"FloatProperty", L"SubFrames" };
    Prop pGetTimeRet{ 0, L"StructProperty", L"ReturnValue" };
    Prop pSetPosParams{ 0, L"StructProperty", L"PlaybackParams" };
    Prop pLocArg{ 0, L"StructProperty", L"NewLocation" };
    Prop pRotArg{ 12, L"StructProperty", L"NewRotation" };

    std::vector<std::string> restoreLog;
    bool recordingRestore = false;
    int32_t curFrame = 10;
    float curSubFrame = 0.0f;

    bool IsValidObject(void* obj) override {
        if (!obj) return false;
        if (obj == &spawnedCam && gcSpawnedCam) return false;
        return true;
    }
    WeakObjectHandle MakeWeak(void* obj) override {
        if (!IsValidObject(obj)) return {};
        return WeakObjectHandle{ static_cast<const Obj*>(obj)->id, 77 };
    }
    void* ResolveWeak(WeakObjectHandle h) override {
        if (h.objectSerialNumber != 77) return nullptr;
        switch (h.objectIndex) {
            case 1: return &pc;
            case 2: return &pawn;
            case 3: return &world;
            case 8: return &world2;
            case 6: return gcSpawnedCam ? nullptr : &spawnedCam;
            case 7: return &seqPlayer;
            default: return nullptr;
        }
    }
    void* GetWorldOf(void* obj) override {
        if (!obj) return nullptr;
        if (obj == &spawnedCam && inWorld2) return &world;
        if (obj == &world) return &world;
        if (obj == &world2) return &world2;
        return inWorld2 ? &world2 : &world;
    }
    std::wstring GetObjectName(void* obj) override { return obj ? static_cast<Obj*>(obj)->name : L""; }
    std::wstring GetObjectFullName(void* obj) override { return obj ? static_cast<Obj*>(obj)->name : L""; }
    void* GetOuterObject(void*) override { return nullptr; }
    void* GetClassPrivate(void*) override { return nullptr; }
    std::vector<std::wstring> GetClassAndSuperNames(void*) override { return { L"Actor" }; }
    void* StaticFindObject(const wchar_t* path) override {
        if (!path) return nullptr;
        if (std::wcsstr(path, L"CameraActor")) return &camCls;
        if (std::wcsstr(path, L"GameplayStatics:BeginDeferredActorSpawnFromClass")) return &fnBeginSpawn;
        if (std::wcsstr(path, L"GameplayStatics:FinishSpawningActor")) return &fnFinSpawn;
        if (std::wcsstr(path, L"SetViewTargetWithBlend")) return &fnSetVt;
        if (std::wcsstr(path, L"GetViewTarget")) return &fnGetVt;
        if (std::wcsstr(path, L"K2_SetActorLocationAndRotation")) return &fnSetLocRot;
        if (std::wcsstr(path, L"K2_DestroyActor")) return &fnDestroy;
        if (std::wcsstr(path, L"SetDisableCameraCuts")) return &fnSetCuts;
        if (std::wcsstr(path, L"SetFrameRange")) return &fnSetRange;
        if (std::wcsstr(path, L"GetStartTime")) return &fnGetStart;
        if (std::wcsstr(path, L"GetCurrentTime")) return &fnGetCur;
        if (std::wcsstr(path, L"GetEndTime")) return &fnGetEnd;
        if (std::wcsstr(path, L"SetPlaybackPosition")) return &fnSetPos;
        return nullptr;
    }
    void* FindFirstByClass(const wchar_t*) override { return nullptr; }
    std::vector<void*> FindAllByClass(const wchar_t* cls) override {
        if (cls && std::wcscmp(cls, L"LevelSequencePlayer") == 0) return { &seqPlayer };
        return {};
    }
    void* FindPlayerController0(void*) override { return &pc; }
    void* ResolveGameplayStaticsCdo() override { return &gps; }
    double ReadWorldDeltaSecondsSec(void*, double fb) override { return fb; }
    void* FindFunctionByName(void*, const wchar_t* name) override {
        if (!name) return nullptr;
        if (std::wcscmp(name, L"SetFrameRange") == 0) return &fnSetRange;
        if (std::wcscmp(name, L"SetDisableCameraCuts") == 0) return &fnSetCuts;
        if (std::wcscmp(name, L"GetDisableCameraCuts") == 0) return &fnIsCuts;
        if (std::wcscmp(name, L"SetViewTargetWithBlend") == 0) return &fnSetVt;
        if (std::wcscmp(name, L"GetViewTarget") == 0) return &fnGetVt;
        if (std::wcscmp(name, L"K2_DestroyActor") == 0) return &fnDestroy;
        if (std::wcscmp(name, L"SetPlaybackPosition") == 0) return &fnSetPos;
        return nullptr;
    }
    bool InspectStructLayout(const wchar_t* path, RawStructInfo& out) override {
        out = RawStructInfo{};
        if (failStructLayout || !path) return false;
        if (std::wcscmp(path, L"/Script/CoreUObject.Vector") == 0) {
            out.structSize = 12;
            out.fields = {
                { L"X", L"FloatProperty", 0, 4, 1, 0, nullptr },
                { L"Y", L"FloatProperty", 4, 4, 1, 0, nullptr },
                { L"Z", L"FloatProperty", 8, 4, 1, 0, nullptr },
            };
            return true;
        }
        if (std::wcscmp(path, L"/Script/CoreUObject.Rotator") == 0) {
            out.structSize = 12;
            out.fields = {
                { L"Pitch", L"FloatProperty", 0, 4, 1, 0, nullptr },
                { L"Yaw", L"FloatProperty", 4, 4, 1, 0, nullptr },
                { L"Roll", L"FloatProperty", 8, 4, 1, 0, nullptr },
            };
            return true;
        }
        if (std::wcscmp(path, L"/Script/CoreUObject.Quat") == 0) {
            out.structSize = 16;
            out.fields = {
                { L"X", L"FloatProperty", 0, 4, 1, 0, nullptr },
                { L"Y", L"FloatProperty", 4, 4, 1, 0, nullptr },
                { L"Z", L"FloatProperty", 8, 4, 1, 0, nullptr },
                { L"W", L"FloatProperty", 12, 4, 1, 0, nullptr },
            };
            return true;
        }
        if (std::wcscmp(path, L"/Script/CoreUObject.Transform") == 0) {
            out.structSize = 48;
            out.fields = {
                { L"Rotation", L"StructProperty", 0, 16, 1, 0, nullptr },
                { L"Translation", L"StructProperty", 16, 12, 1, 0, nullptr },
                { L"Scale3D", L"StructProperty", 32, 12, 1, 0, nullptr },
            };
            return true;
        }
        if (std::wcscmp(path, L"/Script/CoreUObject.FrameNumber") == 0) {
            out.structSize = 4;
            out.fields = { { L"Value", L"IntProperty", 0, 4, 1, 0, nullptr } };
            return true;
        }
        if (std::wcscmp(path, L"/Script/CoreUObject.FrameTime") == 0) {
            out.structSize = 8;
            out.fields = {
                { L"FrameNumber", L"StructProperty", 0, 4, 1, 0, nullptr },
                { L"SubFrame", L"FloatProperty", 4, 4, 1, 0, nullptr },
            };
            return true;
        }
        if (std::wcscmp(path, L"/Script/CoreUObject.QualifiedFrameTime") == 0) {
            out.structSize = 16;
            out.fields = { { L"Time", L"StructProperty", 0, 8, 1, 0, nullptr } };
            return true;
        }
        if (std::wcscmp(path, L"/Script/MovieScene.MovieSceneSequencePlaybackParams") == 0) {
            out.structSize = 24;
            out.fields = { { L"Frame", L"StructProperty", 0, 8, 1, 0, nullptr } };
            return true;
        }
        return false;
    }
    bool InspectFunctionParams(void* uFn, uint16_t& psz, std::vector<ReflFieldDesc>& out) override {
        out.clear();
        auto* fn = static_cast<Fn*>(uFn);
        if (!fn) return false;
        psz = 64;
        auto pushP = [&](const Prop& pr, uint64_t flg) {
            out.push_back({ pr.nm, pr.cls, pr.offset, (pr.cls == L"BoolProperty" ? 1 : 8), 1, flg, const_cast<Prop*>(&pr) });
        };
        if (fn->kind == 1) {
            pushP(pRangeStart, 0x80); out.back().size = 4;
            pushP(pRangeDur, 0x80); out.back().size = 4;
            pushP(pRangeSub, 0x80); out.back().size = 4;
            return true;
        }
        if (fn->kind == 2) { pushP(pSetCutsVal, 0x80); return true; }
        if (fn->kind == 3) { pushP(pSetVtTarget, 0x80); return true; }
        if (fn->kind == 5) {
            pushP(pBeginCtx, 0x80);
            pushP(pBeginCls, 0x80);
            pushP(pBeginRet, 0x480);
            return true;
        }
        if (fn->kind == 6) {
            pushP(pFinActor, 0x80);
            pushP(pRetObj, 0x480);
            return true;
        }
        if (fn->kind == 11) { pushP(pRetObj, 0x480); return true; }
        if (fn->kind == 7) { pushP(pLocArg, 0x80); out.back().size = 12; pushP(pRotArg, 0x80); out.back().size = 12; return true; }
        if (fn->kind == 8 || fn->kind == 9 || fn->kind == 10) { pushP(pGetTimeRet, 0x480); out.back().size = 16; return true; }
        if (fn->kind == 12) { pushP(pIsCutsRet, 0x480); return true; }
        if (fn->kind == 13) { pushP(pSetPosParams, 0x80); out.back().size = 24; return true; }
        return true;
    }
    bool FindPropertyDesc(void*, const wchar_t*, ReflFieldDesc&) override { return false; }
    bool ReadBoolFromContainer(void*, const void* base, bool& out) override { out = (*static_cast<const uint8_t*>(base) != 0); return true; }
    bool WriteBoolInContainer(void*, void* base, bool v) override { *static_cast<uint8_t*>(base) = v ? 1 : 0; return true; }
    void* ReadObjectFromAddr(void*, const void* addr) override { void* p = nullptr; std::memcpy(&p, addr, sizeof(p)); return p; }
    bool WriteObjectAtAddr(void*, void* addr, void* val) override { std::memcpy(addr, &val, sizeof(val)); return true; }
    void* ReadObjectPropByName(void*, const wchar_t*) override { return nullptr; }
    bool WriteObjectPropByName(void*, const wchar_t*, void*) override { return false; }
    bool ReadBoolPropByName(void*, const wchar_t*, bool&) override { return false; }
    bool WriteBoolPropByName(void*, const wchar_t*, bool) override { return false; }
    bool ReadFloatOrDoublePropByName(void*, const wchar_t*, double&) override { return false; }
    bool WriteFloatOrDoublePropByName(void*, const wchar_t*, double) override { return false; }
    bool ReadInt32PropByName(void*, const wchar_t*, int32_t&) override { return false; }
    bool WriteInt32PropByName(void*, const wchar_t*, int32_t) override { return false; }
    bool WriteNameToBuffer(const wchar_t*, void*, int32_t) override { return true; }
    bool ReadNameFromBuffer(const void*, int32_t, std::wstring&) override { return false; }
    bool HasProcessEventPostHookSupport() const override { return true; }
    bool CallProcessEvent(void*, void* uFn, void* parms) override {
        auto* fn = static_cast<Fn*>(uFn);
        auto* buf = static_cast<uint8_t*>(parms);
        if (!fn) return false;
        if (fn->kind == 5 || fn->kind == 6) {
            void* p = &spawnedCam;
            std::memcpy(buf + (fn->kind == 5 ? 24 : 0), &p, sizeof(p));
        } else if (fn->kind == 11) {
            void* p = curVtPtr;
            std::memcpy(buf, &p, sizeof(p));
        } else if (fn->kind == 12) {
            buf[0] = seqPlayer.cutsDis ? 1 : 0;
        } else if (fn->kind == 2) {
            seqPlayer.cutsDis = (buf[0] != 0);
            if (recordingRestore) restoreLog.push_back("RestoreCameraCuts");
        } else if (fn->kind == 3) {
            if (recordingRestore && failSetVtRestore) return false;
            std::memcpy(&curVtPtr, buf, sizeof(curVtPtr));
            if (recordingRestore) {
                restoreLog.push_back("RestoreViewTarget");
                if (onSetVtRestoreCallback) {
                    auto cb = std::move(onSetVtRestoreCallback);
                    onSetVtRestoreCallback = nullptr;
                    cb();
                }
            }
        } else if (fn->kind == 4) {
            if (recordingRestore) restoreLog.push_back("DestroyActor");
        } else if (fn->kind == 1) {
            if (failRestoreFrameRange && recordingRestore) return false;
            std::memcpy(&seqPlayer.sf, buf, 4);
            std::memcpy(&seqPlayer.df, buf + 4, 4);
            std::memcpy(&seqPlayer.subf, buf + 8, 4);
            if (recordingRestore) restoreLog.push_back("RestoreFrameRange");
        } else if (fn->kind == 8) {
            std::memcpy(buf, &seqPlayer.sf, 4);
            float z = 0.0f;
            std::memcpy(buf + 4, &z, 4);
        } else if (fn->kind == 9) {
            std::memcpy(buf, &curFrame, 4);
            std::memcpy(buf + 4, &curSubFrame, 4);
        } else if (fn->kind == 10) {
            int32_t e = seqPlayer.sf + seqPlayer.df;
            std::memcpy(buf, &e, 4);
            std::memcpy(buf + 4, &seqPlayer.subf, 4);
        } else if (fn->kind == 13) {
            if (failSetPlaybackPosCall) return false;
            if (!noopSetPlaybackPos) {
                std::memcpy(&curFrame, buf, 4);
                std::memcpy(&curSubFrame, buf + 4, 4);
            }
        }
        return true;
    }
};

std::string SendRpcSyncWithTicks(MockHostBindings& host, HMODULE hMod, const std::string& reqJson) {
    std::atomic<bool> done{ false };
    std::string resp;
    std::thread caller([&]() {
        resp = CmdJson(hMod, reqJson);
        done.store(true, std::memory_order_release);
    });
    Sleep(10); // Allow caller thread to push GT command before first pump!
    for (int i = 0; i < 60 && !done.load(std::memory_order_acquire); ++i) {
        host.pumpEngineTick(0.016f);
        Sleep(5);
    }
    if (caller.joinable()) caller.join();
    return resp;
}

bool TestCase13_Layer1CameraFadeSequencerAndLifo(
    const std::filesystem::path& binDir,
    const std::filesystem::path& mainDll,
    const std::filesystem::path& workDir)
{
    std::printf("[TEST] Case 13: Layer-1 clear_camera_fade, idle zero hooks, UE4 float/UE5 double camera_ctl, sequence_playback_ranges, & strict LIFO\n");

    auto sendRpcSyncWithTicks = [](MockHostBindings& host, HMODULE hMod, const std::string& reqJson) -> std::string {
        return SendRpcSyncWithTicks(host, hMod, reqJson);
    };

    // --- 13A + 13B + 13C + 13D against real compiled main.dll + mock_ue4ss_exp.dll ---
    {
        MockHostBindings exp;
        CHECK(exp.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll");
        exp.resetState();
        void* mod = exp.loadAndStartMod(mainDll.c_str());
        CHECK(mod != nullptr, "start_mod failed on mock_ue4ss_exp.dll");
        exp.fireUnrealInit(mod);
        HMODULE hMod = exp.getModHandle();
        CHECK(hMod != nullptr, "Mock_GetLoadedModHandle returned null");

        MockEngineState* ms = exp.getState();
        CHECK(ms->activePrePeCallbacks == 1 && ms->activePostPeCallbacks == 0,
              "camera_sequencer_ctl must register ZERO PE Post/cam-seq hooks while idle");

        auto mp4Path = [&](const wchar_t* nm) {
            return EscapeJsonPath(workDir / nm);
        };

        // 13A-1: Active fade rejected under assert_not_fading (and true)
        ms->bEnableFading         = true;
        ms->fadeAmount            = 0.85;
        ms->fadeTimeRemaining     = 1.5;
        ms->bHoldFadeWhenFinished = true;
        ms->stopCameraFadeCalls   = 0;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13a_assert.mp4") +
            "\",\"clear_camera_fade\":\"assert_not_fading\"}"), "\"state\":\"starting\""), "13A assert start");
        for (int i = 0; i < 6; ++i) exp.pumpEngineTick(0.016f);
        CmdJson(hMod, R"({"op":"wait","timeout_ms":1500})");
        std::string stFail = CmdJson(hMod, R"({"op":"status"})");
        CHECK(Contains(stFail, "\"state\":\"failed\"") && Contains(stFail, "Active camera fade"), stFail.c_str());
        CHECK(ms->stopCameraFadeCalls == 0 && ms->bEnableFading, "assert_not_fading must not call StopCameraFade");

        // 13A-2: force_clear clears active fade via StopCameraFade and restores original values on stop
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13a_force.mp4") +
            "\",\"clear_camera_fade\":\"force_clear\"}"), "\"state\":\"starting\""), "13A force_clear start");
        exp.pumpEngineTick(0.016f);
        CHECK(ms->stopCameraFadeCalls >= 1 && !ms->bEnableFading &&
              std::fabs(ms->fadeAmount) < 0.001 && std::fabs(ms->fadeTimeRemaining) < 0.001,
              "force_clear must invoke StopCameraFade and zero fade state");
        exp.pumpEngineTick(0.016f);
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "force_clear must enter recording");
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        exp.pumpEngineTick(0.016f);
        CHECK(ms->bEnableFading && std::fabs(ms->fadeAmount - 0.85) < 0.01 &&
              std::fabs(ms->fadeTimeRemaining - 1.5) < 0.01 && ms->bHoldFadeWhenFinished,
              "force_clear must restore original camera fade properties on stop");
        ms->bEnableFading = false;
        ms->fadeAmount = 0.0;
        ms->fadeTimeRemaining = 0.0;
        ms->bHoldFadeWhenFinished = false;

        // 13A-3: Native C++ member-only PlayerCameraManager (UE5.5 StopCameraFade only, properties NOT reflected):
        // assert_not_fading must fail closed; force_clear must succeed via StopCameraFade!
        ms->camFadeNativeOnly   = true;
        ms->bEnableFading       = true;
        ms->stopCameraFadeCalls = 0;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13a_native_assert.mp4") +
            "\",\"clear_camera_fade\":\"assert_not_fading\"}"), "\"state\":\"starting\""), "13A native assert start");
        for (int i = 0; i < 6; ++i) exp.pumpEngineTick(0.016f);
        CmdJson(hMod, R"({"op":"wait","timeout_ms":1500})");
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "unreadable"), "Native assert_not_fading must fail closed cleanly");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13a_native_force.mp4") +
            "\",\"clear_camera_fade\":\"force_clear\"}"), "\"state\":\"starting\""), "13A native force_clear start");
        exp.pumpEngineTick(0.016f);
        exp.pumpEngineTick(0.016f);
        CHECK(ms->stopCameraFadeCalls >= 1 && !ms->bEnableFading &&
              Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""),
              "force_clear must work via StopCameraFade even without reflected fade properties");
        CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        exp.pumpEngineTick(0.016f);
        ms->camFadeNativeOnly = false;

        // 13A-4: Mistyped start parameters (camera_ctl, sequence_playback_ranges, clear_camera_fade) & JSON surrogate pairs
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13a_bad1.mp4") +
            "\",\"camera_ctl\":123}"), "invalid_camera_ctl_type"), "Mistyped camera_ctl must be rejected");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13a_bad2.mp4") +
            "\",\"sequence_playback_ranges\":42}"), "invalid_sequence_playback_ranges_type"), "Mistyped sequence_playback_ranges must be rejected");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13a_bad3.mp4") +
            "\",\"clear_camera_fade\":99}"), "invalid_clear_camera_fade_type"), "Mistyped clear_camera_fade must be rejected");
        CHECK(Contains(CmdJson(hMod, R"({"op":"sequence_ctl","ranges":[{"start_frame":1e20,"duration_frames":10}]})"),
            "out of int32"), "Out-of-bounds start_frame must fail validation");
        {
            JsonVal jSurr;
            MiniJsonParser pSurr(R"({"txt":"\uD83D\uDE00"})");
            CHECK(pSurr.Parse(jSurr) && jSurr.Get("txt")->strVal == "\xF0\x9F\x98\x80",
                  "MiniJsonParser must decode UTF-16 surrogate pairs to 4-byte UTF-8");
            JsonVal jBadSurr;
            MiniJsonParser pBadSurr(R"({"txt":"\uD83D"})");
            CHECK(!pBadSurr.Parse(jBadSurr), "MiniJsonParser must reject unpaired UTF-16 surrogates");
        }

        // 13B-0: Post hook registration failure must roll back Pre hook and fail closed!
        ms->failNextCamSeqRegCb = true;
        std::string failRegResp = CmdJson(hMod, R"({"op":"camera_ctl","mode":"tripod"})");
        CHECK(Contains(failRegResp, "\"ok\":false") && Contains(failRegResp, "cam_seq_hook_registration_failed"), failRegResp.c_str());
        CHECK(ms->activePrePeCallbacks == 1 && ms->activePostPeCallbacks == 0,
              "Failed camSeq PE Post hook registration must roll back Pre hook cleanly");

        // 13B: Arm camera_ctl tripod (worker thread sync wait) -> verify PE hooks armed -> restore -> verify hooks disarmed!
        std::string tripodResp = sendRpcSyncWithTicks(exp, hMod,
            R"({"op":"camera_ctl","mode":"tripod","fov":105,"aspect_ratio":2.39,"constrain_aspect_ratio":true,"wait_ms":2000})");
        CHECK(Contains(tripodResp, "\"armed\":true") && Contains(tripodResp, "\"anti_cut_active\":true"), tripodResp.c_str());
        CHECK(ms->activePrePeCallbacks == 2 && ms->activePostPeCallbacks == 1,
              "Arming camera_ctl must register camSeq Pre+Post PE hooks");
        CHECK(ms->spawnedCameraCount == 1 && ms->viewTargetKind == 1 &&
              std::fabs(ms->lastCameraFov - 105.0) < 0.05 &&
              std::fabs(ms->lastCameraAspectRatio - 2.39) < 0.01 &&
              ms->lastCameraConstrainAspect,
              "Tripod camera actor/FOV/aspect mismatch");

        std::string restResp = sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_camera","wait_ms":2000})");
        CHECK(Contains(restResp, "\"armed\":false") && ms->viewTargetKind == 0 && ms->destroyedCameraCount == 1,
              "restore_camera must restore original ViewTarget and destroy spawned CameraActor");
        for (int i = 0; i < 40 && (ms->activePostPeCallbacks > 0 || ms->activePrePeCallbacks > 1); ++i) {
            Sleep(15);
        }
        CHECK(ms->activePrePeCallbacks == 1 && ms->activePostPeCallbacks == 0,
              "Disarming camera_ctl must unregister camSeq PE hooks cleanly on WorkerThread");

        // 13C: Dual UE4 float (12B/2-arg) & UE5 double (24B/3-arg) follow + socket + keyframes + 3-pillar anti-cut + sequence ranges
        for (int pass = 0; pass < 2; ++pass) {
            const bool isUe5 = (pass == 1);
            ms->ue5DoubleLayout = isUe5;
            ms->useWorld2       = isUe5; // Simulate world travel / distinct runtime struct schema
            ms->followActorX    = 100.0;
            ms->followActorY    = 200.0;
            ms->followActorZ    = 50.0;
            ms->followActorYaw  = 90.0;
            ms->hasSocketHead   = true;
            ms->socketHeadX     = 110.0;
            ms->socketHeadY     = 205.0;
            ms->socketHeadZ     = 180.0;
            ms->hasSeqActor     = true;
            ms->cameraCutsDisabled = false;
            ms->seqStartFrame   = 0;
            ms->seqEndFrame     = 300;
            ms->seqEndSubFrame  = 0.75f;
            ms->seqCurrentFrame = 25;
            ms->seqCurSubFrame  = 0.25f;
            ms->currentWorldDt  = 0.5;

            std::string camReq =
                R"({"op":"camera_ctl","mode":"follow","target_class":"BP_HeroCharacter_C","socket":"head","target_yaw_mode":"follow_actor","relative_to_target":true,"trigger":"manual","keyframes":[{"t":0,"dx":0,"dy":-100,"dz":10,"fov":75,"ease":"linear"},{"t":1.0,"dx":0,"dy":100,"dz":30,"fov":115,"ease":"in_out_cubic"}]})";
            std::string fResp = sendRpcSyncWithTicks(exp, hMod, camReq);
            CHECK(Contains(fResp, isUe5 ? "\"vec_size_bytes\":24" : "\"vec_size_bytes\":12"), fResp.c_str());
            CHECK(Contains(fResp, "\"timeline_triggered\":false"), "Manual trigger must hold at t=0 before trigger_timeline");
            CHECK(std::fabs(ms->lastCameraX - 210.0) < 0.1 && std::fabs(ms->lastCameraY - 205.0) < 0.1 &&
                  std::fabs(ms->lastCameraZ - 190.0) < 0.1 && std::fabs(ms->lastCameraFov - 75.0) < 0.1,
                  "t=0 follow camera socket-anchored yaw-rotated pose mismatch");

            // Trigger external cut attempt -> 3 pillars must block BOTH SetDisableCameraCuts(false) AND SetViewTargetWithBlend(CutCam)!
            exp.triggerExternalCut();
            CHECK(ms->viewTargetKind == 1 && ms->cameraCutsDisabled, "3-pillar anti-cut must preserve SpawnedCamera and disable sequence cuts");

            // Direct native C++ ViewTarget cut (bypassing ProcessEvent!) -> Pillar 3 + GT tick must re-pin FTViewTarget & BlendTimeToGo=0!
            exp.simulateNativePcmCut();
            CHECK(ms->viewTargetKind == 2, "Mock native PCM cut setup failed");
            exp.pumpEngineTick(0.0f);
            CHECK(ms->viewTargetKind == 1 && std::fabs(ms->blendTimeToGo) < 0.001,
                  "Pillar 3 FTViewTarget pinning must re-pin bypassed native ViewTarget and zero BlendTimeToGo");

            std::string trigResp = sendRpcSyncWithTicks(exp, hMod, R"({"op":"trigger_timeline","source":"manual"})");
            CHECK(Contains(trigResp, "\"timeline_triggered\":true"), trigResp.c_str());
            exp.pumpEngineTick(0.5f); // Advances timelineElapsedSec to 0.5 -> in_out_cubic(0.5)=0.5 -> (0,0,20), fov=95
            CHECK(std::fabs(ms->lastCameraX - 110.0) < 0.1 && std::fabs(ms->lastCameraY - 205.0) < 0.1 &&
                  std::fabs(ms->lastCameraZ - 200.0) < 0.1 && std::fabs(ms->lastCameraFov - 95.0) < 0.1,
                  "t=0.5 in_out_cubic keyframe interpolation mismatch");
            exp.pumpEngineTick(0.5f); // Advances to t=1.0 -> (0,100,30) rotated 90 deg -> (-100,0,30) + socketHead = (10,205,210), fov=115
            CHECK(std::fabs(ms->lastCameraX - 10.0) < 0.1 && std::fabs(ms->lastCameraY - 205.0) < 0.1 &&
                  std::fabs(ms->lastCameraZ - 210.0) < 0.1 && std::fabs(ms->lastCameraFov - 115.0) < 0.1,
                  "t=1.0 final keyframe pose mismatch");

            std::string seqResp = sendRpcSyncWithTicks(exp, hMod,
                R"({"op":"sequence_ctl","ranges":[{"sequence":"Seq_0","start_frame":100,"duration_frames":120}]})");
            CHECK(Contains(seqResp, "\"verified\":true"), seqResp.c_str());
            CHECK(ms->seqSetFrameRangeLastArgs == (isUe5 ? 3 : 2), "SetFrameRange param count mismatch for UE4 vs UE5");
            CHECK(ms->seqStartFrame == 100 && ms->seqEndFrame == 220 && ms->seqCurrentFrame == 100 &&
                  ms->seqSetPlaybackPosCalls >= 1, "2-step frame range clamp + SetPlaybackPosition mismatch");

            std::string allResp = sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_all"})");
            CHECK(Contains(allResp, "\"armed\":false") && Contains(allResp, "\"sequence_ranges_active\":false"), allResp.c_str());
            CHECK(ms->seqStartFrame == 0 && ms->seqEndFrame == 300 && ms->viewTargetKind == 0 &&
                  !ms->cameraCutsDisabled && ms->destroyedCameraCount == ms->spawnedCameraCount &&
                  (!isUe5 || std::fabs(ms->seqEndSubFrame - 0.75f) < 0.01f) &&
                  ms->seqCurrentFrame == 25 && std::fabs(ms->seqCurSubFrame - 0.25f) < 0.01f,
                  "restore_all must cleanly restore frame range, SubFrames, playback cursor, cuts, view target, and destroy spawned camera");
        }

        // 13D: on_new_level_sequence_play MUST NOT fire on CreateLevelSequencePlayer alone; fires ONLY on Play!
        ms->ue5DoubleLayout = true;
        std::string playArm = sendRpcSyncWithTicks(exp, hMod,
            R"({"op":"camera_ctl","mode":"follow","socket":"head","trigger":"on_new_level_sequence_play","sequence_filter":"CS_BossIntro","keyframes":[{"t":0,"dx":-50,"dy":0,"dz":0,"fov":65},{"t":0.5,"dx":-150,"dy":0,"dz":10,"fov":85}]})");
        CHECK(Contains(playArm, "\"timeline_triggered\":false"), playArm.c_str());
        const uint64_t firesBeforeCreate = ExtractU64Field(playArm, "trigger_fired_count");
        exp.pumpEngineTick(0.2f);
        CHECK(Contains(CmdJson(hMod, R"({"op":"camera_status"})"), "\"timeline_triggered\":false"),
              "on_new_level_sequence_play must wait until LevelSequence Play fires");
        exp.simSeqCreateAndPlay(false); // Create ONLY — NOT Play!
        std::string afterCreateOnly = CmdJson(hMod, R"({"op":"camera_status"})");
        CHECK(Contains(afterCreateOnly, "\"timeline_triggered\":false") &&
              ExtractU64Field(afterCreateOnly, "trigger_fired_count") == firesBeforeCreate,
              "CreateLevelSequencePlayer alone MUST NOT trigger on_new_level_sequence_play");
        exp.simSeqCreateAndPlay(true); // Now actual Play fires!
        std::string afterPlay = CmdJson(hMod, R"({"op":"camera_status"})");
        CHECK(Contains(afterPlay, "\"timeline_triggered\":true") &&
              ExtractU64Field(afterPlay, "trigger_fired_count") == firesBeforeCreate + 1,
              afterPlay.c_str());
        sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_all"})");

        // 13D-2: Cross-module LIFO (disable_camera_cuts + session camera_ctl) + Persistent+Session camera layering
        //        + plain direct-Recording `on_capture_start` trigger!
        ms->hasSeqActor        = true;
        ms->cameraCutsDisabled = false;
        ms->seqStartFrame      = 0;
        ms->seqEndFrame        = 300;
        ms->seqCurrentFrame    = 25;
        std::string persistFollow = sendRpcSyncWithTicks(exp, hMod,
            R"({"op":"camera_ctl","mode":"follow","socket":"head","trigger":"on_capture_start","keyframes":[{"t":0,"dx":-40,"dy":0,"dz":5,"fov":70},{"t":1,"dx":-80,"dy":0,"dz":15,"fov":90}]})");
        CHECK(Contains(persistFollow, "\"persistent_camera_active\":true") && Contains(persistFollow, "\"timeline_triggered\":false"),
              persistFollow.c_str());

        // Plain `start` without engine_capture_options / explicit source_color_space -> direct Recording (`!waitGameThread`):
        // persistent `on_capture_start` camera MUST still trigger automatically!
        const uint64_t firesBeforePlainStart = ExtractU64Field(persistFollow, "trigger_fired_count");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d_plain_start.mp4") +
            "\",\"source_color_space\":\"sdr\"}"), "\"state\":\"recording\""), "Plain start direct Recording failed");
        exp.pumpEngineTick(0.016f);
        std::string stPlainAfter = CmdJson(hMod, R"({"op":"camera_status"})");
        CHECK(Contains(stPlainAfter, "\"timeline_triggered\":true") &&
              ExtractU64Field(stPlainAfter, "trigger_fired_count") == firesBeforePlainStart + 1,
              "Persistent on_capture_start must fire even on plain start entering Recording directly");
        sendRpcSyncWithTicks(exp, hMod, R"({"op":"stop","timeout_ms":2000})");
        exp.pumpEngineTick(0.016f);

        // Session with BOTH disable_camera_cuts:true AND session camera_ctl layered atop Persistent camera:
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d_layered.mp4") +
            "\",\"disable_camera_cuts\":true,\"camera_ctl\":{\"mode\":\"tripod\",\"fov\":110}}"), "\"state\":\"starting\""),
            "Layered session start failed");
        exp.pumpEngineTick(0.016f);
        exp.pumpEngineTick(0.016f);
        CHECK(Contains(CmdJson(hMod, R"({"op":"camera_status"})"), "\"session_camera_active\":true") &&
              ms->cameraCutsDisabled && ms->viewTargetKind == 1,
              "Session camera must layer cleanly over Persistent camera");
        sendRpcSyncWithTicks(exp, hMod, R"({"op":"stop","timeout_ms":2000})");
        exp.pumpEngineTick(0.016f);
        std::string stAfterSessStop = CmdJson(hMod, R"({"op":"camera_status"})");
        CHECK(Contains(stAfterSessStop, "\"session_camera_active\":false") &&
              Contains(stAfterSessStop, "\"persistent_camera_active\":true") &&
              Contains(stAfterSessStop, "\"armed\":true") && ms->viewTargetKind == 1,
              "Stopping Session camera must restore Persistent follow camera cleanly");
        sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_all"})");
        exp.pumpEngineTick(0.016f);
        CHECK(!ms->cameraCutsDisabled && ms->viewTargetKind == 0,
              "Cross-module LIFO restore_all must return cameraCutsDisabled=false and original ViewTarget");

        // 13D-4: ForceClearCameraFade readback failure & rollback failure retaining deferred snapshot
        ms->bEnableFading                 = true;
        ms->fadeAmount                    = 0.85;
        ms->fadeTimeRemaining             = 1.5;
        ms->bHoldFadeWhenFinished         = true;
        ms->leaveFadeNonZeroAfterStopOnce = true;
        ms->stopCameraFadeCalls           = 0;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d_fade_readfail.mp4") +
            "\",\"engine_capture_options\":{\"clear_camera_fade\":\"force_clear\"}}"), "\"state\":\"starting\""),
            "13D-4a force_clear start");
        for (int i = 0; i < 6; ++i) exp.pumpEngineTick(0.016f);
        CmdJson(hMod, R"({"op":"wait","timeout_ms":1500})");
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"failed\"") &&
              ms->bEnableFading && std::fabs(ms->fadeAmount - 0.85) < 0.01 && ms->bHoldFadeWhenFinished,
              "Post-stop non-zero FadeAmount readback must fail closed and roll back original fade state");

        ms->leaveFadeNonZeroAfterStopOnce = false;
        ms->fadeHideAfterStopLookups      = 0;
        ms->hideFadeAmountAfterStop       = true;
        ms->stopCameraFadeCalls           = 0;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d_fade_rb_fail.mp4") +
            "\",\"engine_capture_options\":{\"clear_camera_fade\":\"force_clear\"}}"), "\"state\":\"starting\""),
            "13D-4b force_clear start");
        for (int i = 0; i < 6; ++i) exp.pumpEngineTick(0.016f);
        CmdJson(hMod, R"({"op":"wait","timeout_ms":1500})");
        CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"failed\""),
              "Rollback-failure ForceClearCameraFade run must fail closed");
        ms->hideFadeAmountAfterStop = false;
        exp.pumpEngineTick(0.016f);
        CHECK(ms->bEnableFading && std::fabs(ms->fadeAmount - 0.85) < 0.01 &&
              std::fabs(ms->fadeTimeRemaining - 1.5) < 0.01 && ms->bHoldFadeWhenFinished,
              "Failed ForceClearCameraFade rollback must retain snapshot in deferred restore until retry succeeds");
        ms->bEnableFading = false; ms->fadeAmount = 0.0; ms->fadeTimeRemaining = 0.0; ms->bHoldFadeWhenFinished = false;

        // 13D-5: Cross-module LIFO during in-recording `restore_all` & GT-stalled timeout `stop`
        ms->hasSeqActor = true; ms->cameraCutsDisabled = false; ms->viewTargetKind = 0;
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"camera_ctl","mode":"tripod","fov":92})"), "\"persistent_camera_active\":true"),
              "13D-5 persistent tripod arm failed");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d_rec_restore_all.mp4") +
            "\",\"disable_camera_cuts\":true,\"camera_ctl\":{\"mode\":\"tripod\",\"fov\":105}}"), "\"state\":\"starting\""),
            "13D-5a start");
        exp.pumpEngineTick(0.016f);
        exp.pumpEngineTick(0.016f);
        CHECK(ms->cameraCutsDisabled && ms->viewTargetKind == 1 &&
              Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""),
              "13D-5a must reach recording with cuts disabled & camera armed");
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_all"})"), "\"ok\":true"),
              "In-recording restore_all RPC failed");
        exp.pumpEngineTick(0.016f);
        CHECK(!ms->cameraCutsDisabled && ms->viewTargetKind == 0,
              "In-recording restore_all must respect cross-module LIFO and leave cameraCutsDisabled=false");
        sendRpcSyncWithTicks(exp, hMod, R"({"op":"stop","timeout_ms":2000})");
        exp.pumpEngineTick(0.016f);

        ms->cameraCutsDisabled = false; ms->viewTargetKind = 0;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d_gt_timeout_stop.mp4") +
            "\",\"disable_camera_cuts\":true,\"camera_ctl\":{\"mode\":\"tripod\",\"fov\":112}}"), "\"state\":\"starting\""),
            "13D-5b start");
        exp.pumpEngineTick(0.016f);
        exp.pumpEngineTick(0.016f);
        CHECK(ms->cameraCutsDisabled && ms->viewTargetKind == 1, "13D-5b armed state mismatch");
        // Intentionally call stop WITHOUT pumping GT ticks so CamSeq sync restore hits its 2500ms timeout
        // and queues both CamSeq restore and EngineGt Restore onto the next GT tick:
        sendRpcSyncWithTicks(exp, hMod, R"({"op":"stop","timeout_ms":3500})");
        exp.pumpEngineTick(0.016f);
        CHECK(!ms->cameraCutsDisabled && ms->viewTargetKind == 0,
              "GT-stalled stop must unwind Session CamSeq before EngineGt on next GT tick (no LIFO reversal!)");

        // 13D-5c: P1 #1 reverse order (EngineGt disable_camera_cuts=true -> during recording enable Persistent camera_ctl -> stop -> restore_camera)
        ms->hasSeqActor = true; ms->cameraCutsDisabled = false; ms->viewTargetKind = 0;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d_eng_then_persist.mp4") +
            "\",\"disable_camera_cuts\":true}"), "\"state\":\"starting\""), "13D-5c start");
        exp.pumpEngineTick(0.016f);
        exp.pumpEngineTick(0.016f);
        CHECK(ms->cameraCutsDisabled && Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""),
              "13D-5c must enter recording with cameraCutsDisabled=true");
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"camera_ctl","mode":"tripod","fov":99})"),
              "\"persistent_camera_active\":true"), "13D-5c arm Persistent camera during recording failed");
        CHECK(ms->viewTargetKind == 1 && ms->cameraCutsDisabled, "13D-5c armed persistent state mismatch");
        sendRpcSyncWithTicks(exp, hMod, R"({"op":"stop","timeout_ms":2000})");
        exp.pumpEngineTick(0.016f);
        CHECK(ms->viewTargetKind == 1 && ms->cameraCutsDisabled,
              "Stop must keep armed Persistent camera active during inter-session gap");
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_camera"})"), "\"armed\":false"),
              "13D-5c restore_camera failed");
        CHECK(!ms->cameraCutsDisabled && ms->viewTargetKind == 0,
              "restore_camera after stop MUST restore EngineGt pre-session cameraCutsDisabled=false (handoff baseline!)");

        // 13D-5d: P1 #1 symmetric order (Persistent camera_ctl BEFORE recording -> start disable_camera_cuts=true -> mid-recording restore_camera -> stop)
        ms->hasSeqActor = true; ms->cameraCutsDisabled = false; ms->viewTargetKind = 0;
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"camera_ctl","mode":"tripod","fov":97})"),
              "\"persistent_camera_active\":true"), "13D-5d pre-session persistent arm failed");
        CHECK(ms->viewTargetKind == 1 && ms->cameraCutsDisabled, "13D-5d pre-session state mismatch");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d_persist_then_eng.mp4") +
            "\",\"disable_camera_cuts\":true}"), "\"state\":\"starting\""), "13D-5d start");
        exp.pumpEngineTick(0.016f);
        exp.pumpEngineTick(0.016f);
        CHECK(ms->cameraCutsDisabled && Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""),
              "13D-5d must enter recording with cameraCutsDisabled=true");
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_camera"})"), "\"armed\":false"),
              "13D-5d mid-recording restore_camera failed");
        CHECK(ms->viewTargetKind == 0 && ms->cameraCutsDisabled,
              "Mid-recording restore_camera MUST release ViewTarget while keeping cameraCutsDisabled=true for active EngineGt!");
        sendRpcSyncWithTicks(exp, hMod, R"({"op":"stop","timeout_ms":2000})");
        exp.pumpEngineTick(0.016f);
        CHECK(!ms->cameraCutsDisabled && ms->viewTargetKind == 0,
              "13D-5d stop MUST unwind handed-off baseline back to cameraCutsDisabled=false!");

        // 13D-5e: Round 5 multi-layer ViewTarget handoff (initial independent CameraActor A (kind=2) -> Persistent P -> Session S -> mid-recording restore_camera destroys & GCs P -> stop restores independent A (kind=2) NOT Pawn!)
        ms->hasSeqActor = true; ms->cameraCutsDisabled = false; ms->viewTargetKind = 2; ms->pendingViewTargetKind = 0;
        ms->destroyedCameraCount = 0;
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"camera_ctl","mode":"tripod","fov":91})"),
              "\"persistent_camera_active\":true"), "13D-5e persistent tripod arm failed");
        CHECK(ms->viewTargetKind == 1, "13D-5e persistent lock mismatch");
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d_vt_handoff.mp4") +
            "\",\"camera_ctl\":{\"mode\":\"tripod\",\"fov\":105}}"), "\"state\":\"starting\""), "13D-5e start");
        exp.pumpEngineTick(0.016f);
        exp.pumpEngineTick(0.016f);
        CHECK(ms->viewTargetKind == 1 && ms->spawnedCameraAlive &&
              Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\"") &&
              Contains(CmdJson(hMod, R"({"op":"camera_status"})"), "\"session_camera_active\":true"),
              "13D-5e must enter recording with Session camera S active");
        const int destroyedBeforeRest = ms->destroyedCameraCount;
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_camera"})"), "\"ok\":true"),
              "13D-5e mid-recording restore_camera failed");
        CHECK(ms->destroyedCameraCount == destroyedBeforeRest + 1 && ms->spawnedCameraAlive && ms->viewTargetKind == 1,
              "Mid-recording restore_camera must destroy Persistent P while keeping Session S locked!");
        sendRpcSyncWithTicks(exp, hMod, R"({"op":"stop","timeout_ms":2000})");
        exp.pumpEngineTick(0.016f);
        CHECK(!ms->spawnedCameraAlive && ms->viewTargetKind == 2 && !ms->cameraCutsDisabled,
              "13D-5e stop after Persistent P destruction MUST unwind ViewTarget back to original CameraActor A (kind=2), NOT Pawn!");
        ms->viewTargetKind = 0;

        // 13D-6: Third-pillar anti-cut independent verification (disable SetViewTargetWithBlend automatic blend clear)
        ms->disableSetVtBlendClear = true; ms->viewTargetKind = 0; ms->pendingViewTargetKind = 0; ms->blendTimeToGo = 0.0; ms->blendTotalTime = 0.0;
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"camera_ctl","mode":"tripod","fov":88})"), "\"armed\":true"),
              "13D-6 tripod arm failed");
        exp.simulateNativePcmCut();
        CHECK(ms->viewTargetKind == 2 && ms->pendingViewTargetKind == 2 && ms->blendTimeToGo > 0.1,
              "Simulated native PCM cut state mismatch");
        exp.pumpEngineTick(0.016f);
        CHECK(ms->viewTargetKind == 1 && ms->pendingViewTargetKind == 0 && std::fabs(ms->blendTimeToGo) < 1e-6,
              "PinViewTargetOnGt Pillar 3 must explicitly clear PendingViewTarget and BlendTimeToGo");
        ms->disableSetVtBlendClear = false;
        sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_all"})");

        // 13D-6b: P1 #2 with REAL UE `GetViewTarget()` returning PendingViewTarget B during A->B blend:
        // preserve PendingViewTarget + BlendTimeToGo(0.4) + BlendParams.BlendTime(1.0) + BlendFunction(4) + BlendExp(2.5) + bLockOutgoing(true),
        // AND fail closed in UE5.5 native-only when active blend exists without truncating!
        ms->viewTargetKind = 0; ms->pendingViewTargetKind = 2; ms->blendTimeToGo = 0.4; ms->blendTotalTime = 1.0;
        ms->blendFunc = 4; ms->blendExp = 2.5; ms->lockOutgoing = true;
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"camera_ctl","mode":"tripod","fov":86})"), "\"armed\":true"),
              "13D-6b reflected blend tripod arm failed");
        CHECK(ms->viewTargetKind == 1 && ms->pendingViewTargetKind == 0 && std::fabs(ms->blendTimeToGo) < 1e-6,
              "13D-6b tripod must clear active transition while armed");
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_camera"})"), "\"armed\":false"),
              "13D-6b restore_camera failed");
        CHECK(ms->viewTargetKind == 0 && ms->pendingViewTargetKind == 2 &&
              std::fabs(ms->blendTimeToGo - 0.4) < 1e-3 &&
              std::fabs(ms->blendTotalTime - 1.0) < 1e-3 &&
              ms->blendFunc == 4 && std::fabs(ms->blendExp - 2.5) < 1e-3 && ms->lockOutgoing,
              "restore_camera must restore pre-lock PendingViewTarget, BlendTimeToGo(0.4), BlendParams.BlendTime(1.0), BlendFunction, BlendExp, and bLockOutgoing!");

        ms->blendPropsNativeOnly = true; // Simulate build where BlendTimeToGo & BlendParams are native non-UPROPERTY!
        ms->viewTargetKind = 0; ms->pendingViewTargetKind = 2; ms->blendTimeToGo = 0.35; ms->blendTotalTime = 1.0;
        ms->blendFunc = 3; ms->blendExp = 1.8; ms->lockOutgoing = true;
        const int spawnedBeforeUnrefl = ms->spawnedCameraCount;
        std::string nativeBlendResp = sendRpcSyncWithTicks(exp, hMod, R"({"op":"camera_ctl","mode":"tripod","fov":85})");
        CHECK(Contains(nativeBlendResp, "\"ok\":false") && Contains(nativeBlendResp, "active_camera_blend_unreflected"),
              "UE5.5 native-only active blend MUST fail closed even when GetViewTarget() returns PendingViewTarget B!");
        CHECK(ms->spawnedCameraCount == spawnedBeforeUnrefl && ms->viewTargetKind == 0 &&
              ms->pendingViewTargetKind == 2 && std::fabs(ms->blendTimeToGo - 0.35) < 1e-3 &&
              std::fabs(ms->blendTotalTime - 1.0) < 1e-3 &&
              ms->blendFunc == 3 && std::fabs(ms->blendExp - 1.8) < 1e-3 && ms->lockOutgoing,
              "Failed native-only camera lock must leave active 0.35/1.0s blend untouched and spawn zero cameras!");

        // Once native-only has NO active blend (pendingViewTargetKind == 0), tripod lock & restore MUST succeed cleanly!
        ms->pendingViewTargetKind = 0; ms->blendTimeToGo = 0.0; ms->blendTotalTime = 0.0; ms->blendFunc = 0; ms->blendExp = 0.0; ms->lockOutgoing = false;

        // 13D-7: P1 #10 & P1 #3(a) — Off-GT synchronous stop waits for plain EngineGt restore (`host_restored:true`, `engine_restore_pending:false`),
        // AND direct on-GT stop on plain EngineGt session returns asynchronously (`async_stop_dispatched:true`) without GT<->Worker deadlock!
        ms->bUseFixedFrameRate = false;
        ms->fixedFrameRate = 37.0f;
        ms->currentWorldDt = 1.0 / 60.0;
        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d7_offgt_sync.mp4") +
            "\",\"engine_capture_options\":{\"fixed_fps\":60}}"), "\"state\":\"starting\""), "13D-7 off-GT start");
        exp.pumpEngineTick(0.016f);
        exp.pumpEngineTick(0.016f);
        CHECK(ms->bUseFixedFrameRate && Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""),
              "13D-7 off-GT session must enter recording with FixedFrameRate=60");
        const std::string offGtStopResp = sendRpcSyncWithTicks(exp, hMod, R"({"op":"stop","timeout_ms":2000})");
        CHECK(Contains(offGtStopResp, "\"host_restored\":true") &&
              Contains(offGtStopResp, "\"engine_restore_pending\":false") &&
              !ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f,
              ("13D-7 off-GT stop must synchronously await EngineGt restore before returning: " + offGtStopResp).c_str());

        CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + mp4Path(L"case13d7_ongt_async.mp4") +
            "\",\"engine_capture_options\":{\"fixed_fps\":60}}"), "\"state\":\"starting\""), "13D-7 on-GT start");
        exp.pumpEngineTick(0.016f);
        exp.pumpEngineTick(0.016f);
        CHECK(ms->bUseFixedFrameRate, "13D-7 on-GT session must arm FixedFrameRate=60");
        const uint64_t tOnGtStop0 = GetTickCount64();
        const std::string onGtStopResp = CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
        const uint64_t onGtStopMs = GetTickCount64() - tOnGtStop0;
        CHECK(Contains(onGtStopResp, "\"async_stop_dispatched\":true") && onGtStopMs < 500,
              ("13D-7 plain on-GT stop must return async immediately without GT deadlock: " + onGtStopResp).c_str());
        exp.pumpEngineTick(0.016f);
        CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f,
              "13D-7 next GT tick must complete queued EngineGt restore cleanly");
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"camera_ctl","mode":"tripod","fov":85})"), "\"armed\":true"),
              "13D-6b native-only idle tripod arm failed");
        CHECK(ms->viewTargetKind == 1 && ms->pendingViewTargetKind == 0, "13D-6b native-only idle lock state mismatch");
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_camera"})"), "\"armed\":false"),
              "13D-6b native-only idle restore failed");
        CHECK(ms->viewTargetKind == 0 && ms->pendingViewTargetKind == 0, "13D-6b native-only idle viewTarget restore mismatch");
        ms->blendPropsNativeOnly = false;

        // 13D-7c: P1 #3 SetPlaybackPosition restore MUST use UpdateMethod=Jump(1), PositionType=Frame(0), bHasJumped=true
        ms->hasSeqActor = true; ms->seqStartFrame = 0; ms->seqEndFrame = 300; ms->seqCurrentFrame = 200;
        ms->seqSetPlaybackPosCalls = 0; ms->seqLastUpdateMethod = -1; ms->seqLastPosType = -1; ms->seqLastHasJumped = false;
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod,
            R"({"op":"sequence_ctl","ranges":[{"start_frame":10,"duration_frames":80}]})"), "\"ok\":true"),
            "13D-7c sequence_ctl arm failed");
        ms->seqCurrentFrame = 40;
        CHECK(Contains(sendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_all"})"), "\"ok\":true"), "13D-7c restore_all failed");
        CHECK(ms->seqSetPlaybackPosCalls >= 1 && ms->seqLastUpdateMethod == 1 &&
              ms->seqLastPosType == 0 && ms->seqLastHasJumped && ms->seqCurrentFrame == 200,
              "Sequence cursor restore must use EUpdatePositionMethod::Jump (1) + bHasJumped=true so Event Tracks never fire!");

        // 13D-7a: Bad SetFrameRange parameter schema must fail closed before mutating sequence range
        ms->badSeqSetFrameRangeSchema = true; ms->seqSetFrameRangeCalls = 0; ms->seqStartFrame = 0; ms->seqEndFrame = 300;
        std::string badSchemaResp = sendRpcSyncWithTicks(exp, hMod,
            R"({"op":"sequence_ctl","ranges":[{"start_frame":10,"duration_frames":50}]})");
        CHECK(Contains(badSchemaResp, "\"ok\":false") && ms->seqSetFrameRangeCalls == 0 &&
              ms->seqStartFrame == 0 && ms->seqEndFrame == 300,
              "Mismatched SetFrameRange parameter schema must fail closed without invoking ProcessEvent");
        ms->badSeqSetFrameRangeSchema = false;

        // 13D-3: Re-entrant self-uninstall inside SetViewTargetWithBlend reflection call (P0 zero-UAF/wrong-thread check!)
        ms->selfUninstallOnSetVtMod = mod;
        CmdJson(hMod, R"({"op":"camera_ctl","mode":"tripod","fov":95,"wait_ms":0})");
        exp.pumpEngineTick(0.016f);
        for (int i = 0; i < 60 && ms->activeCallbackCount > 0; ++i) {
            Sleep(10);
        }
        CHECK(ms->activeCallbackCount == 0 && !ms->selfDeadlockDetected,
              "Re-entrant self-uninstall inside PinViewTargetOnGt must unwind cleanly with 0 active callbacks & 0 deadlock");
    }

    // --- 13D-7b + 13D-8 + 13D-9 + 13D-10: Sync unload mid-SetFrameRange, HDR-timeout on_capture_start, ProcessEventPre fallback & P0 #2 race ---
    {
        MockHostBindings exp2;
        CHECK(exp2.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll (2)");
        auto mp4Path2 = [&](const wchar_t* nm) { return EscapeJsonPath(workDir / nm); };

        // 13D-7b: Sync unload inside SetFrameRange reflection call
        exp2.resetState();
        void* modB = exp2.loadAndStartMod(mainDll.c_str());
        CHECK(modB != nullptr, "13D-7b start_mod failed");
        exp2.fireUnrealInit(modB);
        HMODULE hModB = exp2.getModHandle();
        MockEngineState* msB = exp2.getState();
        msB->hasSeqActor = true;
        msB->seqStartFrame = 10; msB->seqEndFrame = 250;
        msB->selfUninstallOnSeqSetFrameRangeMod = modB;
        CmdJson(hModB, R"({"op":"sequence_ctl","ranges":[{"start_frame":30,"duration_frames":60}],"wait_ms":0})");
        exp2.pumpEngineTick(0.016f);
        for (int i = 0; i < 60 && msB->activeCallbackCount > 0; ++i) Sleep(10);
        CHECK(msB->activeCallbackCount == 0 && !msB->selfDeadlockDetected &&
              msB->seqStartFrame == 10 && msB->seqEndFrame == 250 && msB->seqSetFrameRangeCalls >= 1,
              "Sync unload inside SetFrameRange must restore original sequence range with 0 active callbacks & 0 deadlock");
        if (auto fnWaitTd = reinterpret_cast<int(__cdecl*)(uint32_t)>(GetProcAddress(hModB, "uecap_wait_deferred_teardowns_for_test"))) {
            CHECK(fnWaitTd(2000) == 1, "13D-7b deferred teardown drain timeout");
        }

        // 13D-8: HDR-probe timeout fallback -> Recording must trigger persistent `on_capture_start`
        exp2.resetState();
        void* modC = exp2.loadAndStartMod(mainDll.c_str());
        CHECK(modC != nullptr, "13D-8 start_mod failed");
        exp2.fireUnrealInit(modC);
        HMODULE hModC = exp2.getModHandle();
        CHECK(Contains(sendRpcSyncWithTicks(exp2, hModC,
            R"({"op":"camera_ctl","mode":"tripod","trigger":"on_capture_start","fov":82})"), "\"armed\":true"),
            "13D-8 persistent camera_ctl arm failed");
        CHECK(Contains(CmdJson(hModC, "{\"op\":\"start\",\"output_path\":\"" + mp4Path2(L"case13d_hdr_timeout.mp4") +
            "\",\"engine_ack_timeout_ms\":100}"), "\"state\":\"starting\""),
            "13D-8 plain HDR-probe start must enter starting");
        std::string stHdr;
        for (int i = 0; i < 30; ++i) {
            Sleep(25);
            stHdr = CmdJson(hModC, R"({"op":"status"})");
            if (Contains(stHdr, "\"state\":\"recording\"")) break;
        }
        CHECK(Contains(stHdr, "\"state\":\"recording\""), "HDR probe timeout must fall back to recording");
        CHECK(Contains(CmdJson(hModC, R"({"op":"camera_status"})"), "\"timeline_triggered\":false"),
              "Before next GT tick, timeline_triggered should await NotifyCaptureStart command");
        exp2.pumpEngineTick(0.016f);
        CHECK(Contains(CmdJson(hModC, R"({"op":"camera_status"})"), "\"timeline_triggered\":true"),
              "HDR probe timeout -> Recording must fire NotifyCaptureStartedAsync (`on_capture_start`)");
        sendRpcSyncWithTicks(exp2, hModC, R"({"op":"stop","timeout_ms":2000})");
        sendRpcSyncWithTicks(exp2, hModC, R"({"op":"restore_all"})");
        exp2.uninstallMod(modC);

        // 13D-9: ProcessEventPre-only fallback advances CamSeq timeline once per real UE frame step (dt != 0)
        exp2.resetState();
        MockEngineState* msD = exp2.getState();
        msD->engineTickAvailable   = false;
        msD->hasGetFrameCount      = false;
        msD->hasGetRealTimeSeconds = true;
        msD->realTimeSeconds       = 10.0;
        msD->currentWorldDt        = 0.5;
        void* modD = exp2.loadAndStartMod(mainDll.c_str());
        CHECK(modD != nullptr, "13D-9 start_mod failed");
        exp2.fireUnrealInit(modD);
        HMODULE hModD = exp2.getModHandle();
        auto sendRpcPe = [](MockHostBindings& host, HMODULE hM, const std::string& reqJson) -> std::string {
            std::atomic<bool> done{ false };
            std::string resp;
            std::thread caller([&]() {
                resp = CmdJson(hM, reqJson);
                done.store(true, std::memory_order_release);
            });
            Sleep(10);
            for (int i = 0; i < 60 && !done.load(std::memory_order_acquire); ++i) {
                host.pumpProcessEvent();
                Sleep(5);
            }
            if (caller.joinable()) caller.join();
            return resp;
        };
        CHECK(Contains(sendRpcPe(exp2, hModD,
            R"({"op":"camera_ctl","mode":"follow","socket":"head","trigger":"immediate","keyframes":[{"t":0,"fov":70},{"t":1,"fov":90}]})"),
            "\"armed\":true"), "13D-9 PE-only arm failed");
        exp2.pumpProcessEvent(); // Same worldTime=10.0 -> observedNewFrame=false -> dt=0
        CHECK(std::fabs(msD->lastCameraFov - 70.0) < 0.05,
              "Duplicate ProcessEvent within same frame must NOT advance CamSeq timeline");
        msD->realTimeSeconds = 10.5;
        exp2.pumpProcessEvent(); // Real frame step -> dt=0.5 -> fov linearly interpolated to 80
        CHECK(std::fabs(msD->lastCameraFov - 80.0) < 0.1,
              "ProcessEventPre fallback must propagate real frame step to CamSeq timeline (expected fov ~80)");
        exp2.pumpProcessEvent(); // Same 10.5 again -> must remain 80.0
        CHECK(std::fabs(msD->lastCameraFov - 80.0) < 0.1,
              "Second ProcessEvent on same 10.5 frame must NOT double-advance CamSeq timeline");
        msD->realTimeSeconds = 11.0;
        CHECK(Contains(sendRpcPe(exp2, hModD,
            R"({"op":"camera_ctl","mode":"follow","socket":"head","trigger":"immediate","smooth_hz":1,"keyframes":[{"t":0,"dx":0,"yaw":0,"fov":70},{"t":1,"dx":100,"yaw":60,"fov":90}]})"),
            "\"armed\":true"), "13D-9 smoothed PE-only arm failed");
        msD->realTimeSeconds = 11.5;
        exp2.pumpProcessEvent();
        const double fov = msD->lastCameraFov, x = msD->lastCameraX, yaw = msD->lastCameraYaw;
        const double alpha = 1.0 - std::exp(-0.5);
        CHECK(std::fabs(fov - (70 + 10 * alpha)) < 0.05 && std::fabs(yaw - 30 * alpha) < 0.05 &&
              std::fabs(x - (msD->socketHeadX + 50 * alpha)) < 0.05, "13D-9 expected an intermediate smoothed pose");
        const int sameFrameFinds = msD->findAllOfCalls;
        for (int i = 0; i < 10; ++i) exp2.pumpProcessEvent();
        CHECK(msD->findAllOfCalls == sameFrameFinds, "13D-9 duplicate PE re-enumerated camera controllers");
        CHECK(msD->lastCameraFov == fov && msD->lastCameraX == x && msD->lastCameraYaw == yaw,
              "13D-9 duplicate PE overwrote smoothed pose");
        sendRpcPe(exp2, hModD, R"({"op":"restore_all"})");
        exp2.uninstallMod(modD);

        // 13D-10: P0 #2 concurrent idle-unregister vs re-arm & callback-triggered uninstall under lock-free SetCamSeqHooksEnabled
        exp2.resetState();
        void* modE = exp2.loadAndStartMod(mainDll.c_str());
        CHECK(modE != nullptr, "13D-10 start_mod failed");
        exp2.fireUnrealInit(modE);
        HMODULE hModE = exp2.getModHandle();
        MockEngineState* msE = exp2.getState();
        for (int iter = 0; iter < 5; ++iter) {
            CHECK(Contains(sendRpcSyncWithTicks(exp2, hModE, R"({"op":"camera_ctl","mode":"tripod","fov":91})"),
                  "\"armed\":true"), "13D-10 loop arm failed");
            CmdJson(hModE, R"({"op":"restore_camera","wait_ms":0})");
            exp2.pumpEngineTick(0.016f); // marks idle & wakes worker to disable hooks concurrently with next re-arm
            CmdJson(hModE, R"({"op":"camera_ctl","mode":"tripod","fov":93,"wait_ms":0})");
            exp2.pumpEngineTick(0.016f);
            Sleep(15);
            exp2.pumpEngineTick(0.016f);
            CHECK(Contains(CmdJson(hModE, R"({"op":"camera_status"})"), "\"armed\":true") &&
                  msE->activePrePeCallbacks >= 2 && msE->activePostPeCallbacks >= 1,
                  "Idle unregister race must NEVER leave armed:true without active CamSeq PE hooks");
        }
        msE->unregisterDelayMs         = 20;
        msE->callbackHoldMs            = 25;
        msE->selfUninstallOnSetVtMod   = modE;
        CmdJson(hModE, R"({"op":"restore_camera","wait_ms":0})");
        CmdJson(hModE, R"({"op":"camera_ctl","mode":"tripod","fov":97,"wait_ms":0})");
        exp2.pumpEngineTick(0.016f);
        for (int i = 0; i < 120 && msE->activeCallbackCount > 0; ++i) Sleep(10);
        CHECK(msE->activeCallbackCount == 0 && !msE->selfDeadlockDetected,
              "Concurrent idle-unregister + callback uninstall must complete with 0 deadlock");
        if (auto fnWaitTd = reinterpret_cast<int(__cdecl*)(uint32_t)>(GetProcAddress(hModE, "uecap_wait_deferred_teardowns_for_test"))) {
            CHECK(fnWaitTd(2000) == 1, "13D-10 deferred teardown drain timeout");
        }
        msE->unregisterDelayMs = 0;
        msE->callbackHoldMs    = 0;

        // 13D-11: SequenceFrameRange cross-layer undo handoff + session-active persistent guard + abandoned RPC timeout
        {
            exp2.resetState();
            void* modF = exp2.loadAndStartMod(mainDll.c_str());
            CHECK(modF != nullptr, "13D-11 start_mod failed");
            exp2.fireUnrealInit(modF);
            HMODULE hModF = exp2.getModHandle();
            MockEngineState* msF = exp2.getState();

            msF->hasSeqActor      = true;
            msF->seqStartFrame    = 0;
            msF->seqEndFrame      = 300;
            msF->seqCurrentFrame  = 25;
            msF->cameraCutsDisabled = false;
            msF->viewTargetKind   = 0;

            CHECK(Contains(sendRpcSyncWithTicks(exp2, hModF,
                R"({"op":"sequence_ctl","ranges":[{"start_frame":0,"duration_frames":200}]})"), "\"ok\":true"),
                "13D-11 persistent sequence_ctl 300->200 failed");
            CHECK(msF->seqStartFrame == 0 && msF->seqEndFrame == 200,
                  "13D-11 expected persistent range [0, 200)");

            CHECK(Contains(CmdJson(hModF, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13d11_seq_handoff.mp4") +
                "\",\"sequence_playback_ranges\":[{\"start_frame\":0,\"duration_frames\":100}]}"), "\"state\":\"starting\""),
                "13D-11 session start failed");
            exp2.pumpEngineTick(0.016f);
            exp2.pumpEngineTick(0.016f);
            CHECK(Contains(CmdJson(hModF, R"({"op":"status"})"), "\"state\":\"recording\"") &&
                  msF->seqStartFrame == 0 && msF->seqEndFrame == 100,
                  "13D-11 session range [0, 100) did not activate");

            std::string nonEmptyPersResp = sendRpcSyncWithTicks(exp2, hModF,
                R"({"op":"sequence_ctl","ranges":[{"start_frame":0,"duration_frames":150}]})");
            CHECK(Contains(nonEmptyPersResp, "\"ok\":false") &&
                  Contains(nonEmptyPersResp, "session_sequence_ranges_active") &&
                  msF->seqStartFrame == 0 && msF->seqEndFrame == 100,
                  "13D-11 persistent sequence_ctl must be rejected while session sequence_playback_ranges is active");

            CHECK(Contains(sendRpcSyncWithTicks(exp2, hModF, R"({"op":"sequence_ctl","ranges":[]})"), "\"ok\":true"),
                  "13D-11 clearing persistent sequence_ctl during session failed");
            CHECK(msF->seqStartFrame == 0 && msF->seqEndFrame == 100,
                  "Clearing persistent sequence_ctl mid-session must NOT clobber active [0, 100) session range");

            sendRpcSyncWithTicks(exp2, hModF, R"({"op":"stop","timeout_ms":2000})");
            exp2.pumpEngineTick(0.016f);
            CHECK(msF->seqStartFrame == 0 && msF->seqEndFrame == 300 && msF->seqCurrentFrame == 25,
                  "Stop after clearing persistent sequence_ctl mid-session must restore directly back to [0, 300) and orig cursor");

            std::string tmoResp;
            std::thread tmoCaller([&]() {
                tmoResp = CmdJson(hModF, R"({"op":"camera_ctl","mode":"tripod","fov":88,"wait_ms":40})");
            });
            tmoCaller.join();
            CHECK(Contains(tmoResp, "\"ok\":false") && Contains(tmoResp, "gamethread_command_timeout"),
                  ("13D-11 timed-out camera_ctl must return gamethread_command_timeout, got: " + tmoResp).c_str());

            exp2.pumpEngineTick(0.016f);
            exp2.pumpEngineTick(0.016f);
            Sleep(15);
            exp2.pumpEngineTick(0.016f);
            CHECK(Contains(CmdJson(hModF, R"({"op":"camera_status"})"), "\"armed\":false") &&
                  msF->viewTargetKind == 0 && !msF->spawnedCameraAlive && !msF->cameraCutsDisabled,
                  "Timed-out camera_ctl must NOT execute later when GameThread resumes!");

            exp2.uninstallMod(modF);
            CHECK(msF->activeCallbackCount == 0, "13D-11 cleanup uninstall failed");
        }
        // --- 13F: Batch-1 Live-Device Regression Tests (D-01, D-02, D-03) ---
        {
            MockHostBindings expShip;
            CHECK(expShip.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll (13F-1)");
            expShip.resetState();
            void* modShip = expShip.loadAndStartMod(mainDll.c_str());
            CHECK(modShip != nullptr, "13F-1 start_mod failed");
            expShip.fireUnrealInit(modShip);
            HMODULE hModShip = expShip.getModHandle();
            MockEngineState* msS = expShip.getState();

            // 13F-D01: Standard UE5 Shipping where fade fields lack UPROPERTY() while BlendTimeToGo/BlendParams still reflect
            msS->camFadeNativeOnly    = true;
            msS->blendPropsNativeOnly = false;
            msS->hideStopCameraFadeFn = false;
            msS->stopCameraFadeCalls  = 0;

            // D-01(a): With bEnableFading == false in UE5 Shipping, assert_not_fading MUST remain honest & fail closed (never guess false!)
            msS->bEnableFading = false;
            CHECK(Contains(CmdJson(hModShip, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d01_off.mp4") +
                "\",\"clear_camera_fade\":\"assert_not_fading\"}"), "\"state\":\"starting\""), "13F-D01a start");
            for (int i = 0; i < 6; ++i) expShip.pumpEngineTick(0.016f);
            CmdJson(hModShip, R"({"op":"wait","timeout_ms":1500})");
            std::string stD01Off = CmdJson(hModShip, R"({"op":"status"})");
            CHECK(Contains(stD01Off, "\"state\":\"failed\"") &&
                  Contains(stD01Off, "unreadable") &&
                  Contains(stD01Off, "UPROPERTY") &&
                  Contains(stD01Off, "force_clear") &&
                  msS->stopCameraFadeCalls == 0,
                  ("13F-D01a UE5 Shipping assert_not_fading with non-fading scene must fail closed honestly: " + stD01Off).c_str());

            // D-01(b): With bEnableFading == true in UE5 Shipping, assert_not_fading fails closed; force_clear clears via StopCameraFade
            msS->bEnableFading = true;
            CHECK(Contains(CmdJson(hModShip, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d01_on.mp4") +
                "\",\"clear_camera_fade\":\"assert_not_fading\"}"), "\"state\":\"starting\""), "13F-D01b assert start");
            for (int i = 0; i < 6; ++i) expShip.pumpEngineTick(0.016f);
            CmdJson(hModShip, R"({"op":"wait","timeout_ms":1500})");
            std::string stD01On = CmdJson(hModShip, R"({"op":"status"})");
            CHECK(Contains(stD01On, "\"state\":\"failed\"") && Contains(stD01On, "unreadable") && msS->stopCameraFadeCalls == 0,
                  ("13F-D01b UE5 Shipping assert_not_fading with active fade must fail closed: " + stD01On).c_str());

            CHECK(Contains(CmdJson(hModShip, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d01_force.mp4") +
                "\",\"clear_camera_fade\":\"force_clear\"}"), "\"state\":\"starting\""), "13F-D01b force_clear start");
            expShip.pumpEngineTick(0.016f);
            expShip.pumpEngineTick(0.016f);
            CHECK(msS->stopCameraFadeCalls >= 1 && !msS->bEnableFading &&
                  Contains(CmdJson(hModShip, R"({"op":"status"})"), "\"state\":\"recording\""),
                  "13F-D01b force_clear must succeed in UE5 Shipping via StopCameraFade");
            sendRpcSyncWithTicks(expShip, hModShip, R"({"op":"stop","timeout_ms":2000})");
            expShip.pumpEngineTick(0.016f);

            // D-01(c): Without StopCameraFade either, error stays fail-closed without claiming StopCameraFade is available
            msS->hideStopCameraFadeFn = true;
            CHECK(Contains(CmdJson(hModShip, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d01_nostop.mp4") +
                "\",\"clear_camera_fade\":\"assert_not_fading\"}"), "\"state\":\"starting\""), "13F-D01c start");
            for (int i = 0; i < 6; ++i) expShip.pumpEngineTick(0.016f);
            CmdJson(hModShip, R"({"op":"wait","timeout_ms":1500})");
            std::string stD01NoStop = CmdJson(hModShip, R"({"op":"status"})");
            CHECK(Contains(stD01NoStop, "\"state\":\"failed\"") && Contains(stD01NoStop, "unreadable") &&
                  !Contains(stD01NoStop, "StopCameraFade is available"),
                  ("13F-D01c unexpected StopCameraFade hint when missing: " + stD01NoStop).c_str());
            msS->hideStopCameraFadeFn = false;

            // D-01(d): Partial reflection (bEnableFading stripped, FadeAmount / FadeTimeRemaining readable)
            msS->camFadeNativeOnly              = false;
            msS->hideEnableFadingKeepFadeAmount = true;
            msS->bEnableFading                  = false;
            msS->fadeAmount                     = 0.75;
            msS->fadeTimeRemaining              = 1.2;
            CHECK(Contains(CmdJson(hModShip, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d01_partial.mp4") +
                "\",\"clear_camera_fade\":\"assert_not_fading\"}"), "\"state\":\"starting\""), "13F-D01d start");
            for (int i = 0; i < 6; ++i) expShip.pumpEngineTick(0.016f);
            CmdJson(hModShip, R"({"op":"wait","timeout_ms":1500})");
            CHECK(Contains(CmdJson(hModShip, R"({"op":"status"})"), "Active camera fade"),
                  "13F-D01d must detect active FadeAmount even when bEnableFading is absent");
            msS->fadeAmount                     = 0.0;
            msS->fadeTimeRemaining              = 0.0;
            msS->hideEnableFadingKeepFadeAmount = false;
            msS->camFadeNativeOnly              = false;

            // 13F-D02(a): Session follow camera armed during active A->B blend, then live combat camera overrides on restore (`L2-B`)
            msS->viewTargetKind = 0; msS->pendingViewTargetKind = 2; msS->blendTimeToGo = 0.4;
            msS->blendTotalTime = 1.0; msS->blendFunc = 4; msS->blendExp = 2.5; msS->lockOutgoing = true;
            msS->combatOverrideOnSetVtRestore = false;
            CHECK(Contains(CmdJson(hModShip, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d02_follow.mp4") +
                "\",\"camera_ctl\":{\"mode\":\"follow\",\"socket\":\"head\",\"trigger\":\"immediate\"}}"), "\"state\":\"starting\""),
                "13F-D02a start");
            expShip.pumpEngineTick(0.016f);
            expShip.pumpEngineTick(0.016f);
            CHECK(Contains(CmdJson(hModShip, R"({"op":"status"})"), "\"state\":\"recording\"") &&
                  Contains(CmdJson(hModShip, R"({"op":"camera_status"})"), "\"session_camera_active\":true") &&
                  msS->spawnedCameraAlive && msS->viewTargetKind == 1,
                  "13F-D02a must enter recording with session follow camera active");

            msS->combatOverrideOnSetVtRestore = true;
            const std::string d02StopResp = sendRpcSyncWithTicks(expShip, hModShip, R"({"op":"stop","timeout_ms":2000})");
            expShip.pumpEngineTick(0.016f);
            const std::string d02Status   = CmdJson(hModShip, R"({"op":"status"})");
            const std::string d02CamSt    = CmdJson(hModShip, R"({"op":"camera_status"})");
            CHECK(Contains(d02StopResp, "\"host_restored\":true") &&
                  Contains(d02Status, "\"host_restored\":true") &&
                  !Contains(d02Status, "camseq_restore_failed") &&
                  Contains(d02CamSt, "\"undo_stack_depth\":0") &&
                  Contains(d02CamSt, "\"deferred_undo_depth\":0") &&
                  Contains(d02CamSt, "\"session_camera_active\":false") &&
                  !msS->spawnedCameraAlive && msS->viewTargetKind == 2 && msS->pendingViewTargetKind == 3 &&
                  std::fabs(msS->blendTimeToGo - 0.22) < 1e-3,
                  ("13F-D02a combat override during PlayerViewTarget restore must succeed with undo_stack_depth=0: " + d02StopResp + " / " + d02CamSt).c_str());

            // 13F-D02(a-2): Main SetViewTargetWithBlend returns true yet leaves BOTH PCM.ViewTarget & PendingViewTarget stranded on spawned cam;
            // fallback cleanup in UndoKind::PlayerViewTarget must clear both slots & BlendTimeToGo back to original target.
            msS->combatOverrideOnSetVtRestore = false;
            msS->noopSetVtOnRestore           = false;
            msS->viewTargetKind = 0; msS->pendingViewTargetKind = 0; msS->blendTimeToGo = 0.0; msS->blendTotalTime = 0.0;
            CHECK(Contains(CmdJson(hModShip, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d02_stranded.mp4") +
                "\",\"camera_ctl\":{\"mode\":\"tripod\",\"fov\":89}}"), "\"state\":\"starting\""), "13F-D02a-2 start");
            expShip.pumpEngineTick(0.016f);
            expShip.pumpEngineTick(0.016f);
            CHECK(Contains(CmdJson(hModShip, R"({"op":"status"})"), "\"state\":\"recording\"") &&
                  msS->spawnedCameraAlive && msS->viewTargetKind == 1,
                  "13F-D02a-2 must enter recording with spawned cam active");
            msS->noopSetVtOnRestore = true;
            const std::string d02StrandedStop = sendRpcSyncWithTicks(expShip, hModShip, R"({"op":"stop","timeout_ms":2000})");
            expShip.pumpEngineTick(0.016f);
            const std::string d02StrandedCamSt = CmdJson(hModShip, R"({"op":"camera_status"})");
            CHECK(Contains(d02StrandedStop, "\"host_restored\":true") &&
                  Contains(d02StrandedCamSt, "\"undo_stack_depth\":0") &&
                  Contains(d02StrandedCamSt, "\"session_camera_active\":false") &&
                  !msS->spawnedCameraAlive && msS->viewTargetKind == 0 && msS->pendingViewTargetKind == 0 &&
                  std::fabs(msS->blendTimeToGo) < 1e-6,
                  ("13F-D02a-2 stranded PCM ViewTarget/PendingViewTarget fallback cleanup failed: " + d02StrandedStop + " / " + d02StrandedCamSt).c_str());
            msS->noopSetVtOnRestore = false;

            // 13F-D02(b): Cross-module LIFO with BOTH Persistent tripod + active Session follow camera + cuts + fixed_fps concurrently armed,
            // directly calling in-recording `restore_all` under combat override (`L2-C`) -> must unwind all layers with undo_stack_depth=0.
            msS->combatOverrideOnSetVtRestore = false;
            msS->hasSeqActor = true; msS->cameraCutsDisabled = false;
            msS->viewTargetKind = 0; msS->pendingViewTargetKind = 0; msS->blendTimeToGo = 0.0; msS->blendTotalTime = 0.0;
            msS->bUseFixedFrameRate = false; msS->fixedFrameRate = 30.0f; msS->currentWorldDt = 1.0 / 60.0;
            CHECK(Contains(sendRpcSyncWithTicks(expShip, hModShip, R"({"op":"camera_ctl","mode":"tripod","fov":90})"),
                  "\"persistent_camera_active\":true"), "13F-D02b persistent tripod arm failed");
            CHECK(Contains(CmdJson(hModShip, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d02_lifo.mp4") +
                "\",\"disable_camera_cuts\":true,\"camera_ctl\":{\"mode\":\"follow\",\"socket\":\"head\",\"trigger\":\"immediate\"},\"engine_capture_options\":{\"fixed_fps\":60}}"),
                "\"state\":\"starting\""), "13F-D02b session start failed");
            expShip.pumpEngineTick(0.016f);
            expShip.pumpEngineTick(0.016f);
            const std::string d02PreRestoreCam = CmdJson(hModShip, R"({"op":"camera_status"})");
            CHECK(msS->bUseFixedFrameRate && msS->cameraCutsDisabled &&
                  Contains(CmdJson(hModShip, R"({"op":"status"})"), "\"state\":\"recording\"") &&
                  Contains(d02PreRestoreCam, "\"session_camera_active\":true") &&
                  Contains(d02PreRestoreCam, "\"persistent_camera_active\":true"),
                  ("13F-D02b must reach recording with concurrent persistent + session cameras & cuts active: " + d02PreRestoreCam).c_str());

            msS->combatOverrideOnSetVtRestore = true;
            const std::string d02RestoreAll = sendRpcSyncWithTicks(expShip, hModShip, R"({"op":"restore_all"})");
            const std::string d02CamAfterAll = CmdJson(hModShip, R"({"op":"camera_status"})");
            CHECK(Contains(d02RestoreAll, "\"ok\":true") &&
                  Contains(d02CamAfterAll, "\"undo_stack_depth\":0") &&
                  Contains(d02CamAfterAll, "\"deferred_undo_depth\":0") &&
                  Contains(d02CamAfterAll, "\"armed\":false") &&
                  Contains(d02CamAfterAll, "\"session_camera_active\":false") &&
                  Contains(d02CamAfterAll, "\"persistent_camera_active\":false") &&
                  !msS->spawnedCameraAlive && !msS->cameraCutsDisabled &&
                  !msS->bUseFixedFrameRate && std::fabs(msS->fixedFrameRate - 30.0f) < 0.01f &&
                  msS->viewTargetKind == 2 && msS->pendingViewTargetKind == 3 &&
                  std::fabs(msS->blendTimeToGo - 0.22) < 1e-3,
                  ("13F-D02b concurrent in-recording restore_all under combat override must succeed with undo_stack_depth=0: " + d02RestoreAll + " / " + d02CamAfterAll).c_str());
            const std::string d02StopAfterAll = sendRpcSyncWithTicks(expShip, hModShip, R"({"op":"stop","timeout_ms":2000})");
            CHECK(Contains(d02StopAfterAll, "\"host_restored\":true"),
                  ("13F-D02b post-restore_all stop failed: " + d02StopAfterAll).c_str());
            msS->combatOverrideOnSetVtRestore = false;

            expShip.uninstallMod(modShip);
            CHECK(msS->activeCallbackCount == 0, "13F-1 cleanup uninstall failed");
        }

        // 13F-D03(a): UE5 `ObjectPtrProperty` on `CreateLevelSequencePlayer` return/asset params (`GetSequence()` absent!)
        {
            MockHostBindings expD03a;
            CHECK(expD03a.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll (13F-D03a)");
            expD03a.resetState();
            MockEngineState* ms3a = expD03a.getState();
            ms3a->useObjectPtrEncoding     = true;
            ms3a->ue5DoubleLayout          = true;
            ms3a->hasSeqActor              = false;
            ms3a->seqSkipCreateHook        = false;
            ms3a->seqPlayerOnlyGetSequence = false;
            ms3a->seqStartFrame            = 0;
            ms3a->seqEndFrame              = 300;
            ms3a->seqCurrentFrame          = 25;
            void* mod3a = expD03a.loadAndStartMod(mainDll.c_str());
            CHECK(mod3a != nullptr, "13F-D03a start_mod failed");
            expD03a.fireUnrealInit(mod3a);
            HMODULE hMod3a = expD03a.getModHandle();

            CHECK(Contains(CmdJson(hMod3a, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d03a.mp4") +
                "\",\"sequence_playback_ranges\":[{\"filter\":\"CS_BossIntro\",\"start_frame\":30,\"duration_frames\":90,\"on_new_play\":true}]}"),
                "\"state\":\"starting\""), "13F-D03a start");
            expD03a.pumpEngineTick(0.016f);
            expD03a.pumpEngineTick(0.016f);
            CHECK(Contains(CmdJson(hMod3a, R"({"op":"status"})"), "\"state\":\"recording\""), "13F-D03a must enter recording");

            expD03a.simSeqCreateAndPlay(true);
            std::string d03aCam = CmdJson(hMod3a, R"({"op":"camera_status"})");
            CHECK(ms3a->seqStartFrame == 30 && ms3a->seqEndFrame == 120 &&
                  Contains(d03aCam, "\"verified\":true") && Contains(d03aCam, "CS_BossIntro"),
                  ("13F-D03a ObjectPtrProperty CreateLevelSequencePlayer must match filter & clamp [30,120), got: " + d03aCam).c_str());

            sendRpcSyncWithTicks(expD03a, hMod3a, R"({"op":"stop","timeout_ms":2000})");
            expD03a.pumpEngineTick(0.016f);
            CHECK(ms3a->seqStartFrame == 0 && ms3a->seqEndFrame == 300 && ms3a->seqCurrentFrame == 25,
                  "13F-D03a stop must restore original [0,300) and cursor 25");

            expD03a.uninstallMod(mod3a);
            CHECK(ms3a->activeCallbackCount == 0, "13F-D03a cleanup uninstall failed");
        }

        // 13F-D03(b): Pre-existing/C++-initialized player without CreateLevelSequencePlayer & without Sequence/LevelSequenceAsset props;
        //             asset name ONLY available via `UFUNCTION GetSequence()` returning encoded `ObjectPtrProperty`!
        {
            MockHostBindings expD03b;
            CHECK(expD03b.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll (13F-D03b)");
            expD03b.resetState();
            MockEngineState* ms3b = expD03b.getState();
            ms3b->useObjectPtrEncoding     = true;
            ms3b->ue5DoubleLayout          = true;
            ms3b->hasSeqActor              = false;
            ms3b->seqSkipCreateHook        = true;
            ms3b->seqPlayerOnlyGetSequence = true;
            ms3b->seqStartFrame            = 0;
            ms3b->seqEndFrame              = 300;
            ms3b->seqCurrentFrame          = 25;
            void* mod3b = expD03b.loadAndStartMod(mainDll.c_str());
            CHECK(mod3b != nullptr, "13F-D03b start_mod failed");
            expD03b.fireUnrealInit(mod3b);
            HMODULE hMod3b = expD03b.getModHandle();

            CHECK(Contains(CmdJson(hMod3b, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d03b.mp4") +
                "\",\"sequence_playback_ranges\":[{\"filter\":\"CS_BossIntro\",\"start_frame\":40,\"duration_frames\":80,\"on_new_play\":true}]}"),
                "\"state\":\"starting\""), "13F-D03b start");
            expD03b.pumpEngineTick(0.016f);
            expD03b.pumpEngineTick(0.016f);
            CHECK(Contains(CmdJson(hMod3b, R"({"op":"status"})"), "\"state\":\"recording\""), "13F-D03b must enter recording");

            expD03b.simSeqCreateAndPlay(true); // Play ONLY (seqSkipCreateHook = true!)
            std::string d03bCam = CmdJson(hMod3b, R"({"op":"camera_status"})");
            CHECK(ms3b->seqStartFrame == 40 && ms3b->seqEndFrame == 120 &&
                  Contains(d03bCam, "\"verified\":true") && Contains(d03bCam, "CS_BossIntro"),
                  ("13F-D03b UFUNCTION GetSequence() ObjectPtrProperty fallback must match filter & clamp [40,120), got: " + d03bCam).c_str());

            sendRpcSyncWithTicks(expD03b, hMod3b, R"({"op":"stop","timeout_ms":2000})");
            expD03b.pumpEngineTick(0.016f);
            CHECK(ms3b->seqStartFrame == 0 && ms3b->seqEndFrame == 300 && ms3b->seqCurrentFrame == 25,
                  "13F-D03b stop must restore original [0,300) and cursor 25");

            expD03b.uninstallMod(mod3b);
            CHECK(ms3b->activeCallbackCount == 0, "13F-D03b cleanup uninstall failed");
        }

        // 13F-D08: UE 5.5 + UE4SS #201ceabf (`FObjectPropertyBase::SetObjectPropertyValue` throws std::runtime_error):
        //   (a) Raw pointer layout self-verification succeeds for object inputs + nullptr slots while zero exceptions escape hooks.
        //   (b) Throw+Throw, mismatched encoded TObjectPtr, and FBool/FString throws fail closed without corrupting slots or killing GT ticks.
        {
            auto pumpUntilSettled = [](MockHostBindings& host, HMODULE hMod) -> std::string {
                std::string st;
                for (int i = 0; i < 60; ++i) {
                    host.pumpEngineTick(0.016f);
                    st = CmdJson(hMod, R"({"op":"status"})");
                    if (Contains(st, "\"state\":\"recording\"") || Contains(st, "\"state\":\"failed\"")) {
                        return st;
                    }
                    Sleep(10);
                }
                return st;
            };

            // (a) Reproduction: SetObjectPropertyValue throws std::runtime_error; GetObjectPropertyValue works on raw layout.
            MockHostBindings expD08a;
            CHECK(expD08a.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll (13F-D08a)");
            expD08a.resetState();
            MockEngineState* ms8a = expD08a.getState();
            ms8a->useObjectPtrEncoding = false;
            ms8a->ue5DoubleLayout      = true;
            ms8a->currentWorldDt       = 1.0 / 60.0;
            ms8a->throwOnSetObjPropVal = true;
            void* mod8a = expD08a.loadAndStartMod(mainDll.c_str());
            CHECK(mod8a != nullptr, "13F-D08a start_mod failed");
            expD08a.fireUnrealInit(mod8a);
            HMODULE hMod8a = expD08a.getModHandle();

            CHECK(Contains(CmdJson(hMod8a, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d08a.mp4") +
                "\",\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60}}"), "\"state\":\"starting\""), "13F-D08a start");
            std::string st8a = pumpUntilSettled(expD08a, hMod8a);
            const uint64_t ticks8aMid = ExtractU64Field(st8a, "game_ticks");
            CHECK(Contains(st8a, "\"state\":\"recording\"") &&
                  ticks8aMid >= 2 &&
                  ms8a->setObjPropValThrows > 0 &&
                  ms8a->escapedHookExceptions == 0,
                  ("13F-D08a must reach recording with zero escaped hook exceptions under throwing SetObjectPropertyValue: " + st8a).c_str());

            std::string camResp8a = sendRpcSyncWithTicks(expD08a, hMod8a,
                R"({"op":"camera_ctl","mode":"tripod","fov":75,"wait_ms":2000})");
            CHECK(Contains(camResp8a, "\"ok\":true") && Contains(camResp8a, "\"armed\":true") &&
                  ms8a->spawnedCameraAlive && ms8a->viewTargetKind == 1 && ms8a->pendingViewTargetKind == 0 &&
                  ms8a->setViewTargetCalls >= 1 && ms8a->escapedHookExceptions == 0,
                  ("13F-D08a camera_ctl tripod + PendingViewTarget nullptr clear fallback must succeed: " + camResp8a).c_str());

            expD08a.pumpEngineTick(0.016f);
            expD08a.pumpEngineTick(0.016f);
            const uint64_t ticks8aAfter = ExtractU64Field(CmdJson(hMod8a, R"({"op":"status"})"), "game_ticks");
            CHECK(ticks8aAfter > ticks8aMid && ms8a->escapedHookExceptions == 0,
                  "13F-D08a EngineTickPre must remain registered & advance game_ticks");

            std::string restoreResp8a = sendRpcSyncWithTicks(expD08a, hMod8a, R"({"op":"restore_camera","wait_ms":2000})");
            CHECK(Contains(restoreResp8a, "\"ok\":true") && Contains(restoreResp8a, "\"armed\":false"),
                  ("13F-D08a restore_camera must unwind under throwing SetObjectPropertyValue: " + restoreResp8a).c_str());
            sendRpcSyncWithTicks(expD08a, hMod8a, R"({"op":"stop","timeout_ms":2000})");
            expD08a.pumpEngineTick(0.016f);
            std::string camAfterStop8a = CmdJson(hMod8a, R"({"op":"camera_status"})");
            CHECK(Contains(camAfterStop8a, "\"armed\":false") && Contains(camAfterStop8a, "\"undo_stack_depth\":0") &&
                  ms8a->viewTargetKind == 0 && !ms8a->spawnedCameraAlive && ms8a->escapedHookExceptions == 0,
                  ("13F-D08a restore_camera + stop must cleanly unwind and restore camera: " + camAfterStop8a).c_str());

            expD08a.uninstallMod(mod8a);
            CHECK(ms8a->activeCallbackCount == 0 && ms8a->escapedHookExceptions == 0, "13F-D08a cleanup uninstall failed");

            // (b1) Fault: BOTH SetObjectPropertyValue and GetObjectPropertyValue throw -> fail closed, zero corruption/escape.
            MockHostBindings expD08b1;
            CHECK(expD08b1.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll (13F-D08b1)");
            expD08b1.resetState();
            MockEngineState* ms8b1 = expD08b1.getState();
            void* mod8b1 = expD08b1.loadAndStartMod(mainDll.c_str());
            CHECK(mod8b1 != nullptr, "13F-D08b1 start_mod failed");
            expD08b1.fireUnrealInit(mod8b1);
            HMODULE hMod8b1 = expD08b1.getModHandle();

            CHECK(Contains(CmdJson(hMod8b1, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d08b1.mp4") +
                "\"}"), "\"state\":\"starting\""), "13F-D08b1 start");
            CHECK(Contains(pumpUntilSettled(expD08b1, hMod8b1), "\"state\":\"recording\""), "13F-D08b1 must enter recording");
            const uint64_t ticks8b1Before = ExtractU64Field(CmdJson(hMod8b1, R"({"op":"status"})"), "game_ticks");

            ms8b1->throwOnSetObjPropVal = true;
            ms8b1->throwOnGetObjPropVal = true;
            std::string camFailB1 = sendRpcSyncWithTicks(expD08b1, hMod8b1,
                R"({"op":"camera_ctl","mode":"tripod","fov":82,"wait_ms":1500})");
            CHECK(Contains(camFailB1, "\"ok\":false") &&
                  ms8b1->setObjPropValThrows > 0 && ms8b1->getObjPropValThrows > 0 &&
                  ms8b1->beginSpawnActorCalls == 0 && ms8b1->finishSpawningActorCalls == 0 &&
                  ms8b1->spawnedCameraCount == 0 && !ms8b1->spawnedCameraAlive && ms8b1->setViewTargetCalls == 0 &&
                  ms8b1->escapedHookExceptions == 0,
                  ("13F-D08b1 Throw+Throw must abort before ProcessEvent with zero spawned actors or escaped exceptions: " + camFailB1).c_str());

            ms8b1->throwOnSetObjPropVal = false;
            ms8b1->throwOnGetObjPropVal = false;
            expD08b1.pumpEngineTick(0.016f);
            CHECK(ExtractU64Field(CmdJson(hMod8b1, R"({"op":"status"})"), "game_ticks") > ticks8b1Before &&
                  ms8b1->escapedHookExceptions == 0,
                  "13F-D08b1 ticks must continue advancing cleanly");
            sendRpcSyncWithTicks(expD08b1, hMod8b1, R"({"op":"stop","timeout_ms":2000})");
            expD08b1.uninstallMod(mod8b1);
            CHECK(ms8b1->activeCallbackCount == 0 && ms8b1->escapedHookExceptions == 0, "13F-D08b1 cleanup uninstall failed");

            // (b2) Fault: Non-raw encoded TObjectPtr (`useObjectPtrEncoding=true`) + throwing SetObjectPropertyValue ->
            //      stack round-trip mismatch MUST fail closed with zero memory corruption.
            MockHostBindings expD08b2;
            CHECK(expD08b2.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll (13F-D08b2)");
            expD08b2.resetState();
            MockEngineState* ms8b2 = expD08b2.getState();
            ms8b2->useObjectPtrEncoding = true;
            ms8b2->ue5DoubleLayout      = true;
            void* mod8b2 = expD08b2.loadAndStartMod(mainDll.c_str());
            CHECK(mod8b2 != nullptr, "13F-D08b2 start_mod failed");
            expD08b2.fireUnrealInit(mod8b2);
            HMODULE hMod8b2 = expD08b2.getModHandle();

            CHECK(Contains(CmdJson(hMod8b2, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d08b2.mp4") +
                "\"}"), "\"state\":\"starting\""), "13F-D08b2 start");
            CHECK(Contains(pumpUntilSettled(expD08b2, hMod8b2), "\"state\":\"recording\""), "13F-D08b2 must enter recording");
            const uint64_t ticks8b2Before = ExtractU64Field(CmdJson(hMod8b2, R"({"op":"status"})"), "game_ticks");

            ms8b2->throwOnSetObjPropVal = true;
            std::string camFailB2 = sendRpcSyncWithTicks(expD08b2, hMod8b2,
                R"({"op":"camera_ctl","mode":"tripod","fov":82,"wait_ms":1500})");
            CHECK(Contains(camFailB2, "\"ok\":false") &&
                  ms8b2->setObjPropValThrows > 0 &&
                  ms8b2->beginSpawnActorCalls == 0 && ms8b2->finishSpawningActorCalls == 0 &&
                  ms8b2->spawnedCameraCount == 0 && !ms8b2->spawnedCameraAlive && ms8b2->setViewTargetCalls == 0 &&
                  ms8b2->escapedHookExceptions == 0 &&
                  ExtractU64Field(CmdJson(hMod8b2, R"({"op":"status"})"), "game_ticks") > ticks8b2Before,
                  ("13F-D08b2 encoded TObjectPtr mismatch must abort before ProcessEvent with zero writes/escapes: " + camFailB2).c_str());

            // Arm tripod while normal SetObjectPropertyValue is enabled, then fail NewViewTarget write during restore_camera:
            // SetViewTargetWithBlend ProcessEvent MUST NOT dispatch (`setViewTargetCalls` unchanged), restore_camera MUST fail,
            // UndoEntry MUST remain preserved (`undo_stack_depth > 0`), and same-process retry after recovery MUST succeed!
            ms8b2->throwOnSetObjPropVal = false;
            std::string camArmB2 = sendRpcSyncWithTicks(expD08b2, hMod8b2,
                R"({"op":"camera_ctl","mode":"tripod","fov":78,"wait_ms":2000})");
            CHECK(Contains(camArmB2, "\"ok\":true") && Contains(camArmB2, "\"armed\":true") &&
                  Contains(camArmB2, "\"undo_stack_depth\":2") && ms8b2->viewTargetKind == 1,
                  ("13F-D08b2 arm tripod before restore-abort test failed: " + camArmB2).c_str());
            const int svCallsAfterArmB2 = ms8b2->setViewTargetCalls;

            ms8b2->throwOnSetObjPropVal = true;
            std::string restFailB2 = sendRpcSyncWithTicks(expD08b2, hMod8b2,
                R"({"op":"restore_camera","wait_ms":1500})");
            std::string camStAfterFailB2 = CmdJson(hMod8b2, R"({"op":"camera_status"})");
            CHECK(Contains(restFailB2, "\"ok\":false") &&
                  ms8b2->setViewTargetCalls == svCallsAfterArmB2 &&
                  ExtractU64Field(camStAfterFailB2, "undo_stack_depth") > 0 &&
                  ms8b2->escapedHookExceptions == 0,
                  ("13F-D08b2 restore_camera must abort SetViewTargetWithBlend dispatch & preserve UndoEntry on NewViewTarget write failure: " + restFailB2 + " / " + camStAfterFailB2).c_str());

            ms8b2->throwOnSetObjPropVal = false;
            std::string restRetryB2 = sendRpcSyncWithTicks(expD08b2, hMod8b2,
                R"({"op":"restore_camera","wait_ms":2000})");
            std::string camStAfterRetryB2 = CmdJson(hMod8b2, R"({"op":"camera_status"})");
            CHECK(Contains(restRetryB2, "\"ok\":true") && Contains(restRetryB2, "\"armed\":false") &&
                  ms8b2->setViewTargetCalls == svCallsAfterArmB2 + 1 &&
                  ms8b2->viewTargetKind == 0 &&
                  Contains(camStAfterRetryB2, "\"undo_stack_depth\":0") &&
                  ms8b2->escapedHookExceptions == 0,
                  ("13F-D08b2 same-process retry restore_camera must hand back ViewTarget and drain undo stack: " + restRetryB2 + " / " + camStAfterRetryB2).c_str());

            sendRpcSyncWithTicks(expD08b2, hMod8b2, R"({"op":"stop","timeout_ms":2000})");
            expD08b2.uninstallMod(mod8b2);
            CHECK(ms8b2->activeCallbackCount == 0 && ms8b2->escapedHookExceptions == 0, "13F-D08b2 cleanup uninstall failed");

            // (b3) Hook Exception Firewall & Tick Continuity on Tick #1 FBoolProperty & FString constructor throws
            MockHostBindings expD08c;
            CHECK(expD08c.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll (13F-D08c)");
            expD08c.resetState();
            MockEngineState* ms8c = expD08c.getState();
            ms8c->currentWorldDt = 1.0 / 60.0;
            ms8c->hasSeqActor    = true;
            ms8c->cameraCutsDisabled = false;
            void* mod8c = expD08c.loadAndStartMod(mainDll.c_str());
            CHECK(mod8c != nullptr, "13F-D08c start_mod failed");
            expD08c.fireUnrealInit(mod8c);
            HMODULE hMod8c = expD08c.getModHandle();

            ms8c->throwOnBoolPropContainer = true;
            CHECK(Contains(CmdJson(hMod8c, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d08c_bool.mp4") +
                "\",\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60}}"), "\"state\":\"starting\""), "13F-D08c bool start");
            for (int i = 0; i < 60 && ms8c->boolPropContainerThrows == 0; ++i) {
                expD08c.pumpEngineTick(0.016f);
                expD08c.pumpViewportTick(0.016f);
                expD08c.pumpProcessEvent();
                Sleep(10);
            }
            CHECK(ms8c->boolPropContainerThrows > 0 && ms8c->escapedHookExceptions == 0,
                  "13F-D08c Tick #1 FBoolProperty throw must NOT escape into UE4SS hook dispatchers");
            ms8c->throwOnBoolPropContainer = false;
            sendRpcSyncWithTicks(expD08c, hMod8c, R"({"op":"stop","timeout_ms":2000})");
            expD08c.pumpEngineTick(0.016f);
            CmdJson(hMod8c, R"({"op":"wait","timeout_ms":1500})");

            ms8c->throwOnFStringCtor = true;
            CHECK(Contains(CmdJson(hMod8c, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d08c_str.mp4") +
                "\",\"fixed_fps\":60,\"cvars\":{\"t.MaxFPS\":60}}"), "\"state\":\"starting\""), "13F-D08c str start");
            for (int i = 0; i < 60 && ms8c->fstringCtorThrows == 0; ++i) {
                expD08c.pumpEngineTick(0.016f);
                expD08c.pumpViewportTick(0.016f);
                expD08c.pumpProcessEvent();
                Sleep(10);
            }
            CHECK(ms8c->fstringCtorThrows > 0 && ms8c->escapedHookExceptions == 0,
                  "13F-D08c Tick #1 FString ctor throw must NOT escape into UE4SS hook dispatchers");
            ms8c->throwOnFStringCtor = false;

            const uint64_t ticks8cRecovery = ExtractU64Field(CmdJson(hMod8c, R"({"op":"status"})"), "game_ticks");
            expD08c.pumpEngineTick(0.016f);
            expD08c.pumpEngineTick(0.016f);
            CHECK(ExtractU64Field(CmdJson(hMod8c, R"({"op":"status"})"), "game_ticks") > ticks8cRecovery &&
                  ms8c->escapedHookExceptions == 0,
                  "13F-D08c EngineTickPre must remain active after Tick #1 reflection throws");

            sendRpcSyncWithTicks(expD08c, hMod8c, R"({"op":"stop","timeout_ms":2000})");
            expD08c.pumpEngineTick(0.016f);
            CmdJson(hMod8c, R"({"op":"wait","timeout_ms":1500})");

            // Also verify SequenceCameraCuts restore aborts before CallProcessEvent and preserves UndoEntry when BoolProperty write throws
            CHECK(Contains(CmdJson(hMod8c, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case13f_d08c_cuts.mp4") +
                "\"}"), "\"state\":\"starting\""), "13F-D08c cuts start");
            CHECK(Contains(pumpUntilSettled(expD08c, hMod8c), "\"state\":\"recording\""),
                  "13F-D08c cuts session must enter recording");
            std::string cutsArmResp = sendRpcSyncWithTicks(expD08c, hMod8c,
                R"({"op":"camera_ctl","mode":"tripod","fov":75,"anti_cut":true,"wait_ms":2000})");
            CHECK(Contains(cutsArmResp, "\"ok\":true") && Contains(cutsArmResp, "\"anti_cut_active\":true") &&
                  ms8c->cameraCutsDisabled && ms8c->setDisableCameraCutsCalls > 0,
                  ("13F-D08c tripod arm with anti_cut must disable camera cuts: " + cutsArmResp).c_str());
            const int cutsCallsBefore8c = ms8c->setDisableCameraCutsCalls;

            ms8c->throwOnBoolPropContainer = true;
            std::string cutsRestoreFail = sendRpcSyncWithTicks(expD08c, hMod8c, R"({"op":"restore_all"})");
            std::string cutsCamMid = CmdJson(hMod8c, R"({"op":"camera_status"})");
            CHECK(Contains(cutsRestoreFail, "\"ok\":false") &&
                  ms8c->setDisableCameraCutsCalls == cutsCallsBefore8c &&
                  ms8c->cameraCutsDisabled &&
                  ExtractU64Field(cutsCamMid, "undo_stack_depth") > 0 &&
                  ms8c->escapedHookExceptions == 0,
                  ("13F-D08c SequenceCameraCuts restore must abort before ProcessEvent & preserve UndoEntry on BoolProperty failure: " + cutsRestoreFail + " / " + cutsCamMid).c_str());

            ms8c->throwOnBoolPropContainer = false;
            std::string cutsRestoreOk = sendRpcSyncWithTicks(expD08c, hMod8c, R"({"op":"restore_all"})");
            std::string cutsCamEnd = CmdJson(hMod8c, R"({"op":"camera_status"})");
            CHECK(Contains(cutsRestoreOk, "\"ok\":true") &&
                  ms8c->setDisableCameraCutsCalls == cutsCallsBefore8c + 1 &&
                  !ms8c->cameraCutsDisabled &&
                  Contains(cutsCamEnd, "\"undo_stack_depth\":0") &&
                  ms8c->escapedHookExceptions == 0,
                  ("13F-D08c SequenceCameraCuts retry restore_all must succeed: " + cutsRestoreOk + " / " + cutsCamEnd).c_str());

            sendRpcSyncWithTicks(expD08c, hMod8c, R"({"op":"stop","timeout_ms":2000})");
            expD08c.uninstallMod(mod8c);
            CHECK(ms8c->activeCallbackCount == 0 && ms8c->escapedHookExceptions == 0, "13F-D08c cleanup uninstall failed");
        }
    }

    // --- 13E: Direct CameraSequencerController strict LIFO ordering, on_capture_start trigger & GC map-travel safety ---
    {
        DirectLifoCamSeqRefl refl;
        struct DummyHookHost final : public ICamSeqHookHost {
            bool EnsureCamSeqHooksRegistered() override { return true; }
            void NotifyCamSeqHooksIdleChanged() override {}
            uint64_t GetCurrentWorldGeneration() const override { return 1; }
        } host;

        CameraSequencerController ctl;
        ctl.Attach(&refl, &host);

        ctl.ArmPendingSession(77,
            R"({"mode":"tripod","trigger":"on_capture_start","fov":88})",
            R"([{"start_frame":40,"duration_frames":90}])");
        std::string err;
        CHECK(ctl.ApplyPendingSessionOnGameThread(77, 1, err), err.c_str());
        std::string stBefore = ctl.HandleRpcCommand("camera_status", "{}");
        CHECK(Contains(stBefore, "\"armed\":true") && Contains(stBefore, "\"timeline_triggered\":false") &&
              refl.seqPlayer.sf == 40 && refl.seqPlayer.df == 90 && refl.seqPlayer.cutsDis && refl.curVtPtr == &refl.spawnedCam,
              "Pending session apply state mismatch");

        ctl.NotifyCaptureStartedOnGameThread(77);
        std::string stStarted = ctl.HandleRpcCommand("camera_status", "{}");
        CHECK(Contains(stStarted, "\"timeline_triggered\":true"), "on_capture_start must fire on NotifyCaptureStartedOnGameThread");

        // Verify strict LIFO unwind sequence: SequenceFrameRange -> SequenceCameraCuts -> PlayerViewTarget -> SpawnedCameraActor!
        refl.recordingRestore = true;
        CHECK(ctl.RequestRestoreScopeOnGameThread(CameraSequencerController::UndoScope::Session, 77), "RestoreScope failed");
        const std::vector<std::string> expectedOrder = {
            "RestoreFrameRange", "RestoreCameraCuts", "RestoreViewTarget", "DestroyActor"
        };
        CHECK(refl.restoreLog == expectedOrder, "Strict LIFO restore sequence violated!");
        CHECK(refl.seqPlayer.sf == 0 && refl.seqPlayer.df == 200 && !refl.seqPlayer.cutsDis && refl.curVtPtr == &refl.pawn,
              "Restored values mismatch after LIFO unwind");

        // Verify missing socket fails cleanly & map-travel GC-destroyed spawned cam unwinds safely without crash
        refl.recordingRestore = false;
        ctl.ArmPendingSession(88, R"({"mode":"follow","socket":"missing_socket"})", "");
        CHECK(!ctl.ApplyPendingSessionOnGameThread(88, 1, err) && !err.empty(), "Missing socket must fail cleanly");

        // Fail closed when InspectStructLayout fails -> must reject rather than using unverified struct offsets
        refl.recordingRestore = false;
        refl.failStructLayout = true;
        ctl.ArmPendingSession(85, R"({"mode":"tripod"})", "");
        CHECK(!ctl.ApplyPendingSessionOnGameThread(85, 2, err) && Contains(err, "layout"),
              "Missing UScriptStruct layout must fail closed instead of falling back");
        refl.failStructLayout = false;

        // World travel cleanup while camera lock is active -> stale old-world lock must disarm cleanly!
        ctl.ArmPendingSession(91, R"({"mode":"tripod"})", "");
        CHECK(ctl.ApplyPendingSessionOnGameThread(91, 3, err), err.c_str());
        CHECK(Contains(ctl.HandleRpcCommand("camera_status", "{}"), "\"armed\":true"), "World0 tripod must arm");
        refl.inWorld2 = true;
        ctl.OnGameThreadTick(4, true, 1.0);
        std::string afterTravelSt = ctl.HandleRpcCommand("camera_status", "{}");
        CHECK(Contains(afterTravelSt, "\"armed\":false") && Contains(afterTravelSt, "world_travel"),
              "World travel must deactivate stale cross-world camera lock cleanly");
        refl.inWorld2 = false;

        // Live restore failure retains undo entry instead of silently deleting it
        refl.seqPlayer.sf = 0; refl.seqPlayer.df = 200;
        ctl.ArmPendingSession(95, "", R"([{"start_frame":20,"duration_frames":40}])");
        CHECK(ctl.ApplyPendingSessionOnGameThread(95, 5, err), err.c_str());
        refl.recordingRestore = true;
        refl.failRestoreFrameRange = true;
        CHECK(!ctl.RequestRestoreScopeOnGameThread(CameraSequencerController::UndoScope::Session, 95),
              "Failed sequence range restore must report false");
        CHECK(ctl.HasPendingOrDeferredUndo(), "Failed live restore must retain undo entry instead of dropping it");
        refl.failRestoreFrameRange = false;
        CHECK(ctl.RequestRestoreScopeOnGameThread(CameraSequencerController::UndoScope::Session, 95),
              "Retrying sequence range restore must succeed and clear undo stack");

        ctl.ArmPendingSession(99, R"({"mode":"tripod"})", "");
        CHECK(ctl.ApplyPendingSessionOnGameThread(99, 6, err), err.c_str());
        refl.gcSpawnedCam = true; // Simulate UWorld map travel destroying actor before restore
        CHECK(ctl.RequestRestoreScopeOnGameThread(CameraSequencerController::UndoScope::Session, 99),
              "Restoring after GC map travel must safely skip DestroyActor");
        refl.gcSpawnedCam = false;

        // P0 #1: Re-entrant OnReflectionDetaching + nested RequestRestoreScopeOnGameThread inside RequestRestoreScopeOnGameThread!
        ctl.ArmPendingSession(101, R"({"mode":"tripod","fov":84})", "");
        CHECK(ctl.ApplyPendingSessionOnGameThread(101, 7, err), err.c_str());
        refl.recordingRestore = true;
        bool nestedOk = false;
        bool callbackFired = false;
        refl.onSetVtRestoreCallback = [&]() {
            callbackFired = true;
            ctl.OnReflectionDetaching(&refl, true);
            nestedOk = ctl.RequestOrRunUnloadRestoreOnGameThread();
        };
        const bool outerOk = ctl.RequestRestoreScopeOnGameThread(CameraSequencerController::UndoScope::Session, 101);
        (void)outerOk;
        CHECK(callbackFired && !nestedOk && refl.curVtPtr == &refl.pawn && !ctl.HasPendingOrDeferredUndo(),
              "Re-entrant unload restore inside rollback must fire, defer nested restore, restore pawn, and clear undo stack");
        refl.recordingRestore = false;
        ctl.Attach(&refl, &host);

        // P1 #2: Live cross-world HandleWorldTravelOnGt preserves failed restore in deferred undo instead of dropping!
        refl.curVtPtr = &refl.pawn;
        ctl.ArmPendingSession(102, R"({"mode":"tripod","fov":87})", "");
        CHECK(ctl.ApplyPendingSessionOnGameThread(102, 8, err), err.c_str());
        refl.recordingRestore = true;
        refl.failSetVtRestore = true;
        refl.inWorld2 = true;
        ctl.OnGameThreadTick(9, true, 2.0);
        CHECK(ctl.HasPendingOrDeferredUndo(),
              "Failed cross-world restore during world travel must keep live undo in m_deferredUndo");
        refl.failSetVtRestore = false;
        refl.recordingRestore = false;
        refl.inWorld2 = false;
        ctl.OnGameThreadTick(10, true, 2.5);
        CHECK(!ctl.HasPendingOrDeferredUndo() && refl.curVtPtr == &refl.pawn,
              "Retrying deferred cross-world restore must restore ViewTarget and clear deferred undo");

        // P1 #3: SetPlaybackPosition noop cursor mismatch and call failure must fail closed and retain undo entry!
        refl.seqPlayer.sf = 0; refl.seqPlayer.df = 200; refl.curFrame = 15;
        ctl.ArmPendingSession(103, "", R"([{"start_frame":40,"duration_frames":90}])");
        CHECK(ctl.ApplyPendingSessionOnGameThread(103, 10, err), err.c_str());
        refl.curFrame = 55;
        refl.noopSetPlaybackPos = true;
        CHECK(!ctl.RequestRestoreScopeOnGameThread(CameraSequencerController::UndoScope::Session, 103) &&
              ctl.HasPendingOrDeferredUndo(),
              "SetPlaybackPosition cursor mismatch must fail closed and retain undo entry");
        refl.noopSetPlaybackPos = false;
        refl.failSetPlaybackPosCall = true;
        CHECK(!ctl.RequestRestoreScopeOnGameThread(CameraSequencerController::UndoScope::Session, 103) &&
              ctl.HasPendingOrDeferredUndo(),
              "SetPlaybackPosition reflection failure must fail closed and retain undo entry");
        refl.failSetPlaybackPosCall = false;
        CHECK(ctl.RequestRestoreScopeOnGameThread(CameraSequencerController::UndoScope::Session, 103) &&
              refl.curFrame == 15 && !ctl.HasPendingOrDeferredUndo(),
              "Retrying SetPlaybackPosition restore must restore curFrame and clear undo stack");
        ctl.Detach(&refl);
    }

    std::printf("[PASS] Case 13: Layer-1 clear_camera_fade, zero idle hooks, UE4/UE5 camera_ctl + sequence_playback_ranges, & strict LIFO passed\n");
    return true;
}

bool TestCase14_ZeroSerialWeakAndBlueprintVmHooks(
    const std::filesystem::path& binDir,
    const std::filesystem::path& mainDll,
    const std::filesystem::path& workDir)
{
    std::printf("[TEST] Case 14 (D-10/D-03/D-02): Zero-Serial Weak Guard, Blueprint VM RegisterHook & Transient Sequence Cleanup\n");

    MockHostBindings exp;
    CHECK(exp.Load(binDir / L"mock_ue4ss_exp.dll"), "Failed to load mock_ue4ss_exp.dll (Case 14)");
    CHECK(exp.simBlueprintSeqAndCut != nullptr, "Mock_SimulateBlueprintVmSequenceAndCut export missing");
    exp.resetState();
    MockEngineState* ms = exp.getState();

    // Configure D-10 + UE5 double + opaque TObjectPtr + GetSequence-only player BEFORE loading/running!
    ms->zeroSerialKsl            = true;
    ms->zeroSerialFollowActor    = true;
    ms->zeroSerialCreatedSeq     = true;
    ms->ue5DoubleLayout          = true;
    ms->useObjectPtrEncoding     = true;
    ms->seqPlayerOnlyGetSequence = true;
    ms->hasFollowActor           = true;
    ms->currentWorldDt           = 1.0 / 60.0;

    void* mod = exp.loadAndStartMod(mainDll.c_str());
    CHECK(mod != nullptr, "Case 14 start_mod failed");
    exp.fireUnrealInit(mod);
    HMODULE hMod = exp.getModHandle();
    CHECK(hMod != nullptr, "Case 14 main.dll handle missing");

    auto pumpUntilSettled14 = [&]() -> std::string {
        std::string st;
        for (int i = 0; i < 80; ++i) {
            exp.pumpEngineTick(0.016f);
            st = CmdJson(hMod, R"({"op":"status"})");
            if (Contains(st, "\"state\":\"recording\"") || Contains(st, "\"state\":\"failed\"")) {
                return st;
            }
            Sleep(10);
        }
        return st;
    };

    // 14A: D-10 Start + EngineGT fixed_fps + zero-serial CDO/Actor weak refs MUST NEVER call FWeakObjectPtr ctor on serial==0!
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case14_zero_serial.mp4") +
        "\",\"engine_capture_options\":{\"fixed_fps\":60,\"disable_frame_gen\":true}}"), "\"state\":\"starting\""),
        "14A start with zero-serial CDO/actor failed");
    const std::string st14a = pumpUntilSettled14();
    CHECK(Contains(st14a, "\"state\":\"recording\""),
          ("14A failed to reach recording with zero-serial objects: " + st14a).c_str());
    CHECK(!ms->zeroSerialWeakCtorCalled && ms->bUseFixedFrameRate,
          "14A D-10 regression: MakeWeak invoked host FWeakObjectPtr ctor on serial==0 CDO/object!");

    // Arm follow camera referencing zero-serial FollowActor (serial==0) AND verify destruction invalidates fallback cleanly!
    std::string camArm = SendRpcSyncWithTicks(exp, hMod,
        R"({"op":"camera_ctl","mode":"follow","socket":"head","trigger":"on_capture_start","anti_cut":true})");
    CHECK(Contains(camArm, "\"ok\":true") && Contains(camArm, "\"armed\":true") && !ms->zeroSerialWeakCtorCalled,
          ("14A follow camera on zero-serial FollowActor failed or touched FWeakObjectPtr ctor: " + camArm).c_str());

    // Arm on_new_play=true sequence range rule (Blueprint VM CreateLevelSequencePlayer + Play will trigger!)
    ms->seqStartFrame = 0; ms->seqEndFrame = 300; ms->seqCurrentFrame = 15;
    ms->cameraCutsDisabled = false;
    std::string seqArm = SendRpcSyncWithTicks(exp, hMod,
        R"({"op":"sequence_ctl","ranges":[{"filter":"CS_BossIntro","start_frame":30,"duration_frames":90,"on_new_play":true}]})");
    CHECK(Contains(seqArm, "\"ok\":true") && ms->regScriptHookCalls >= 6 && ms->activeScriptHookCount == 6,
          ("14B sequence_ctl + Blueprint ScriptHook registration failed: " + seqArm).c_str());

    // 14B: Fire Blueprint VM CreateLevelSequencePlayer (ctx.result only, parms Ret=0) + Play + SetViewTargetWithBlend cut!
    const uint64_t antiCutBefore14b = ExtractU64Field(CmdJson(hMod, R"({"op":"camera_status"})"), "anti_cut_suppressed_count");
    exp.simBlueprintSeqAndCut(true);
    exp.pumpEngineTick(0.016f);
    std::string camSt14b = CmdJson(hMod, R"({"op":"camera_status"})");
    const uint64_t antiCutAfter14b = ExtractU64Field(camSt14b, "anti_cut_suppressed_count");
    CHECK(!ms->zeroSerialWeakCtorCalled &&
          ms->seqStartFrame == 30 && ms->seqEndFrame == 120 &&
          ms->cameraCutsDisabled &&
          ms->viewTargetKind == 1 &&
          antiCutAfter14b == antiCutBefore14b + 1 &&
          Contains(camSt14b, "\"verified\":true") &&
          Contains(camSt14b, "\"requested_start\":30") &&
          Contains(camSt14b, "\"requested_duration\":90"),
          ("14B Blueprint VM ScriptHook failed on D-03 (on_new_play) or D-02 (anti_cut): " + camSt14b).c_str());

    // 14C-1: Simulate transient sequence finishing with `GetSequence() == nullptr` BEFORE `sequence_ctl []` -> must return ok:true!
    const int srCallsBefore14c1 = ms->seqSetFrameRangeCalls;
    ms->seqUnbound = true;
    std::string clearUnbound = SendRpcSyncWithTicks(exp, hMod, R"({"op":"sequence_ctl","ranges":[]})");
    CHECK(Contains(clearUnbound, "\"ok\":true") && ms->seqSetFrameRangeCalls == srCallsBefore14c1,
          ("14C-1 sequence_ctl [] with unbound transient player (GetSequence()==nullptr) must succeed without SetFrameRange: " + clearUnbound).c_str());
    ms->seqUnbound = false;

    // 14C-2: Re-arm on_new_play, trigger VM Play again, then collapse sequence range to [0, 0) (pre-GC teardown) -> ok:true!
    ms->createdSeqAlive = false;
    ms->seqStartFrame = 0; ms->seqEndFrame = 300; ms->seqCurrentFrame = 15;
    CHECK(Contains(SendRpcSyncWithTicks(exp, hMod,
        R"({"op":"sequence_ctl","ranges":[{"filter":"CS_BossIntro","start_frame":30,"duration_frames":90,"on_new_play":true}]})"),
        "\"ok\":true"), "14C-2 re-arm failed");
    exp.simBlueprintSeqAndCut(false);
    CHECK(ms->seqStartFrame == 30 && ms->seqEndFrame == 120, "14C-2 VM Play did not clamp to 30..120");
    ms->seqStartFrame = 0; ms->seqEndFrame = 0;
    std::string clearCollapsed = SendRpcSyncWithTicks(exp, hMod, R"({"op":"sequence_ctl","ranges":[]})");
    CHECK(Contains(clearCollapsed, "\"ok\":true"),
          ("14C-2 sequence_ctl [] with collapsed [0, 0) transient range must succeed: " + clearCollapsed).c_str());

    // 14C-3: Active vs stopped player cursor mismatch (`IsPlaying()` check):
    // When `IsPlaying()==true` and SetPlaybackPosition is noop -> fail closed (`ok:false`);
    // when `IsPlaying()==false` and SetFrameRange restored range -> transient finished player cleans (`ok:true`)!
    ms->createdSeqAlive = false;
    ms->seqExposeIsPlaying = true; ms->seqIsPlaying = false;
    ms->seqStartFrame = 0; ms->seqEndFrame = 300; ms->seqCurrentFrame = 15;
    CHECK(Contains(SendRpcSyncWithTicks(exp, hMod,
        R"({"op":"sequence_ctl","ranges":[{"filter":"CS_BossIntro","start_frame":30,"duration_frames":90,"on_new_play":true}]})"),
        "\"ok\":true"), "14C-3 re-arm failed");
    exp.simBlueprintSeqAndCut(false);
    ms->seqSetPlaybackPosNoop = true;
    ms->seqCurrentFrame = 45;
    ms->seqIsPlaying = true;
    std::string failActiveCursor = SendRpcSyncWithTicks(exp, hMod, R"({"op":"sequence_ctl","ranges":[]})");
    CHECK(Contains(failActiveCursor, "\"ok\":false") && Contains(failActiveCursor, "restore_incomplete"),
          ("14C-3 active playing cursor mismatch must fail closed: " + failActiveCursor).c_str());
    ms->seqIsPlaying = false;
    std::string okStoppedTransient = SendRpcSyncWithTicks(exp, hMod, R"({"op":"sequence_ctl","ranges":[]})");
    CHECK(Contains(okStoppedTransient, "\"ok\":true"),
          ("14C-3 stopped transient player after SetFrameRange restore must succeed: " + okStoppedTransient).c_str());
    ms->seqSetPlaybackPosNoop = false;
    ms->seqExposeIsPlaying    = false;

    // 14D: Disarm FollowActor cleanly while simulating zero-serial actor destruction -> ResolveWeak returns null safely!
    ms->hasFollowActor = false;
    exp.pumpEngineTick(0.016f);
    std::string restoreAll = SendRpcSyncWithTicks(exp, hMod, R"({"op":"restore_all"})");
    CHECK(Contains(restoreAll, "\"ok\":true") && !ms->zeroSerialWeakCtorCalled,
          ("14D restore_all failed: " + restoreAll).c_str());
    SendRpcSyncWithTicks(exp, hMod, R"({"op":"stop","timeout_ms":2000})");
    for (int i = 0; i < 40 && ms->activeScriptHookCount > 0; ++i) {
        exp.pumpEngineTick(0.016f);
        Sleep(10);
    }
    CHECK(ms->activeScriptHookCount == 0 && ms->unregScriptHookCalls >= 6,
          "14D ScriptHooks must auto-unregister to 0 when controller returns idle");

    exp.uninstallMod(mod);
    CHECK(ms->activeCallbackCount == 0 && ms->activeScriptHookCount == 0 &&
          ms->offGameThreadScriptHookCalls == 0 && ms->escapedHookExceptions == 0,
          "14D cleanup uninstall must leave 0 active callbacks/hooks, 0 off-GT ScriptHook calls & 0 escaped exceptions");

    // 14E-1: Direct uecap_shutdown() while ScriptHooks are active and GT is actively pumping ->
    //        all UnregisterHook calls must stay strictly on GT (0 off-GT calls), drain to 0 with no quarantine,
    //        and same-PID remount yields 6 active ScriptHooks (not 12).
    exp.resetState();
    ms = exp.getState();
    ms->currentWorldDt = 1.0 / 60.0;
    void* modE1 = exp.loadAndStartMod(mainDll.c_str());
    CHECK(modE1 != nullptr, "14E-1 start_mod failed");
    exp.fireUnrealInit(modE1);
    HMODULE hModE1 = exp.getModHandle();

    using PFN_Shut  = void(__cdecl*)();
    using PFN_SetMs = void(__cdecl*)(uint32_t);
    using PFN_GetQ  = uint32_t(__cdecl*)();
    auto fnShut  = reinterpret_cast<PFN_Shut>(GetProcAddress(hModE1, "uecap_shutdown"));
    auto fnSetMs = reinterpret_cast<PFN_SetMs>(GetProcAddress(hModE1, "uecap_set_shutdown_probe_drain_timeout_ms_for_test"));
    auto fnGetQ  = reinterpret_cast<PFN_GetQ>(GetProcAddress(hModE1, "uecap_get_quarantined_runtime_count_for_test"));
    CHECK(fnShut && fnSetMs && fnGetQ, "14E missing shutdown/quarantine test exports");

    std::string seqArmE1 = SendRpcSyncWithTicks(exp, hModE1,
        R"({"op":"sequence_ctl","ranges":[{"sequence_contains":"SEQ_Test","start_frame":10,"duration_frames":40,"on_new_play":true}]})");
    CHECK(Contains(seqArmE1, "\"ok\":true"), ("14E-1 sequence_ctl failed: " + seqArmE1).c_str());
    exp.pumpEngineTick(1.0f / 60.0f);
    CHECK(ms->activeScriptHookCount == 6 && ms->offGameThreadScriptHookCalls == 0,
          "14E-1 expected 6 GT-registered ScriptHooks and 0 off-GT calls");

    const uint32_t qBeforeE1 = fnGetQ();
    std::atomic<int> gtTicksE1{0};
    std::atomic<bool> stopPumpE1{false};
    std::thread gtPumpE1([&]() {
        while (!stopPumpE1.load(std::memory_order_acquire)) {
            exp.pumpEngineTick(1.0f / 60.0f);
            gtTicksE1.fetch_add(1, std::memory_order_release);
            Sleep(5);
        }
    });
    for (int i = 0; i < 100 && gtTicksE1.load(std::memory_order_acquire) < 2; ++i) {
        Sleep(2);
    }
    CHECK(gtTicksE1.load(std::memory_order_acquire) >= 2, "14E-1 GT pump thread did not tick");
    fnShut();
    stopPumpE1.store(true, std::memory_order_release);
    gtPumpE1.join();
    CHECK(ms->activeScriptHookCount == 0 && ms->activeCallbackCount == 0 &&
          ms->offGameThreadScriptHookCalls == 0 && fnGetQ() == qBeforeE1,
          "14E-1 direct shutdown with active GT must unregister all 6 ScriptHooks strictly on GT with 0 quarantine");
    exp.uninstallMod(modE1);

    void* modE1b = exp.loadAndStartMod(mainDll.c_str());
    CHECK(modE1b != nullptr, "14E-1 same-PID remount start_mod failed");
    exp.fireUnrealInit(modE1b);
    HMODULE hModE1b = exp.getModHandle();
    std::string seqArmE1b = SendRpcSyncWithTicks(exp, hModE1b,
        R"({"op":"sequence_ctl","ranges":[{"sequence_contains":"SEQ_Test","start_frame":10,"duration_frames":40,"on_new_play":true}]})");
    CHECK(Contains(seqArmE1b, "\"ok\":true"), ("14E-1 remount sequence_ctl failed: " + seqArmE1b).c_str());
    exp.pumpEngineTick(1.0f / 60.0f);
    CHECK(ms->activeScriptHookCount == 6 && ms->offGameThreadScriptHookCalls == 0,
          "14E-1 same-PID remount must leave exactly 6 active ScriptHooks (not 12) and 0 off-GT calls");
    exp.uninstallMod(modE1b);
    CHECK(ms->activeScriptHookCount == 0 && ms->activeCallbackCount == 0 && ms->offGameThreadScriptHookCalls == 0,
          "14E-1 remount uninstall must leave 0 active callbacks/hooks and 0 off-GT calls");

    // 14E-2: Direct uecap_shutdown() + uninstall_mod from off-GT background thread with ZERO GT ticks ->
    //        MUST NOT call UnregisterHook off-GT, MUST preserve hook IDs & quarantine runtime instead of dropping IDs,
    //        and MUST drain the orphaned 6 ScriptHooks strictly on GT on subsequent same-PID remount!
    exp.resetState();
    ms = exp.getState();
    ms->currentWorldDt = 1.0 / 60.0;
    void* modE2a = exp.loadAndStartMod(mainDll.c_str());
    CHECK(modE2a != nullptr, "14E-2 start_mod failed");
    exp.fireUnrealInit(modE2a);
    HMODULE hModE2a = exp.getModHandle();
    std::string seqArmE2 = SendRpcSyncWithTicks(exp, hModE2a,
        R"({"op":"sequence_ctl","ranges":[{"sequence_contains":"SEQ_Test","start_frame":10,"duration_frames":40,"on_new_play":true}]})");
    CHECK(Contains(seqArmE2, "\"ok\":true"), ("14E-2 sequence_ctl failed: " + seqArmE2).c_str());
    exp.pumpEngineTick(1.0f / 60.0f);
    CHECK(ms->activeScriptHookCount == 6 && ms->offGameThreadScriptHookCalls == 0,
          "14E-2 initial ScriptHooks must arm cleanly on GT");

    fnSetMs(80);
    const uint32_t qBeforeE2 = fnGetQ();
    std::thread bgShutE2([&]() {
        fnShut();
        exp.uninstallMod(modE2a);
    });
    bgShutE2.join();
    fnSetMs(5000);
    CHECK(ms->offGameThreadScriptHookCalls == 0,
          "14E-2 direct shutdown + uninstall off-GT MUST NOT call RegisterHook/UnregisterHook off-GT");
    CHECK(ms->activeScriptHookCount == 6 && fnGetQ() == qBeforeE2 + 1,
          "14E-2 direct shutdown timeout must preserve active ScriptHook IDs and quarantine runtime");

    // Same-PID remount on GT WITHOUT resetState(): quarantined 6 ScriptHooks must drain cleanly on GT!
    void* modE2b = exp.loadAndStartMod(mainDll.c_str());
    CHECK(modE2b != nullptr, "14E-2 remount start_mod failed");
    exp.fireUnrealInit(modE2b);
    HMODULE hModE2b = exp.getModHandle();
    exp.pumpEngineTick(1.0f / 60.0f);
    CHECK(ms->activeScriptHookCount == 0 && ms->offGameThreadScriptHookCalls == 0,
          "14E-2 same-PID remount on GT must drain quarantined ScriptHooks cleanly to 0 on GT");

    std::string seqArmE2b = SendRpcSyncWithTicks(exp, hModE2b,
        R"({"op":"sequence_ctl","ranges":[{"sequence_contains":"SEQ_Test","start_frame":10,"duration_frames":40,"on_new_play":true}]})");
    CHECK(Contains(seqArmE2b, "\"ok\":true"), ("14E-2 remount sequence_ctl failed: " + seqArmE2b).c_str());
    exp.pumpEngineTick(1.0f / 60.0f);
    CHECK(ms->activeScriptHookCount == 6 && ms->offGameThreadScriptHookCalls == 0,
          "14E-2 remount re-arm must yield exactly 6 active ScriptHooks (not 12) and 0 off-GT calls");
    exp.uninstallMod(modE2b);
    CHECK(ms->activeCallbackCount == 0 && ms->activeScriptHookCount == 0 &&
          ms->offGameThreadScriptHookCalls == 0 && ms->escapedHookExceptions == 0,
          "14E-2 cleanup uninstall must leave 0 active callbacks/hooks, 0 off-GT ScriptHook calls & 0 escaped exceptions");

    // 14F: Same-frame GT command-to-ScriptHook race & rollback regression (P1 from 01a256f4)
    // Pause GT strictly AFTER top-of-frame OnVerifiedGameThreadSyncHooks and BEFORE SubmitEngineAck / OnGameThreadTick
    // via getFrameCountEnteredEvt/holdGetFrameCountEvt so commands/sessions arrive mid-tick from idle state.

    // Keep the baseline idle. Queue a no-op engine restore only on the measured authoritative
    // tick to reach the existing GetFrameCount barrier, with no camera/sequence hooks requested.
    auto pumpRace = [&](bool authoritative) {
        if (authoritative) exp.pumpEngineTick(1.0f / 60.0f);
        else exp.pumpProcessEvent();
    };

    // 14F-1: sequence_ctl (on_new_play=true) arriving after top-of-frame hook sync MUST register all 6 ScriptHooks
    //        on GT before ok:true returns AND intercept a same-frame Blueprint Play without waiting for tick N+1.
    for (bool authoritative : {false, true}) {
        exp.resetState();
        ms = exp.getState();
        ms->hasGetFrameCount = true;
        ms->frameCount       = 1;
        ms->currentWorldDt   = 1.0 / 60.0;
        ms->seqStartFrame    = 0;
        ms->seqEndFrame      = 300;
        void* modF1 = exp.loadAndStartMod(mainDll.c_str());
        CHECK(modF1 != nullptr, "14F-1 start_mod failed");
        exp.fireUnrealInit(modF1);
        HMODULE hModF1 = exp.getModHandle();
        pumpRace(authoritative);
        CHECK(ms->activeCallbackCount == 3 && ms->activeScriptHookCount == 0,
              "14F-1 baseline must start idle with 0 ScriptHooks");

        HANDLE hEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hHold    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hRunBp   = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hBpDone  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(hEntered && hHold && hRunBp && hBpDone, "14F-1 CreateEventW failed");
        if (authoritative) {
            CHECK(Contains(CmdJson(hModF1, R"({"op":"restore_engine"})"), "queued_restore"), "Failed to arm GT work");
        }
        ms->getFrameCountEnteredEvt = hEntered;
        ms->holdGetFrameCountEvt    = hHold;
        ms->frameCount              = 2;

        std::thread gtThread([&]() {
            pumpRace(authoritative); // Strictly Tick N; NO Tick N+1 before Blueprint Play
            if (WaitForSingleObject(hRunBp, 3000) == WAIT_OBJECT_0) {
                exp.simBlueprintSeqAndCut(true);
                SetEvent(hBpDone);
            }
        });
        CHECK(WaitForSingleObject(hEntered, 3000) == WAIT_OBJECT_0,
              "14F-1 GT thread did not enter QueryWorldFrameStamp after tick-top hook sync");
        CHECK(ms->activeScriptHookCount == 0, "14F-1 ScriptHooks must still be 0 at mid-tick hold");

        std::string seqResp;
        std::thread rpcThread([&]() {
            seqResp = CmdJson(hModF1,
                R"({"op":"sequence_ctl","ranges":[{"sequence_contains":"CS_BossIntro","start_frame":10,"duration_frames":40,"on_new_play":true}]})");
        });
        for (int i = 0; i < 300 && ms->activeCallbackCount < 5; ++i) Sleep(5);
        Sleep(20);
        CHECK(ms->activeScriptHookCount == 0 && ms->offGameThreadScriptHookCalls == 0,
              "14F-1 off-GT EnsureCamSeqHooksRegistered must NOT call RegisterHook off-GT");

        ms->getFrameCountEnteredEvt = nullptr;
        ms->holdGetFrameCountEvt    = nullptr;
        SetEvent(hHold);
        rpcThread.join();
        CHECK(Contains(seqResp, "\"ok\":true"), ("14F-1 sequence_ctl failed: " + seqResp).c_str());
        CHECK(ms->activeScriptHookCount == 6 && ms->offGameThreadScriptHookCalls == 0,
              "14F-1 sequence_ctl ok:true MUST already have 6 ScriptHooks armed strictly on GT with zero Tick N+1");

        SetEvent(hRunBp);
        CHECK(WaitForSingleObject(hBpDone, 3000) == WAIT_OBJECT_0, "14F-1 same-frame Blueprint thread did not finish");
        gtThread.join();
        CloseHandle(hEntered);
        CloseHandle(hHold);
        CloseHandle(hRunBp);
        CloseHandle(hBpDone);

        CHECK(ms->seqStartFrame == 10 && ms->seqEndFrame == 50,
              "14F-1 same-frame Blueprint Play immediately after sequence_ctl ok:true MUST clip [10,50) without Tick N+1!");
        CHECK(ms->offGameThreadScriptHookCalls == 0, "14F-1 observed off-GT ScriptHook calls");

        SendRpcSyncWithTicks(exp, hModF1, R"({"op":"restore_all"})");
        for (int i = 0; i < 40 && ms->activeScriptHookCount > 0; ++i) {
            exp.pumpEngineTick(1.0f / 60.0f);
            Sleep(10);
        }
        exp.uninstallMod(modF1);
        CHECK(ms->activeCallbackCount == 0 && ms->activeScriptHookCount == 0 &&
              ms->offGameThreadScriptHookCalls == 0 && ms->escapedHookExceptions == 0,
              "14F-1 cleanup failed");
    }

    // 14F-2: camera_ctl (anti_cut) arriving after top-of-frame hook sync MUST register all 6 ScriptHooks
    //        before ok:true returns AND suppress same-frame Blueprint external cut without Tick N+1.
    for (bool authoritative : {false, true}) {
        exp.resetState();
        ms = exp.getState();
        ms->hasGetFrameCount = true;
        ms->frameCount       = 1;
        ms->currentWorldDt   = 1.0 / 60.0;
        void* modF2 = exp.loadAndStartMod(mainDll.c_str());
        CHECK(modF2 != nullptr, "14F-2 start_mod failed");
        exp.fireUnrealInit(modF2);
        HMODULE hModF2 = exp.getModHandle();
        pumpRace(authoritative);
        CHECK(ms->activeCallbackCount == 3 && ms->activeScriptHookCount == 0,
              "14F-2 baseline must start idle with 0 ScriptHooks");

        const uint64_t antiBeforeF2 = ExtractU64Field(CmdJson(hModF2, R"({"op":"camera_status"})"), "anti_cut_suppressed_count");
        HANDLE hEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hHold    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hRunBp   = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hBpDone  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(hEntered && hHold && hRunBp && hBpDone, "14F-2 CreateEventW failed");
        if (authoritative) {
            CHECK(Contains(CmdJson(hModF2, R"({"op":"restore_engine"})"), "queued_restore"), "Failed to arm GT work");
        }
        ms->getFrameCountEnteredEvt = hEntered;
        ms->holdGetFrameCountEvt    = hHold;
        ms->frameCount              = 2;

        std::thread gtThread([&]() {
            pumpRace(authoritative); // Strictly Tick N
            if (WaitForSingleObject(hRunBp, 3000) == WAIT_OBJECT_0) {
                exp.simBlueprintSeqAndCut(true);
                SetEvent(hBpDone);
            }
        });
        CHECK(WaitForSingleObject(hEntered, 3000) == WAIT_OBJECT_0,
              "14F-2 GT thread did not enter QueryWorldFrameStamp after tick-top hook sync");

        std::string camResp;
        std::thread rpcThread([&]() {
            camResp = CmdJson(hModF2, R"({"op":"camera_ctl","mode":"tripod","fov":82,"anti_cut":true})");
        });
        for (int i = 0; i < 300 && ms->activeCallbackCount < 5; ++i) Sleep(5);
        Sleep(20);
        CHECK(ms->activeScriptHookCount == 0 && ms->offGameThreadScriptHookCalls == 0,
              "14F-2 off-GT EnsureCamSeqHooksRegistered must NOT call RegisterHook off-GT");

        ms->getFrameCountEnteredEvt = nullptr;
        ms->holdGetFrameCountEvt    = nullptr;
        SetEvent(hHold);
        rpcThread.join();
        CHECK(Contains(camResp, "\"ok\":true") && Contains(camResp, "\"anti_cut_active\":true"),
              ("14F-2 camera_ctl failed: " + camResp).c_str());
        CHECK(ms->activeScriptHookCount == 6 && ms->offGameThreadScriptHookCalls == 0,
              "14F-2 camera_ctl ok:true MUST already have 6 ScriptHooks armed strictly on GT with zero Tick N+1");

        SetEvent(hRunBp);
        CHECK(WaitForSingleObject(hBpDone, 3000) == WAIT_OBJECT_0, "14F-2 same-frame Blueprint thread did not finish");
        gtThread.join();
        CloseHandle(hEntered);
        CloseHandle(hHold);
        CloseHandle(hRunBp);
        CloseHandle(hBpDone);

        const std::string camStF2 = CmdJson(hModF2, R"({"op":"camera_status"})");
        const uint64_t antiAfterF2 = ExtractU64Field(camStF2, "anti_cut_suppressed_count");
        CHECK(antiAfterF2 > antiBeforeF2 && ms->cameraCutsDisabled && ms->offGameThreadScriptHookCalls == 0,
              ("14F-2 same-frame Blueprint external cut after camera_ctl ok:true MUST be suppressed immediately without Tick N+1! status=" + camStF2 +
               " cutsDis=" + std::to_string(ms->cameraCutsDisabled ? 1 : 0) +
               " activeHooks=" + std::to_string(ms->activeScriptHookCount) +
               " offGt=" + std::to_string(ms->offGameThreadScriptHookCalls)).c_str());

        SendRpcSyncWithTicks(exp, hModF2, R"({"op":"restore_all"})");
        for (int i = 0; i < 40 && ms->activeScriptHookCount > 0; ++i) {
            exp.pumpEngineTick(1.0f / 60.0f);
            Sleep(10);
        }
        exp.uninstallMod(modF2);
        CHECK(ms->activeCallbackCount == 0 && ms->activeScriptHookCount == 0 &&
              ms->offGameThreadScriptHookCalls == 0 && ms->escapedHookExceptions == 0,
              "14F-2 cleanup failed");
    }

    // 14F-3: start with session camera_ctl + sequence_playback_ranges arriving after top-of-frame hook sync +
    //        direct ApplyPendingSessionOnGameThread hook-sync & rollback contract.
    for (bool authoritative : {false, true}) {
        exp.resetState();
        ms = exp.getState();
        ms->hasGetFrameCount = true;
        ms->frameCount       = 1;
        ms->currentWorldDt   = 1.0 / 60.0;
        ms->seqStartFrame    = 0;
        ms->seqEndFrame      = 300;
        void* modF3 = exp.loadAndStartMod(mainDll.c_str());
        CHECK(modF3 != nullptr, "14F-3 start_mod failed");
        exp.fireUnrealInit(modF3);
        HMODULE hModF3 = exp.getModHandle();
        pumpRace(authoritative);
        CHECK(ms->activeCallbackCount == 3 && ms->activeScriptHookCount == 0,
              "14F-3 baseline must start idle with 0 ScriptHooks");

        const uint64_t antiBeforeF3 = ExtractU64Field(CmdJson(hModF3, R"({"op":"camera_status"})"), "anti_cut_suppressed_count");
        HANDLE hEntered   = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hHold      = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hTick1Done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hRunTick2  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hTick2Done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hRunBp     = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hBpDone    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(hEntered && hHold && hTick1Done && hRunTick2 && hTick2Done && hRunBp && hBpDone, "14F-3 CreateEventW failed");

        struct ScopedCleanupF3 {
            MockEngineState* msPtr = nullptr;
            HANDLE hE{}, hH{}, hT1{}, hRT2{}, hT2{}, hRB{}, hBD{};
            std::thread t;
            ~ScopedCleanupF3() {
                if (msPtr) {
                    msPtr->getFrameCountEnteredEvt = nullptr;
                    msPtr->holdGetFrameCountEvt    = nullptr;
                }
                if (hH) SetEvent(hH);
                if (hRT2) SetEvent(hRT2);
                if (hRB) SetEvent(hRB);
                if (t.joinable()) t.join();
                if (hE) CloseHandle(hE);
                if (hH) CloseHandle(hH);
                if (hT1) CloseHandle(hT1);
                if (hRT2) CloseHandle(hRT2);
                if (hT2) CloseHandle(hT2);
                if (hRB) CloseHandle(hRB);
                if (hBD) CloseHandle(hBD);
            }
        } cf3{ ms, hEntered, hHold, hTick1Done, hRunTick2, hTick2Done, hRunBp, hBpDone, {} };

        if (authoritative) {
            CHECK(Contains(CmdJson(hModF3, R"({"op":"restore_engine"})"), "queued_restore"), "Failed to arm GT work");
        }
        ms->getFrameCountEnteredEvt = hEntered;
        ms->holdGetFrameCountEvt    = hHold;
        ms->frameCount              = 2;

        cf3.t = std::thread([&]() {
            pumpRace(authoritative); // Tick 1: Apply executes
            SetEvent(hTick1Done);
            if (WaitForSingleObject(hRunTick2, 3000) == WAIT_OBJECT_0) {
                ms->frameCount = 3;
                pumpRace(authoritative); // Tick 2: VerifyActiveHandshake -> ApplyPendingSessionOnGameThread
                SetEvent(hTick2Done);
                if (WaitForSingleObject(hRunBp, 3000) == WAIT_OBJECT_0) {
                    exp.simBlueprintSeqAndCut(true); // Immediate same-frame Blueprint Play without Tick N+1!
                    SetEvent(hBpDone);
                }
            }
        });
        CHECK(WaitForSingleObject(hEntered, 3000) == WAIT_OBJECT_0,
              "14F-3 GT thread did not enter QueryWorldFrameStamp after tick-top hook sync");

        const std::string stStart = CmdJson(hModF3,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case14f_3.mp4") +
            "\",\"engine_capture_options\":{\"fixed_fps\":60},\"camera_ctl\":{\"mode\":\"tripod\",\"fov\":89,\"anti_cut\":true},\"sequence_playback_ranges\":[{\"filter\":\"CS_BossIntro\",\"start_frame\":15,\"duration_frames\":45,\"on_new_play\":true}]}");
        CHECK(Contains(stStart, "\"state\":\"starting\""), ("14F-3 start failed: " + stStart).c_str());
        CHECK(ms->activeScriptHookCount == 0 && ms->offGameThreadScriptHookCalls == 0,
              "14F-3 off-GT start MUST NOT call RegisterHook off-GT");

        ms->getFrameCountEnteredEvt = nullptr;
        ms->holdGetFrameCountEvt    = nullptr;
        SetEvent(hHold);
        CHECK(WaitForSingleObject(hTick1Done, 3000) == WAIT_OBJECT_0, "14F-3 Tick 1 did not finish");
        SetEvent(hRunTick2);
        CHECK(WaitForSingleObject(hTick2Done, 3000) == WAIT_OBJECT_0, "14F-3 Tick 2 did not finish");
        const std::string stRecF3 = CmdJson(hModF3, R"({"op":"status"})");
        CHECK(Contains(stRecF3, "\"state\":\"recording\""),
              ("14F-3 start session must reach recording after Apply tick + Verify tick, status=" + stRecF3).c_str());
        CHECK(ms->activeScriptHookCount == 6 && ms->offGameThreadScriptHookCalls == 0,
              "14F-3 ApplyPendingSessionOnGameThread MUST arm all 6 ScriptHooks strictly on GT");

        SetEvent(hRunBp);
        CHECK(WaitForSingleObject(hBpDone, 3000) == WAIT_OBJECT_0, "14F-3 same-frame Blueprint thread did not finish");
        cf3.t.join();

        const std::string camStF3 = CmdJson(hModF3, R"({"op":"camera_status"})");
        const uint64_t antiAfterF3 = ExtractU64Field(camStF3, "anti_cut_suppressed_count");
        CHECK(ms->seqStartFrame == 15 && ms->seqEndFrame == 60 &&
              antiAfterF3 > antiBeforeF3 && ms->cameraCutsDisabled && ms->offGameThreadScriptHookCalls == 0,
              ("14F-3 same-frame Blueprint Play + cut MUST both clip [15,60) and suppress cut immediately! status=" + camStF3 +
               " sf=" + std::to_string(ms->seqStartFrame) + " ef=" + std::to_string(ms->seqEndFrame) +
               " cutsDis=" + std::to_string(ms->cameraCutsDisabled ? 1 : 0)).c_str());

        SendRpcSyncWithTicks(exp, hModF3, R"({"op":"stop","timeout_ms":2000})");
        for (int i = 0; i < 40 && ms->activeScriptHookCount > 0; ++i) {
            exp.pumpEngineTick(1.0f / 60.0f);
            Sleep(10);
        }
        exp.uninstallMod(modF3);
        CHECK(ms->activeCallbackCount == 0 && ms->activeScriptHookCount == 0 &&
              ms->offGameThreadScriptHookCalls == 0 && ms->escapedHookExceptions == 0,
              "14F-3a cleanup failed");

        // 14F-3b: Direct contract proof that ApplyPendingSessionOnGameThread calls SyncCamSeqScriptHooksOnGameThread()
        //         synchronously on GT BEFORE returning true (even without any prior tick-top sync) and rolls back cleanly on error.
        DirectLifoCamSeqRefl spyRefl;
        struct SpyHookHost final : public ICamSeqHookHost {
            CameraSequencerController* ctl = nullptr;
            int syncCalls        = 0;
            int idleNotifyCalls  = 0;
            bool syncSawWantTrue = false;
            bool EnsureCamSeqHooksRegistered() override { return true; }
            void SyncCamSeqScriptHooksOnGameThread() override {
                ++syncCalls;
                if (ctl && Contains(ctl->HandleRpcCommand("camera_status", "{}"), "\"want_pe_hooks\":true")) {
                    syncSawWantTrue = true;
                }
            }
            void NotifyCamSeqHooksIdleChanged() override { ++idleNotifyCalls; }
            uint64_t GetCurrentWorldGeneration() const override { return 1; }
        } spyHost;
        CameraSequencerController ctlSpy;
        spyHost.ctl = &ctlSpy;
        ctlSpy.Attach(&spyRefl, &spyHost);

        ctlSpy.ArmPendingSession(78,
            R"({"mode":"tripod","trigger":"on_capture_start","fov":88})",
            R"([{"start_frame":40,"duration_frames":90}])");
        std::string spyErr;
        CHECK(ctlSpy.ApplyPendingSessionOnGameThread(78, 1, spyErr), ("14F-3b ApplyPendingSession failed: " + spyErr).c_str());
        CHECK(spyHost.syncCalls == 1 && spyHost.syncSawWantTrue,
              "14F-3b ApplyPendingSessionOnGameThread MUST invoke SyncCamSeqScriptHooksOnGameThread() synchronously BEFORE returning true");
        CHECK(ctlSpy.RequestRestoreScopeOnGameThread(CameraSequencerController::UndoScope::Session, 78),
              "14F-3b restore failed");
        CHECK(!ctlSpy.WantsPeHooks(), "14F-3b controller must return idle after restore");

        spyHost.syncCalls       = 0;
        spyHost.idleNotifyCalls = 0;
        spyHost.syncSawWantTrue = false;
        ctlSpy.ArmPendingSession(79,
            R"({"mode":"tripod","trigger":"on_capture_start","fov":88})",
            R"([{"filter":"NONEXISTENT_SEQ","start_frame":40,"duration_frames":90,"on_new_play":false}])");
        CHECK(!ctlSpy.ApplyPendingSessionOnGameThread(79, 1, spyErr),
              "14F-3b failing ApplyPendingSession must return false");
        CHECK(spyHost.syncCalls == 0 && spyHost.idleNotifyCalls >= 1 && !ctlSpy.WantsPeHooks() &&
              !ctlSpy.HasPendingOrDeferredUndo() && spyRefl.curVtPtr == &spyRefl.pawn && !spyRefl.seqPlayer.cutsDis,
              "14F-3b failing ApplyPendingSession MUST roll back camera, skip ScriptHook sync, and notify idle cleanly");
        ctlSpy.Detach(&spyRefl);
    }

    // 14F-4: Rollback/failure paths in ExecuteCommandOnGt and ApplyPendingSessionOnGameThread MUST leave 0 ScriptHooks
    //        and return host callback count cleanly to baseline idle (3 callbacks) once worker processes idle cleanup.
    {
        exp.resetState();
        ms = exp.getState();
        ms->hasGetFrameCount = true;
        ms->frameCount       = 1;
        ms->currentWorldDt   = 1.0 / 60.0;
        void* modF4 = exp.loadAndStartMod(mainDll.c_str());
        CHECK(modF4 != nullptr, "14F-4 start_mod failed");
        exp.fireUnrealInit(modF4);
        HMODULE hModF4 = exp.getModHandle();
        exp.pumpEngineTick(1.0f / 60.0f);

        std::string failCam = SendRpcSyncWithTicks(exp, hModF4,
            R"({"op":"camera_ctl","mode":"follow","socket":"missing_socket"})");
        CHECK(Contains(failCam, "\"ok\":false"), ("14F-4 expected failCam ok:false, got: " + failCam).c_str());
        for (int i = 0; i < 40 && (ms->activeCallbackCount > 3 || ms->activeScriptHookCount > 0); ++i) {
            exp.pumpEngineTick(1.0f / 60.0f);
            Sleep(10);
        }
        CHECK(ms->activeScriptHookCount == 0 && ms->activeCallbackCount == 3 && ms->offGameThreadScriptHookCalls == 0,
              "14F-4 failed camera_ctl must leave 0 ScriptHooks and 3 idle callbacks");

        std::string failSeq = SendRpcSyncWithTicks(exp, hModF4,
            R"({"op":"sequence_ctl","ranges":[{"sequence_contains":"NONEXISTENT_SEQ","start_frame":0,"duration_frames":30,"on_new_play":false}]})");
        CHECK(Contains(failSeq, "\"ok\":false"), ("14F-4 expected failSeq ok:false, got: " + failSeq).c_str());
        for (int i = 0; i < 40 && (ms->activeCallbackCount > 3 || ms->activeScriptHookCount > 0); ++i) {
            exp.pumpEngineTick(1.0f / 60.0f);
            Sleep(10);
        }
        CHECK(ms->activeScriptHookCount == 0 && ms->activeCallbackCount == 3 && ms->offGameThreadScriptHookCalls == 0,
              "14F-4 failed sequence_ctl must leave 0 ScriptHooks and 3 idle callbacks");

        ms->frameCount = 2;
        std::string failStart = CmdJson(hModF4,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case14f_4_fail.mp4") +
            "\",\"camera_ctl\":{\"mode\":\"tripod\",\"fov\":85,\"anti_cut\":true},\"sequence_playback_ranges\":[{\"filter\":\"NONEXISTENT_SEQ\",\"start_frame\":0,\"duration_frames\":30,\"on_new_play\":false}]}");
        CHECK(Contains(failStart, "\"state\":\"starting\""), ("14F-4 expected starting before GT rollback, got: " + failStart).c_str());
        exp.pumpEngineTick(1.0f / 60.0f);
        ms->frameCount = 3;
        exp.pumpEngineTick(1.0f / 60.0f);
        for (int i = 0; i < 40 && (ms->activeCallbackCount > 3 || ms->activeScriptHookCount > 0); ++i) {
            exp.pumpEngineTick(1.0f / 60.0f);
            Sleep(10);
        }
        CHECK(!ms->cameraCutsDisabled && ms->activeScriptHookCount == 0 &&
              ms->activeCallbackCount == 3 && ms->offGameThreadScriptHookCalls == 0,
              "14F-4 failed ApplyPendingSessionOnGameThread must roll back camera, leave 0 ScriptHooks & return to 3 idle callbacks");

        exp.uninstallMod(modF4);
        CHECK(ms->activeCallbackCount == 0 && ms->activeScriptHookCount == 0 &&
              ms->offGameThreadScriptHookCalls == 0 && ms->escapedHookExceptions == 0,
              "14F-4 uninstall failed");
    }

    // 14G: Idle-cleanup WorkerThreadProc race between EnsureCamSeqHooksRegistered() and ArmPendingSession()
    //      during process_loopback (`m_audioRecorder.Start`) & deterministic_audio (`m_detAudioBeginInFlight`) init!
    //      `m_hookArmInFlight` (`WantsPeHooks() == true`) MUST protect PE callbacks + `camSeqScriptHooksDesired`
    //      against concurrent Worker idle cleanup until `ArmPendingSession` (or audio failure rollback) completes.
    {
        // 14G-1: process_loopback audio start + Worker idle sweep BETWEEN EnsureCamSeqHooksRegistered() and ArmPendingSession()
        exp.resetState();
        ms = exp.getState();
        ms->hasGetFrameCount = true;
        ms->frameCount       = 1;
        ms->currentWorldDt   = 1.0 / 60.0;
        ms->seqStartFrame    = 0;
        ms->seqEndFrame      = 300;
        void* modG1 = exp.loadAndStartMod(mainDll.c_str());
        CHECK(modG1 != nullptr, "14G-1 start_mod failed");
        exp.fireUnrealInit(modG1);
        HMODULE hModG1 = exp.getModHandle();
        exp.pumpEngineTick(1.0f / 60.0f);
        CHECK(ms->activeCallbackCount == 3 && ms->activeScriptHookCount == 0,
              "14G-1 baseline must start idle with 0 ScriptHooks");

        using PFN_SetAudioBarriers = void(__cdecl*)(void*, void*);
        using PFN_WaitWorkerSweep  = int(__cdecl*)(uint32_t);
        auto fnSetAudBarriers = reinterpret_cast<PFN_SetAudioBarriers>(
            GetProcAddress(hModG1, "uecap_set_start_audio_barriers_for_test"));
        auto fnWaitSweep = reinterpret_cast<PFN_WaitWorkerSweep>(
            GetProcAddress(hModG1, "uecap_wait_worker_idle_hook_sweep_for_test"));
        CHECK(fnSetAudBarriers && fnWaitSweep, "14G missing start-audio/worker-sweep test exports");

        const uint64_t antiBeforeG1 = ExtractU64Field(CmdJson(hModG1, R"({"op":"camera_status"})"), "anti_cut_suppressed_count");
        HANDLE hAudEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hAudHold    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(hAudEntered && hAudHold, "14G-1 CreateEventW failed");

        std::string stRespG1;
        struct ScopedCleanupG1 {
            PFN_SetAudioBarriers fnClr = nullptr;
            HANDLE hE{}, hH{};
            std::thread t;
            ~ScopedCleanupG1() {
                if (fnClr) fnClr(nullptr, nullptr);
                if (hH) SetEvent(hH);
                if (t.joinable()) t.join();
                if (hE) CloseHandle(hE);
                if (hH) CloseHandle(hH);
            }
        } cg1{ fnSetAudBarriers, hAudEntered, hAudHold, {} };

        fnSetAudBarriers(hAudEntered, hAudHold);
        cg1.t = std::thread([&]() {
            stRespG1 = CmdJson(hModG1,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case14g_1_proc.mp4") +
                "\",\"capture_audio\":true,\"audio_mode\":\"realtime\",\"audio_delivery\":\"wav\",\"camera_ctl\":{\"mode\":\"tripod\",\"fov\":86,\"anti_cut\":true},\"sequence_playback_ranges\":[{\"filter\":\"CS_BossIntro\",\"start_frame\":22,\"duration_frames\":44,\"on_new_play\":true}]}");
        });
        const DWORD waitG1 = WaitForSingleObject(hAudEntered, 3000);
        if (waitG1 != WAIT_OBJECT_0) {
            fnSetAudBarriers(nullptr, nullptr);
            SetEvent(hAudHold);
            if (cg1.t.joinable()) cg1.t.join();
            CHECK(false, ("14G-1 start did not reach pre-audio barrier after EnsureCamSeqHooksRegistered(), resp=" + stRespG1).c_str());
        }
        CHECK(ms->activeCallbackCount == 5 && ms->offGameThreadScriptHookCalls == 0,
              "14G-1 PE hooks must be pre-armed (5 callbacks) at audio init entry");

        // Force WorkerThreadProc (`capture_manager.cpp` idle hook sweep) to execute multiple full cycles WHILE
        // StartRecordingLocked is still paused inside process_loopback audio init BEFORE ArmPendingSession()!
        CHECK(fnWaitSweep(2500) == 1, "14G-1 WorkerThreadProc idle hook sweep did not run");
        CHECK(ms->activeCallbackCount == 5,
              "14G-1 Worker idle cleanup MUST NOT tear down pre-armed PE callbacks / hook intent before ArmPendingSession()");

        fnSetAudBarriers(nullptr, nullptr);
        SetEvent(hAudHold);
        cg1.t.join();

        CHECK(Contains(stRespG1, "\"ok\":true") && Contains(stRespG1, "\"state\":\"starting\""),
              ("14G-1 process_loopback (audio_mode=realtime) start failed: " + stRespG1).c_str());
        ms->frameCount = 2;
        exp.pumpEngineTick(1.0f / 60.0f); // Apply
        ms->frameCount = 3;
        exp.pumpEngineTick(1.0f / 60.0f); // Verify -> ApplyPendingSessionOnGameThread
        const std::string stRecG1 = CmdJson(hModG1, R"({"op":"status"})");
        CHECK(Contains(stRecG1, "\"state\":\"recording\""),
              ("14G-1 start must reach recording after Apply + Verify, got: " + stRecG1).c_str());
        CHECK(ms->activeScriptHookCount == 6 && ms->offGameThreadScriptHookCalls == 0,
              "14G-1 all 6 ScriptHooks MUST be live strictly on GT on entering recording despite mid-start Worker sweep!");

        exp.simBlueprintSeqAndCut(true);
        const std::string camStG1 = CmdJson(hModG1, R"({"op":"camera_status"})");
        const uint64_t antiAfterG1 = ExtractU64Field(camStG1, "anti_cut_suppressed_count");
        CHECK(ms->seqStartFrame == 22 && ms->seqEndFrame == 66 &&
              antiAfterG1 > antiBeforeG1 && ms->cameraCutsDisabled && ms->offGameThreadScriptHookCalls == 0,
              ("14G-1 Blueprint Play + external cut after entering recording MUST clip [22,66) & suppress cut! status=" + camStG1).c_str());
        SendRpcSyncWithTicks(exp, hModG1, R"({"op":"stop","timeout_ms":4000})");
        std::printf("  [INFO] 14G-1 verified process_loopback (realtime/sidecar) Worker sweep -> recording + 6 ScriptHooks + same-frame Blueprint clip/anti_cut\n");
        for (int i = 0; i < 40 && (ms->activeScriptHookCount > 0 || ms->activeCallbackCount > 3); ++i) {
            exp.pumpEngineTick(1.0f / 60.0f);
            Sleep(10);
        }
        exp.uninstallMod(modG1);
        CHECK(ms->activeCallbackCount == 0 && ms->activeScriptHookCount == 0 &&
              ms->offGameThreadScriptHookCalls == 0 && ms->escapedHookExceptions == 0,
              "14G-1 cleanup failed");

        // 14G-2: deterministic_audio start + Worker sweep while `m_detAudioBeginInFlight == true` outside `m_ctrlLock`
        //        before `BeginSession` / `ArmPendingSession` (plus clean hook-arm release on either success or failure!).
        exp.resetState();
        ms = exp.getState();
        ms->hasGetFrameCount = true;
        ms->frameCount       = 1;
        ms->currentWorldDt   = 1.0 / 60.0;
        ms->seqStartFrame    = 0;
        ms->seqEndFrame      = 300;
        void* modG2 = exp.loadAndStartMod(mainDll.c_str());
        CHECK(modG2 != nullptr, "14G-2 start_mod failed");
        exp.fireUnrealInit(modG2);
        HMODULE hModG2 = exp.getModHandle();
        exp.pumpEngineTick(1.0f / 60.0f);

        HANDLE hDetEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hDetHold    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(hDetEntered && hDetHold, "14G-2 CreateEventW failed");
        std::string stRespG2;
        struct ScopedCleanupG2 {
            PFN_SetAudioBarriers fnClr = nullptr;
            HANDLE hE{}, hH{};
            std::thread t;
            ~ScopedCleanupG2() {
                if (fnClr) fnClr(nullptr, nullptr);
                if (hH) SetEvent(hH);
                if (t.joinable()) t.join();
                if (hE) CloseHandle(hE);
                if (hH) CloseHandle(hH);
            }
        } cg2{ fnSetAudBarriers, hDetEntered, hDetHold, {} };

        fnSetAudBarriers(hDetEntered, hDetHold);
        cg2.t = std::thread([&]() {
            stRespG2 = CmdJson(hModG2,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case14g_2_det.mp4") +
                "\",\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"allow_video_only_on_audio_unavailable\":false,\"camera_ctl\":{\"mode\":\"tripod\",\"fov\":84,\"anti_cut\":true},\"sequence_playback_ranges\":[{\"filter\":\"CS_BossIntro\",\"start_frame\":24,\"duration_frames\":40,\"on_new_play\":true}]}");
        });
        CHECK(WaitForSingleObject(hDetEntered, 3000) == WAIT_OBJECT_0,
              "14G-2 start did not reach pre-BeginSession barrier");
        CHECK(ms->activeCallbackCount == 5 && fnWaitSweep(2500) == 1 && ms->activeCallbackCount == 5,
              "14G-2 deterministic_audio hold MUST keep PE callbacks protected from idle cleanup before ArmPendingSession");

        fnSetAudBarriers(nullptr, nullptr);
        SetEvent(hDetHold);
        cg2.t.join();

        if (Contains(stRespG2, "\"ok\":true")) {
            ms->frameCount = 2;
            exp.pumpEngineTick(1.0f / 60.0f);
            ms->frameCount = 3;
            exp.pumpEngineTick(1.0f / 60.0f);
            CHECK(Contains(CmdJson(hModG2, R"({"op":"status"})"), "\"state\":\"recording\"") &&
                  ms->activeScriptHookCount == 6 && ms->offGameThreadScriptHookCalls == 0,
                  "14G-2 deterministic_audio session must reach recording with 6 ScriptHooks armed strictly on GT");
            exp.simBlueprintSeqAndCut(true);
            CHECK(ms->seqStartFrame == 24 && ms->seqEndFrame == 64 && ms->cameraCutsDisabled,
                  "14G-2 Blueprint Play + cut must clip [24,64) and suppress cut");
            SendRpcSyncWithTicks(exp, hModG2, R"({"op":"stop","timeout_ms":4000})");
            std::printf("  [INFO] 14G-2 verified deterministic_audio Worker sweep -> recording + 6 ScriptHooks + Blueprint clip/anti_cut\n");
        } else {
            CHECK(fnWaitSweep(2500) == 1 && ms->activeCallbackCount == 3 && ms->activeScriptHookCount == 0,
                  ("14G-2 failed BeginSession rollback must clean PE callbacks back to 3 idle callbacks: " + stRespG2).c_str());
            std::printf("  [INFO] 14G-2 verified deterministic_audio mid-begin Worker protection + failure rollback to 3 idle callbacks / 0 ScriptHooks\n");
        }
        for (int i = 0; i < 40 && (ms->activeScriptHookCount > 0 || ms->activeCallbackCount > 3); ++i) {
            exp.pumpEngineTick(1.0f / 60.0f);
            Sleep(10);
        }
        exp.uninstallMod(modG2);
        CHECK(ms->activeCallbackCount == 0 && ms->activeScriptHookCount == 0 &&
              ms->offGameThreadScriptHookCalls == 0 && ms->escapedHookExceptions == 0,
              "14G-2 cleanup failed");
    }

    // 14H: Pending-GC / Dormant / Unbound / Actor-Being-Destroyed ULevelSequencePlayer symmetric filtering
    //      in ApplySeqRangesOnGt & DisableAllSequenceCutsOnGt + fail-closed original_range_unreadable preservation.
    {
        class DormantSeqFilterRefl final : public DirectLifoCamSeqRefl {
        public:
            Obj p1Dormant{ 20, L"LevelSequencePlayer /Game/Maps/T.T:PersistentLevel.SeqPlayer_Dormant_1", 0, 0, 0.0f, false };
            Obj p2Active{ 21, L"LevelSequencePlayer /Game/Maps/T.T:PersistentLevel.SeqPlayer_Active_2", 0, 240, 0.0f, false };
            Obj actor1{ 22, L"LevelSequenceActor /Game/Maps/T.T:PersistentLevel.LevelSeqActor_1" };
            Obj outerActor{ 23, L"LevelSequenceActor /Game/Maps/T.T:PersistentLevel.OuterActor_1" };
            Obj oldTagAsset{ 24, L"LevelSequence /Game/Cutscenes/CS_OLD_TAG.CS_OLD_TAG" };
            Obj bossAsset{ 25, L"LevelSequence /Game/Cutscenes/CS_BossIntro.CS_BossIntro" };
            Obj cdoPlayer{ 26, L"LevelSequencePlayer /Script/LevelSequence.Default__LevelSequencePlayer" };

            Obj* p1SeqAsset       = &oldTagAsset;
            Obj* p2SeqAsset       = &bossAsset;
            Obj* p1Outer          = nullptr;
            bool p1Playing        = false;
            bool p2Playing        = true;
            bool exposeActor1     = false;
            bool actor1Dying      = false;
            bool outerValid       = true;
            bool outerDying       = false;
            bool includeP2        = true;
            bool p1FailStartRead  = false;
            int  p1SetRangeCalls  = 0;
            int  p2SetRangeCalls  = 0;
            int  p1SetCutsCalls   = 0;
            int  p2SetCutsCalls   = 0;

            Fn fnGetSeq{ 14 }, fnIsPlaying{ 15 }, fnCreateSeq{ 16 };
            Prop pCreateCtx{ 0, L"ObjectProperty", L"WorldContextObject" };
            Prop pCreateAsset{ 8, L"ObjectProperty", L"LevelSequence" };
            Prop pCreateRet{ 16, L"ObjectProperty", L"ReturnValue" };
            Prop pActorBeingDestroyed{ 0, L"BoolProperty", L"bActorIsBeingDestroyed" };

            bool IsValidObject(void* obj) override {
                if (!obj) return false;
                if (obj == &outerActor && !outerValid) return false;
                return DirectLifoCamSeqRefl::IsValidObject(obj);
            }
            WeakObjectHandle MakeWeak(void* obj) override {
                if (!IsValidObject(obj)) return {};
                return WeakObjectHandle{ static_cast<const Obj*>(obj)->id, 77 };
            }
            void* ResolveWeak(WeakObjectHandle h) override {
                if (h.objectSerialNumber != 77) return nullptr;
                switch (h.objectIndex) {
                    case 20: return &p1Dormant;
                    case 21: return &p2Active;
                    case 22: return &actor1;
                    case 23: return outerValid ? &outerActor : nullptr;
                    case 24: return &oldTagAsset;
                    case 25: return &bossAsset;
                    case 26: return &cdoPlayer;
                    default: return DirectLifoCamSeqRefl::ResolveWeak(h);
                }
            }
            void* GetOuterObject(void* obj) override {
                if (obj == &p1Dormant) return p1Outer;
                if (obj == &p2Active) return &world;
                return DirectLifoCamSeqRefl::GetOuterObject(obj);
            }
            void* StaticFindObject(const wchar_t* path) override {
                if (path && std::wcsstr(path, L"CreateLevelSequencePlayer")) return &fnCreateSeq;
                return DirectLifoCamSeqRefl::StaticFindObject(path);
            }
            std::vector<void*> FindAllByClass(const wchar_t* cls) override {
                if (!cls) return {};
                if (std::wcscmp(cls, L"LevelSequenceActor") == 0) {
                    return exposeActor1 ? std::vector<void*>{ &actor1 } : std::vector<void*>{};
                }
                if (std::wcscmp(cls, L"LevelSequencePlayer") == 0) {
                    std::vector<void*> out{ &p1Dormant };
                    if (includeP2) out.push_back(&p2Active);
                    return out;
                }
                return {};
            }
            void* FindFunctionByName(void* objOrClass, const wchar_t* name) override {
                if (name && std::wcscmp(name, L"GetSequence") == 0) return &fnGetSeq;
                if (name && std::wcscmp(name, L"IsPlaying") == 0) return &fnIsPlaying;
                return DirectLifoCamSeqRefl::FindFunctionByName(objOrClass, name);
            }
            bool InspectFunctionParams(void* uFn, uint16_t& psz, std::vector<ReflFieldDesc>& out) override {
                auto* fn = static_cast<Fn*>(uFn);
                if (fn && fn->kind == 14) {
                    out.clear(); psz = 64;
                    out.push_back({ pRetObj.nm, pRetObj.cls, pRetObj.offset, 8, 1, 0x480, &pRetObj });
                    return true;
                }
                if (fn && fn->kind == 15) {
                    out.clear(); psz = 64;
                    out.push_back({ pIsCutsRet.nm, pIsCutsRet.cls, pIsCutsRet.offset, 1, 1, 0x480, &pIsCutsRet });
                    return true;
                }
                if (fn && fn->kind == 16) {
                    out.clear(); psz = 64;
                    out.push_back({ pCreateCtx.nm, pCreateCtx.cls, pCreateCtx.offset, 8, 1, 0x80, &pCreateCtx });
                    out.push_back({ pCreateAsset.nm, pCreateAsset.cls, pCreateAsset.offset, 8, 1, 0x80, &pCreateAsset });
                    out.push_back({ pCreateRet.nm, pCreateRet.cls, pCreateRet.offset, 8, 1, 0x480, &pCreateRet });
                    return true;
                }
                return DirectLifoCamSeqRefl::InspectFunctionParams(uFn, psz, out);
            }
            void* ReadObjectPropByName(void* obj, const wchar_t* propName) override {
                if (obj == &actor1 && propName) {
                    if (std::wcscmp(propName, L"SequencePlayer") == 0) return &p1Dormant;
                    if (std::wcscmp(propName, L"LevelSequenceAsset") == 0) return p1SeqAsset;
                }
                return nullptr;
            }
            bool ReadBoolPropByName(void* obj, const wchar_t* propName, bool& outVal) override {
                if (propName && std::wcscmp(propName, L"bActorIsBeingDestroyed") == 0) {
                    if (obj == &actor1) { outVal = actor1Dying; return true; }
                    if (obj == &outerActor) { outVal = outerDying; return true; }
                }
                return false;
            }
            bool CallProcessEvent(void* obj, void* uFn, void* parms) override {
                auto* fn  = static_cast<Fn*>(uFn);
                auto* buf = static_cast<uint8_t*>(parms);
                auto* o   = static_cast<Obj*>(obj);
                if (!fn || !o) return false;
                if (fn->kind == 1) {
                    if (o == &p1Dormant) ++p1SetRangeCalls;
                    if (o == &p2Active)  ++p2SetRangeCalls;
                    std::memcpy(&o->sf, buf, 4);
                    std::memcpy(&o->df, buf + 4, 4);
                    std::memcpy(&o->subf, buf + 8, 4);
                    if (recordingRestore) restoreLog.push_back("RestoreFrameRange");
                    return true;
                }
                if (fn->kind == 2) {
                    if (o == &p1Dormant) ++p1SetCutsCalls;
                    if (o == &p2Active)  ++p2SetCutsCalls;
                    o->cutsDis = (buf[0] != 0);
                    if (recordingRestore) restoreLog.push_back("RestoreCameraCuts");
                    return true;
                }
                if (fn->kind == 8) {
                    if (o == &p1Dormant && p1FailStartRead) return false;
                    std::memcpy(buf, &o->sf, 4);
                    float z = 0.0f;
                    std::memcpy(buf + 4, &z, 4);
                    return true;
                }
                if (fn->kind == 10) {
                    int32_t e = o->sf + o->df;
                    std::memcpy(buf, &e, 4);
                    std::memcpy(buf + 4, &o->subf, 4);
                    return true;
                }
                if (fn->kind == 12) {
                    buf[0] = o->cutsDis ? 1 : 0;
                    return true;
                }
                if (fn->kind == 14) {
                    void* seqPtr = (o == &p1Dormant) ? static_cast<void*>(p1SeqAsset)
                                 : (o == &p2Active)  ? static_cast<void*>(p2SeqAsset) : nullptr;
                    std::memcpy(buf, &seqPtr, sizeof(seqPtr));
                    return true;
                }
                if (fn->kind == 15) {
                    const bool pl = (o == &p1Dormant) ? p1Playing : (o == &p2Active ? p2Playing : false);
                    buf[0] = pl ? 1 : 0;
                    return true;
                }
                return DirectLifoCamSeqRefl::CallProcessEvent(obj, uFn, parms);
            }
        } dRefl;

        struct DormantHookHost final : public ICamSeqHookHost {
            bool EnsureCamSeqHooksRegistered() override { return true; }
            void NotifyCamSeqHooksIdleChanged() override {}
            uint64_t GetCurrentWorldGeneration() const override { return 1; }
        } dHost;

        CameraSequencerController ctlH;
        ctlH.Attach(&dRefl, &dHost);
        auto sendCmd = [&](const char* op, const std::string& json) -> std::string {
            std::string resp;
            std::atomic<bool> done{ false };
            std::thread rpc([&]() {
                resp = ctlH.HandleRpcCommand(op, json);
                done.store(true, std::memory_order_release);
            });
            for (int i = 0; i < 500 && !done.load(std::memory_order_acquire); ++i) {
                ctlH.OnGameThreadTick(1, true, 1.0 + i * 0.016);
                Sleep(2);
            }
            rpc.join();
            return resp;
        };

        // Record Player #1 (`p1Dormant`) into `m_createdSeqMap` under `"CS_OLD_TAG"` via Post hook of CreateLevelSequencePlayer.
        dRefl.p1Dormant.sf = 0; dRefl.p1Dormant.df = 120; dRefl.p1Playing = true; dRefl.p1SeqAsset = &dRefl.oldTagAsset;
        CHECK(Contains(sendCmd("sequence_ctl", R"({"ranges":[{"filter":"CS_BossIntro","start_frame":30,"duration_frames":90,"on_new_play":true}]})"), "\"ok\":true"),
              "14H arm on_new_play failed");
        uint8_t createParms[24]{};
        void* pAsset = &dRefl.oldTagAsset;
        void* pRet   = &dRefl.p1Dormant;
        std::memcpy(createParms + 8, &pAsset, sizeof(pAsset));
        std::memcpy(createParms + 16, &pRet, sizeof(pRet));
        ctlH.OnProcessEventPostFast(&dRefl.cdoPlayer, &dRefl.fnCreateSeq, createParms);
        CHECK(Contains(sendCmd("restore_all", "{}"), "\"ok\":true"), "14H initial restore_all failed");

        // Precondition proof (non-vacuous): before pruning, `p1Dormant` (`bossAsset` swap would NOT have CS_OLD_TAG in name) matches `"CS_OLD_TAG"` via m_createdSeqMap!
        dRefl.p1Dormant.sf = 0; dRefl.p1Dormant.df = 240; dRefl.p1Playing = true; dRefl.p1SeqAsset = &dRefl.bossAsset;
        dRefl.includeP2 = false;
        CHECK(Contains(sendCmd("sequence_ctl", R"({"ranges":[{"filter":"CS_OLD_TAG","start_frame":10,"duration_frames":50,"on_new_play":false}]})"), "\"ok\":true"),
              "14H precondition: p1Dormant MUST match CS_OLD_TAG via m_createdSeqMap before dormant prune");
        CHECK(Contains(sendCmd("restore_all", "{}"), "\"ok\":true"), "14H precondition restore_all failed");

        // 14H-1a: Dormant `[0, 0)` + `!IsPlaying()` p1Dormant alongside active p2Active `[0, 240)` ->
        //         MUST skip p1Dormant, prune p1Dormant from m_createdSeqMap, crop p2Active [30, 120),
        //         AND DisableAllSequenceCutsOnGt must NOT touch p1Dormant!
        dRefl.p1Dormant.sf = 0; dRefl.p1Dormant.df = 0; dRefl.p1Playing = false; dRefl.p1SeqAsset = &dRefl.oldTagAsset;
        dRefl.p1Outer = nullptr; dRefl.exposeActor1 = false; dRefl.includeP2 = true;
        dRefl.p2Active.sf = 0; dRefl.p2Active.df = 240; dRefl.p2Active.cutsDis = false; dRefl.p2Playing = true;
        dRefl.p1SetRangeCalls = dRefl.p2SetRangeCalls = dRefl.p1SetCutsCalls = dRefl.p2SetCutsCalls = 0;

        std::string h1Seq = sendCmd("sequence_ctl", R"({"ranges":[{"filter":"CS_BossIntro","start_frame":30,"duration_frames":90,"on_new_play":false}]})");
        CHECK(Contains(h1Seq, "\"ok\":true") && Contains(h1Seq, "\"verified\":true") &&
              dRefl.p1SetRangeCalls == 0 && dRefl.p2SetRangeCalls == 2 &&
              dRefl.p2Active.sf == 30 && dRefl.p2Active.df == 90,
              ("14H-1a sequence_ctl must skip dormant [0,0) !IsPlaying player and crop active Player #2 (p1Calls=" +
               std::to_string(dRefl.p1SetRangeCalls) + ", p2Calls=" + std::to_string(dRefl.p2SetRangeCalls) + "): " + h1Seq).c_str());

        std::string h1Cam = sendCmd("camera_ctl", R"({"mode":"tripod","fov":88,"anti_cut":true})");
        CHECK(Contains(h1Cam, "\"ok\":true") && Contains(h1Cam, "\"undo_stack_depth\":4") &&
              dRefl.p1SetCutsCalls == 0 && dRefl.p2SetCutsCalls == 1 && dRefl.p2Active.cutsDis,
              ("14H-1a camera_ctl DisableAllSequenceCutsOnGt must skip dormant Player #1 (undo depth=4, 0 SetCuts on p1): " + h1Cam).c_str());
        CHECK(Contains(sendCmd("restore_all", "{}"), "\"undo_stack_depth\":0") &&
              dRefl.p2Active.sf == 0 && dRefl.p2Active.df == 240 && !dRefl.p2Active.cutsDis,
              "14H-1a restore_all failed");

        // Prove p1Dormant's `"CS_OLD_TAG"` entry WAS pruned from m_createdSeqMap when skipped:
        dRefl.p1Dormant.sf = 0; dRefl.p1Dormant.df = 240; dRefl.p1Playing = true; dRefl.p1SeqAsset = &dRefl.bossAsset;
        dRefl.includeP2 = false;
        std::string h1Prune = sendCmd("sequence_ctl", R"({"ranges":[{"filter":"CS_OLD_TAG","start_frame":10,"duration_frames":20,"on_new_play":false}]})");
        CHECK(Contains(h1Prune, "\"ok\":false") && Contains(h1Prune, "no_matching_level_sequence_player"),
              ("14H-1a stale m_createdSeqMap entry for dormant Player #1 was NOT pruned: " + h1Prune).c_str());

        // 14H-1b: Variant ii (GetSequence() == nullptr with non-zero [0,100)) & Variant iii (Outer/Actor bActorIsBeingDestroyed == true with [0,120) & playing)
        dRefl.includeP2 = true;
        for (int v = 0; v < 2; ++v) {
            dRefl.p1SetRangeCalls = dRefl.p2SetRangeCalls = dRefl.p1SetCutsCalls = dRefl.p2SetCutsCalls = 0;
            dRefl.p2Active.sf = 0; dRefl.p2Active.df = 240; dRefl.p2Active.cutsDis = false;
            if (v == 0) {
                dRefl.p1Dormant.sf = 0; dRefl.p1Dormant.df = 100; dRefl.p1Playing = true;
                dRefl.p1SeqAsset = nullptr; dRefl.p1Outer = nullptr; dRefl.exposeActor1 = false;
            } else {
                dRefl.p1Dormant.sf = 0; dRefl.p1Dormant.df = 120; dRefl.p1Playing = true;
                dRefl.p1SeqAsset = &dRefl.bossAsset; dRefl.p1Outer = &dRefl.outerActor;
                dRefl.outerValid = true; dRefl.outerDying = true;
                dRefl.exposeActor1 = true; dRefl.actor1Dying = true;
            }
            std::string h1bSeq = sendCmd("sequence_ctl", R"({"ranges":[{"filter":"CS_BossIntro","start_frame":30,"duration_frames":90,"on_new_play":false}]})");
            CHECK(Contains(h1bSeq, "\"ok\":true") && dRefl.p1SetRangeCalls == 0 && dRefl.p2Active.sf == 30 && dRefl.p2Active.df == 90,
                  ("14H-1b variant " + std::to_string(v) + " sequence_ctl failed: " + h1bSeq).c_str());
            std::string h1bCam = sendCmd("camera_ctl", R"({"mode":"tripod","fov":88,"anti_cut":true})");
            CHECK(Contains(h1bCam, "\"ok\":true") && Contains(h1bCam, "\"undo_stack_depth\":4") &&
                  dRefl.p1SetCutsCalls == 0 && dRefl.p2SetCutsCalls == 1,
                  ("14H-1b variant " + std::to_string(v) + " camera_ctl failed: " + h1bCam).c_str());
            CHECK(Contains(sendCmd("restore_all", "{}"), "\"undo_stack_depth\":0"), "14H-1b restore_all failed");
        }

        // 14H-2: ONLY dormant Player #1 exists -> on_new_play:true arms ok:true; on_new_play:false returns no_matching_level_sequence_player (NOT original_range_unreadable)!
        dRefl.includeP2 = false;
        dRefl.exposeActor1 = false; dRefl.p1Outer = nullptr;
        dRefl.p1Dormant.sf = 0; dRefl.p1Dormant.df = 0; dRefl.p1Playing = false; dRefl.p1SeqAsset = &dRefl.bossAsset;
        CHECK(Contains(sendCmd("sequence_ctl", R"({"ranges":[{"filter":"CS_BossIntro","start_frame":30,"duration_frames":90,"on_new_play":true}]})"), "\"ok\":true"),
              "14H-2 dormant-only on_new_play:true must arm cleanly");
        CHECK(Contains(sendCmd("restore_all", "{}"), "\"ok\":true"), "14H-2 clear failed");
        std::string h2Imm = sendCmd("sequence_ctl", R"({"ranges":[{"filter":"CS_BossIntro","start_frame":30,"duration_frames":90,"on_new_play":false}]})");
        CHECK(Contains(h2Imm, "\"ok\":false") && Contains(h2Imm, "no_matching_level_sequence_player"),
              ("14H-2 dormant-only on_new_play:false must return no_matching_level_sequence_player (not original_range_unreadable), got: " + h2Imm).c_str());

        // 14H-3: Fail-closed preservation: `[0,0)` with IsPlaying()==true OR failed ReadPlayerQualifiedTime MUST NOT be skipped!
        dRefl.p1Dormant.sf = 0; dRefl.p1Dormant.df = 0; dRefl.p1Playing = true; dRefl.p1SeqAsset = &dRefl.bossAsset;
        dRefl.p1Dormant.name = L"LevelSequencePlayer /Game/CS_BossIntro.CS_BossIntro_PlayingZero";
        std::string h3PlayingZero = sendCmd("sequence_ctl", R"({"ranges":[{"filter":"CS_BossIntro","start_frame":30,"duration_frames":90,"on_new_play":false}]})");
        CHECK(Contains(h3PlayingZero, "\"ok\":false") && Contains(h3PlayingZero, "original_range_unreadable"),
              ("14H-3 playing [0,0) player MUST fail closed with original_range_unreadable, got: " + h3PlayingZero).c_str());

        dRefl.p1Dormant.sf = 0; dRefl.p1Dormant.df = 240; dRefl.p1Playing = true; dRefl.p1FailStartRead = true;
        std::string h3FailRead = sendCmd("sequence_ctl", R"({"ranges":[{"filter":"CS_BossIntro","start_frame":30,"duration_frames":90,"on_new_play":false}]})");
        CHECK(Contains(h3FailRead, "\"ok\":false") && Contains(h3FailRead, "original_range_unreadable"),
              ("14H-3 unreadable GetStartTime on bound player MUST fail closed with original_range_unreadable, got: " + h3FailRead).c_str());

        ctlH.Detach(&dRefl);
        std::printf("  [INFO] 14H verified dormant/unbound/dying SeqPlayer filtering, m_createdSeqMap prune, DisableAllSequenceCutsOnGt skip & fail-closed preservation\n");
    }

    std::printf("[PASS] Case 14 (D-10/D-03/D-02 + ScriptHook GT/Quarantine P0/P1): Zero-Serial Weak Guard, Blueprint VM RegisterHook, ScriptHook GT/Remount Drain & Transient Sequence Cleanup passed\n");
    return true;
}

// --- Part H: Case 15 (Real Mock UE4SS GT + D3D11 + Synthetic WASAPI: Starting Drain, GT-Ahead Frame-0 Anchor, Rollback & Diagnostics) ---

volatile int g_gt15SynthSink = 0;

class Gt15SynthAudioClock final : public IAudioClock {
public:
    explicit Gt15SynthAudioClock(uint32_t sampleRate) : m_freq(sampleRate) {}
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
        g_gt15SynthSink += 211;
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    __declspec(noinline) STDMETHODIMP GetFrequency(UINT64* pu64Frequency) override {
        g_gt15SynthSink += 223;
        if (!pu64Frequency) return E_POINTER;
        *pu64Frequency = m_freq;
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetPosition(UINT64* pu64Position, UINT64* pu64QPCPosition) override {
        g_gt15SynthSink += 227;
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

class Gt15SynthRenderClient final : public IAudioRenderClient {
public:
    Gt15SynthRenderClient(uint32_t maxFrames, uint16_t blockAlign, Gt15SynthAudioClock* clk, std::atomic<uint32_t>* hwPadding)
        : m_buf(static_cast<size_t>(maxFrames) * blockAlign, 0u)
        , m_blockAlign(blockAlign)
        , m_clk(clk)
        , m_hwPadding(hwPadding)
    {
        if (m_clk) m_clk->AddRef();
    }
    ~Gt15SynthRenderClient() { if (m_clk) m_clk->Release(); }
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
        g_gt15SynthSink += 229;
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    __declspec(noinline) STDMETHODIMP GetBuffer(UINT32 n, BYTE** ppData) override {
        g_gt15SynthSink += 233 + static_cast<int>(n & 0x7);
        if (!ppData) return E_POINTER;
        if (static_cast<size_t>(n) * m_blockAlign > m_buf.size()) return AUDCLNT_E_BUFFER_TOO_LARGE;
        *ppData = m_buf.data();
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP ReleaseBuffer(UINT32 n, DWORD dwFlags) override {
        g_gt15SynthSink += 239 + static_cast<int>((n + dwFlags) & 0x7);
        m_hwTotalFrames.fetch_add(n, std::memory_order_acq_rel);
        if (m_hwPadding) m_hwPadding->fetch_add(n, std::memory_order_acq_rel);
        if (m_clk) m_clk->m_hwPos.fetch_add(n, std::memory_order_acq_rel);
        if ((dwFlags & AUDCLNT_BUFFERFLAGS_SILENT) != 0) {
            m_hwSilentFrames.fetch_add(n, std::memory_order_acq_rel);
        } else {
            const size_t bytes = static_cast<size_t>(n) * m_blockAlign;
            bool nz = false;
            for (size_t i = 0; i < bytes; ++i) {
                if (m_buf[i] != 0) { nz = true; break; }
            }
            if (nz) m_hwNonZeroFrames.fetch_add(n, std::memory_order_acq_rel);
        }
        return S_OK;
    }
    std::atomic<uint64_t> m_hwTotalFrames{ 0 };
    std::atomic<uint64_t> m_hwSilentFrames{ 0 };
    std::atomic<uint64_t> m_hwNonZeroFrames{ 0 };
private:
    volatile LONG          m_ref        = 1;
    std::vector<uint8_t>   m_buf;
    uint16_t               m_blockAlign = 8;
    Gt15SynthAudioClock*   m_clk        = nullptr;
    std::atomic<uint32_t>* m_hwPadding  = nullptr;
};

class Gt15SynthAudioClient final : public IAudioClient3 {
public:
    Gt15SynthAudioClient() = default;
    ~Gt15SynthAudioClient() {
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
        g_gt15SynthSink += 241;
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }
    __declspec(noinline) STDMETHODIMP Initialize(
        AUDCLNT_SHAREMODE shareMode, DWORD streamFlags, REFERENCE_TIME bufDur,
        REFERENCE_TIME periodicity, const WAVEFORMATEX* fmt, LPCGUID) override
    {
        g_gt15SynthSink += 251 + static_cast<int>(shareMode) + static_cast<int>(streamFlags & 0xF);
        (void)bufDur; (void)periodicity;
        if (!fmt) return E_POINTER;
        m_sampleRate   = fmt->nSamplesPerSec;
        m_blockAlign   = fmt->nBlockAlign;
        m_periodFrames = std::max<UINT32>(64u, m_sampleRate / 100u);
        m_bufferFrames = m_periodFrames * 2u;
        if (m_clk) m_clk->Release();
        if (m_rc)  m_rc->Release();
        m_hwPadding.store(0, std::memory_order_release);
        m_clk = new Gt15SynthAudioClock(m_sampleRate);
        m_rc  = new Gt15SynthRenderClient(m_bufferFrames * 4u, m_blockAlign, m_clk, &m_hwPadding);
        m_initialized = true;
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetBufferSize(UINT32* p) override {
        g_gt15SynthSink += 257;
        if (!p) return E_POINTER;
        *p = m_bufferFrames;
        return S_OK;
    }
    STDMETHODIMP GetStreamLatency(REFERENCE_TIME* p) override { if (!p) return E_POINTER; *p = 100000; return S_OK; }
    __declspec(noinline) STDMETHODIMP GetCurrentPadding(UINT32* p) override {
        g_gt15SynthSink += 263;
        if (!p) return E_POINTER;
        *p = std::min(m_bufferFrames, m_hwPadding.load(std::memory_order_acquire));
        return S_OK;
    }
    STDMETHODIMP IsFormatSupported(AUDCLNT_SHAREMODE, const WAVEFORMATEX*, WAVEFORMATEX**) override { return S_OK; }
    STDMETHODIMP GetMixFormat(WAVEFORMATEX**) override { return E_NOTIMPL; }
    STDMETHODIMP GetDevicePeriod(REFERENCE_TIME*, REFERENCE_TIME*) override { return E_NOTIMPL; }
    __declspec(noinline) STDMETHODIMP Start() override {
        g_gt15SynthSink += 269;
        StartHwTimer();
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP Stop() override {
        g_gt15SynthSink += 271;
        StopHwTimer();
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP Reset() override { g_gt15SynthSink += 277; return S_OK; }
    __declspec(noinline) STDMETHODIMP SetEventHandle(HANDLE h) override {
        g_gt15SynthSink += 281 + (h ? 1 : 0);
        m_hwEvt = h;
        return S_OK;
    }
    __declspec(noinline) STDMETHODIMP GetService(REFIID riid, void** ppv) override {
        g_gt15SynthSink += 283;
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
        g_gt15SynthSink += 293 + static_cast<int>(streamFlags & 0xF) + static_cast<int>(periodInFrames & 0xFF);
        if (!fmt) return E_POINTER;
        m_sampleRate   = fmt->nSamplesPerSec;
        m_blockAlign   = fmt->nBlockAlign;
        m_periodFrames = periodInFrames ? periodInFrames : std::max<UINT32>(64u, m_sampleRate / 100u);
        m_bufferFrames = m_periodFrames * 2u;
        if (m_clk) m_clk->Release();
        if (m_rc)  m_rc->Release();
        m_hwPadding.store(0, std::memory_order_release);
        m_clk = new Gt15SynthAudioClock(m_sampleRate);
        m_rc  = new Gt15SynthRenderClient(m_bufferFrames * 4u, m_blockAlign, m_clk, &m_hwPadding);
        m_initialized = true;
        return S_OK;
    }
    Gt15SynthRenderClient* RenderClient() const { return m_rc; }
    UINT32                 PeriodFrames() const { return m_periodFrames; }
private:
    void StartHwTimer() {
        StopHwTimer();
        if (!m_hwEvt) return;
        m_timerStop.store(false, std::memory_order_release);
        m_timerThread = std::thread([this]() {
            while (!m_timerStop.load(std::memory_order_acquire)) {
                Sleep(10);
                uint32_t cur = m_hwPadding.load(std::memory_order_acquire);
                while (cur > 0) {
                    const uint32_t next = (cur > m_periodFrames) ? (cur - m_periodFrames) : 0u;
                    if (m_hwPadding.compare_exchange_weak(cur, next, std::memory_order_acq_rel)) break;
                }
                if (!m_timerStop.load(std::memory_order_acquire) && m_hwEvt) SetEvent(m_hwEvt);
            }
        });
    }
    void StopHwTimer() {
        m_timerStop.store(true, std::memory_order_release);
        if (m_timerThread.joinable()) m_timerThread.join();
    }
    volatile LONG          m_ref          = 1;
    bool                   m_initialized  = false;
    UINT32                 m_sampleRate   = 48000;
    uint16_t               m_blockAlign   = 8;
    UINT32                 m_periodFrames = 480;
    UINT32                 m_bufferFrames = 960;
    HANDLE                 m_hwEvt        = nullptr;
    std::atomic<bool>      m_timerStop{ false };
    std::atomic<uint32_t>  m_hwPadding{ 0 };
    std::thread            m_timerThread;
    Gt15SynthAudioClock*   m_clk          = nullptr;
    Gt15SynthRenderClient* m_rc           = nullptr;
};

struct Gt15SynthMixer {
    Microsoft::WRL::ComPtr<Gt15SynthAudioClient> client;
    Microsoft::WRL::ComPtr<IAudioRenderClient>   rc;
    Microsoft::WRL::ComPtr<IAudioClock>          clk;
    HANDLE                 appEvt = nullptr;
    std::atomic<float>     amp{ 0.50f };
    std::atomic<uint64_t>  sampleCursor{ 0 };
    std::atomic<bool>      stopReq{ false };
    UINT32                 cachedBufFrames = 0;
    std::thread            worker;

    ~Gt15SynthMixer() { Stop(); }

    bool Start(HMODULE hMod) {
        using PFN_BindAc = void(__cdecl*)(void*);
        auto fnBind = reinterpret_cast<PFN_BindAc>(GetProcAddress(hMod, "uecap_bind_audio_client_for_test"));
        if (!fnBind) return false;
        appEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!appEvt) return false;
        client.Attach(new Gt15SynthAudioClient());
        fnBind(static_cast<IAudioClient*>(client.Get()));

        WAVEFORMATEX wf{};
        wf.wFormatTag      = WAVE_FORMAT_IEEE_FLOAT;
        wf.nChannels       = 2;
        wf.nSamplesPerSec  = 48000;
        wf.wBitsPerSample  = 32;
        wf.nBlockAlign     = 8;
        wf.nAvgBytesPerSec = 48000 * 8;
        if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 200000, 100000, &wf, nullptr))) return false;
        client->GetBufferSize(&cachedBufFrames);
        client->SetEventHandle(appEvt);
        if (FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(rc.GetAddressOf())))) return false;
        if (FAILED(client->GetService(__uuidof(IAudioClock), reinterpret_cast<void**>(clk.GetAddressOf())))) return false;
        client->Start();
        stopReq.store(false, std::memory_order_release);
        worker = std::thread([this]() {
            const UINT32 period = client->PeriodFrames();
            constexpr double kTwoPi = 6.28318530717958647692;
            while (!stopReq.load(std::memory_order_acquire)) {
                WaitForSingleObject(appEvt, 15);
                if (stopReq.load(std::memory_order_acquire)) break;
                UINT32 pad = 0;
                if (FAILED(client->GetCurrentPadding(&pad))) continue;
                while (!stopReq.load(std::memory_order_acquire) && cachedBufFrames > pad && (cachedBufFrames - pad) >= period * 2u) {
                    BYTE* ptr = nullptr;
                    if (FAILED(rc->GetBuffer(period, &ptr)) || !ptr) break;
                    auto* flt = reinterpret_cast<float*>(ptr);
                    const float curAmp = amp.load(std::memory_order_acquire);
                    const uint64_t base = sampleCursor.load(std::memory_order_relaxed);
                    for (UINT32 i = 0; i < period; ++i) {
                        const float v = (curAmp > 0.0f)
                            ? (curAmp * static_cast<float>(std::sin(kTwoPi * 440.0 * static_cast<double>(base + i) / 48000.0)))
                            : 0.0f;
                        flt[i * 2 + 0] = v;
                        flt[i * 2 + 1] = v;
                    }
                    rc->ReleaseBuffer(period, 0);
                    sampleCursor.fetch_add(period, std::memory_order_acq_rel);
                    if (FAILED(client->GetCurrentPadding(&pad))) break;
                }
            }
        });
        return true;
    }

    void Stop() {
        stopReq.store(true, std::memory_order_release);
        if (appEvt) SetEvent(appEvt);
        if (worker.joinable()) worker.join();
        if (client) client->Stop();
        rc.Reset();
        clk.Reset();
        client.Reset();
        if (appEvt) { CloseHandle(appEvt); appEvt = nullptr; }
    }
};

struct Gt15HiddenD3D11Host {
    HMODULE                                          hD3d11 = nullptr;
    HWND                                             hwnd   = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Device>             dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>      ctx;
    Microsoft::WRL::ComPtr<IDXGISwapChain1>          sc;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView>   rtv;

    ~Gt15HiddenD3D11Host() { Destroy(); }

    bool Init() {
        hD3d11 = LoadLibraryW(L"d3d11.dll");
        if (!hD3d11) return false;
        auto fnCreate = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(hD3d11, "D3D11CreateDevice"));
        if (!fnCreate) return false;

        WNDCLASSEXW wc{ sizeof(WNDCLASSEXW) };
        wc.lpfnWndProc   = DefWindowProcW;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"UECapGt15HiddenWnd";
        RegisterClassExW(&wc);
        hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, -32000, -32000, 160, 90, nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd) return false;

        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        if (FAILED(hr)) {
            hr = fnCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        }
        if (FAILED(hr) || !dev) return false;

        Microsoft::WRL::ComPtr<IDXGIDevice>   dxgiDev;
        Microsoft::WRL::ComPtr<IDXGIAdapter>  adapter;
        Microsoft::WRL::ComPtr<IDXGIFactory2> fac2;
        if (FAILED(dev.As(&dxgiDev)) || FAILED(dxgiDev->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(fac2.GetAddressOf()))))
        {
            return false;
        }
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width       = 160;
        sd.Height      = 90;
        sd.Format      = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc  = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(fac2->CreateSwapChainForHwnd(dev.Get(), hwnd, &sd, nullptr, nullptr, &sc)) || !sc) return false;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> bb;
        sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(bb.GetAddressOf()));
        dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
        return true;
    }

    void PresentFrame(uint32_t frameNum) {
        float col[4] = {
            static_cast<float>((frameNum * 19) % 255) / 255.0f,
            static_cast<float>((frameNum * 37) % 255) / 255.0f,
            static_cast<float>((frameNum * 61) % 255) / 255.0f,
            1.0f
        };
        ctx->ClearRenderTargetView(rtv.Get(), col);
        sc->Present(0, 0);
    }

    HRESULT PresentRejectedFrame(uint32_t frameNum) {
        float col[4] = {
            static_cast<float>((frameNum * 23) % 255) / 255.0f,
            static_cast<float>((frameNum * 41) % 255) / 255.0f,
            static_cast<float>((frameNum * 71) % 255) / 255.0f,
            1.0f
        };
        ctx->ClearRenderTargetView(rtv.Get(), col);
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

std::string SendRpcSyncWithTicksLong(MockHostBindings& host, HMODULE hMod, const std::string& reqJson) {
    std::atomic<bool> done{ false };
    std::string resp;
    std::thread caller([&]() {
        resp = CmdJson(hMod, reqJson);
        done.store(true, std::memory_order_release);
    });
    Sleep(10);
    for (int i = 0; i < 2000 && !done.load(std::memory_order_acquire); ++i) {
        host.pumpEngineTick(1.0f / 60.0f);
        Sleep(10);
    }
    if (caller.joinable()) caller.join();
    return resp;
}

bool ParseSimpleFloat32StereoWav(const std::filesystem::path& p, std::vector<float>& outSamples, uint64_t& outFrames) {
    outSamples.clear();
    outFrames = 0;
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return false;
    char hdr[12]{};
    ifs.read(hdr, 12);
    if (ifs.gcount() < 12) return false;
    if ((std::memcmp(hdr, "RIFF", 4) != 0 && std::memcmp(hdr, "RF64", 4) != 0) || std::memcmp(hdr + 8, "WAVE", 4) != 0) return false;
    uint16_t ch = 0, bps = 0;
    uint64_t ds64Data = 0;
    while (ifs) {
        char cid[4]{};
        uint32_t csz = 0;
        ifs.read(cid, 4);
        ifs.read(reinterpret_cast<char*>(&csz), 4);
        if (ifs.gcount() < 4) break;
        if (std::memcmp(cid, "ds64", 4) == 0 && csz >= 24) {
            uint64_t r64 = 0, d64 = 0, s64 = 0;
            ifs.read(reinterpret_cast<char*>(&r64), 8);
            ifs.read(reinterpret_cast<char*>(&d64), 8);
            ifs.read(reinterpret_cast<char*>(&s64), 8);
            ds64Data = d64;
            if (csz > 24) ifs.seekg(csz - 24, std::ios::cur);
        } else if (std::memcmp(cid, "fmt ", 4) == 0 && csz >= 16) {
            std::vector<uint8_t> fb(csz);
            ifs.read(reinterpret_cast<char*>(fb.data()), csz);
            std::memcpy(&ch, fb.data() + 2, 2);
            std::memcpy(&bps, fb.data() + 14, 2);
        } else if (std::memcmp(cid, "data", 4) == 0) {
            const uint64_t dataBytes = (csz == 0xFFFFFFFFu && ds64Data > 0) ? ds64Data : static_cast<uint64_t>(csz);
            if (ch != 2 || bps != 32 || (dataBytes % 8u) != 0) return false;
            outFrames = dataBytes / 8u;
            outSamples.resize(static_cast<size_t>(outFrames * 2u));
            ifs.read(reinterpret_cast<char*>(outSamples.data()), static_cast<std::streamsize>(dataBytes));
            return static_cast<uint64_t>(ifs.gcount()) == dataBytes;
        } else {
            ifs.seekg(csz, std::ios::cur);
        }
    }
    return false;
}

float MaxAbsStereoWindow(const std::vector<float>& pcm, size_t startFrame, size_t endFrame) {
    const size_t total = pcm.size() / 2u;
    const size_t hi = std::min(total, endFrame);
    float mx = 0.0f;
    for (size_t f = startFrame; f < hi; ++f) {
        mx = std::max(mx, std::fabs(pcm[f * 2 + 0]));
        mx = std::max(mx, std::fabs(pcm[f * 2 + 1]));
    }
    return mx;
}

std::string ReadWholeText(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

int RunCase15GtAudioChildMode(
    const std::filesystem::path& binDir,
    const std::filesystem::path& mainDll,
    const std::filesystem::path& workDir)
{
    std::filesystem::create_directories(workDir);
    MockHostBindings exp;
    if (!exp.Load(binDir / L"mock_ue4ss_exp.dll")) {
        std::fprintf(stderr, "[Case 15] Failed to load mock_ue4ss_exp.dll\n");
        return 10;
    }
    exp.resetState();
    auto* ms = exp.getState();
    ms->bUseFixedFrameRate = false;
    ms->fixedFrameRate     = 37.0f;
    ms->currentWorldDt     = 1.0 / 60.0;

    void* mod = exp.loadAndStartMod(mainDll.c_str());
    if (!mod) {
        std::fprintf(stderr, "[Case 15] loadAndStartMod failed\n");
        return 11;
    }
    exp.fireUnrealInit(mod);
    HMODULE hMod = exp.getModHandle();
    exp.pumpEngineTick(1.0f / 60.0f);

    Gt15HiddenD3D11Host d3d;
    if (!d3d.Init()) {
        std::fprintf(stderr, "[Case 15] HiddenD3D11Host Init failed\n");
        exp.uninstallMod(mod);
        return 12;
    }
    d3d.PresentFrame(0);
    d3d.PresentFrame(1);

    Gt15SynthMixer mixer;
    if (!mixer.Start(hMod)) {
        std::fprintf(stderr, "[Case 15] SynthMixer Start failed\n");
        d3d.Destroy();
        exp.uninstallMod(mod);
        return 13;
    }
    Sleep(25);

    auto cleanupAll = [&]() {
        mixer.Stop();
        d3d.Destroy();
        exp.uninstallMod(mod);
    };

    // --- 15A: Real Mock UE4SS GT Starting silent drain + GT-ahead (+4 ticks before Frame 0) anchor -> Tier 1 & 0 residual ---
    {
        mixer.amp.store(0.50f, std::memory_order_release);
        Sleep(20);
        const auto vidA = workDir / L"case15a_gt_ahead.mp4";
        const auto wavA = workDir / L"case15a_gt_ahead.mp4.master.wav";
        const auto jsA  = workDir / L"case15a_gt_ahead.mp4.audio.json";
        ms->currentWorldDt = 1.0 / 60.0;

        const std::string stA = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidA) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"engine_capture_options\":{\"fixed_fps\":60},"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
            "\"audio_suppress_speakers\":true}");
        if (!Contains(stA, "\"ok\":true") || !Contains(stA, "\"state\":\"starting\"")) {
            std::fprintf(stderr, "[Case 15A] Expected starting state, got: %s\n", stA.c_str());
            cleanupAll();
            return 14;
        }

        // Verify WASAPI actively drains through silenced pass-through during `Starting` (0 speaker leak!)
        Sleep(15);
        const uint64_t cur0 = mixer.sampleCursor.load(std::memory_order_acquire);
        const uint64_t nz0  = mixer.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);
        const uint64_t sil0 = mixer.client->RenderClient()->m_hwSilentFrames.load(std::memory_order_acquire);
        Sleep(45);
        const uint64_t cur1 = mixer.sampleCursor.load(std::memory_order_acquire);
        const uint64_t nz1  = mixer.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);
        const uint64_t sil1 = mixer.client->RenderClient()->m_hwSilentFrames.load(std::memory_order_acquire);
        if (cur1 <= cur0 || nz1 != nz0 || sil1 <= sil0) {
            std::fprintf(stderr, "[Case 15A] Starting pass-through drain/silence invariant failed! cur=%llu->%llu nz=%llu->%llu sil=%llu->%llu\n",
                         static_cast<unsigned long long>(cur0), static_cast<unsigned long long>(cur1),
                         static_cast<unsigned long long>(nz0), static_cast<unsigned long long>(nz1),
                         static_cast<unsigned long long>(sil0), static_cast<unsigned long long>(sil1));
            cleanupAll();
            return 15;
        }

        // Silence pre-start audio before Verify transitions `Starting -> Recording`
        mixer.amp.store(0.0f, std::memory_order_release);
        Sleep(25);
        auto waitNotStarting = [&](uint32_t maxMs = 5000u) -> std::string {
            const uint64_t dl = GetTickCount64() + maxMs;
            std::string s = CmdJson(hMod, R"({"op":"status"})");
            while (Contains(s, "\"state\":\"starting\"") && GetTickCount64() < dl) {
                Sleep(5);
                s = CmdJson(hMod, R"({"op":"status"})");
            }
            return s;
        };
        exp.pumpEngineTick(1.0f / 60.0f); // Apply
        exp.pumpEngineTick(1.0f / 60.0f); // Verify -> ApplyEngineAckInternal -> off-GT prewarm -> Recording (F-P2-05)
        const std::string stRecA = waitNotStarting(5000u);
        if (!Contains(stRecA, "\"state\":\"recording\"")) {
            std::fprintf(stderr, "[Case 15A] Did not enter recording after Apply+Verify: %s\n", stRecA.c_str());
            cleanupAll();
            return 16;
        }

        // Simulate 4K 100% GPU saturation: GT advances 4 ticks BEFORE Frame 0 Present!
        for (int k = 0; k < 4; ++k) exp.pumpEngineTick(1.0f / 60.0f);
        for (uint32_t f = 0; f < 12; ++f) {
            if (f == 5) mixer.amp.store(0.40f, std::memory_order_release);
            if (f > 0) exp.pumpEngineTick(1.0f / 60.0f);
            d3d.PresentFrame(100 + f);
        }

        const std::string finA = SendRpcSyncWithTicksLong(exp, hMod, R"({"op":"stop","timeout_ms":15000})");
        const std::string sideA = ReadWholeText(jsA);
        std::vector<float> pcmA;
        uint64_t framesA = 0;
        const bool okWavA = ParseSimpleFloat32StereoWav(wavA, pcmA, framesA);
        const float headPeakA = okWavA ? MaxAbsStereoWindow(pcmA, 0, 3600) : 1.0f;
        const float bodyPeakA = okWavA ? MaxAbsStereoWindow(pcmA, 4800, 9600) : 0.0f;

        if (!Contains(finA, "\"state\":\"completed\"") ||
            !Contains(finA, "\"host_restored\":true") ||
            !Contains(finA, "\"tier\":\"tier1_verified_deterministic\"") ||
            !Contains(sideA, "\"tick_delta_mismatches\":0") ||
            Contains(sideA, "\"first_tick_mismatch\"") ||
            ms->bUseFixedFrameRate ||
            !okWavA || framesA != 12ull * 800ull ||
            headPeakA > 1e-6f || bodyPeakA < 0.20f)
        {
            std::fprintf(stderr, "[Case 15A] FAIL: frames=%llu head=%.6f body=%.4f fixed=%d fin=%s side=%s\n",
                         static_cast<unsigned long long>(framesA), headPeakA, bodyPeakA,
                         ms->bUseFixedFrameRate ? 1 : 0, finA.c_str(), sideA.c_str());
            cleanupAll();
            return 17;
        }
    }

    // --- 15B: Real GT Starting failure (`world_delta_seconds_mismatch`) restores speakers + clean same-PID retry with Frame-0 presentRejected ---
    {
        mixer.amp.store(0.50f, std::memory_order_release);
        ms->currentWorldDt = 1.0 / 23.0; // Force GT Verify failure -> ApplyEngineAckInternal(applied=false)!
        const auto vidFail = workDir / L"case15b_fail.mp4";
        const std::string stFail = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidFail) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"engine_capture_options\":{\"fixed_fps\":60},"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
            "\"audio_suppress_speakers\":true}");
        if (!Contains(stFail, "\"state\":\"starting\"")) {
            std::fprintf(stderr, "[Case 15B] Expected starting before GT Verify failure: %s\n", stFail.c_str());
            cleanupAll();
            return 18;
        }
        exp.pumpEngineTick(1.0f / 60.0f); // Apply
        exp.pumpEngineTick(1.0f / 60.0f); // Verify fails -> rollback!
        bool settledFail = false;
        std::string stAfterFail;
        for (int i = 0; i < 100; ++i) {
            exp.pumpEngineTick(1.0f / 60.0f);
            Sleep(10);
            stAfterFail = CmdJson(hMod, R"({"op":"status"})");
            if (!Contains(stAfterFail, "\"state\":\"starting\"") && !Contains(stAfterFail, "\"state\":\"draining\"")) {
                settledFail = true;
                break;
            }
        }
        const uint64_t nzBeforeRec = mixer.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);
        Sleep(45);
        const uint64_t nzAfterRec  = mixer.client->RenderClient()->m_hwNonZeroFrames.load(std::memory_order_acquire);
        if (!settledFail || Contains(stAfterFail, "\"state\":\"recording\"") || ms->bUseFixedFrameRate || nzAfterRec <= nzBeforeRec) {
            std::fprintf(stderr, "[Case 15B] Starting-failure speaker/engine restore failed! settled=%d fixed=%d nz=%llu->%llu st=%s\n",
                         settledFail ? 1 : 0, ms->bUseFixedFrameRate ? 1 : 0,
                         static_cast<unsigned long long>(nzBeforeRec), static_cast<unsigned long long>(nzAfterRec),
                         stAfterFail.c_str());
            cleanupAll();
            return 19;
        }

        // Immediate same-PID retry with valid dt + Frame-0 GT-ahead (+2) + Frame-0 `presentRejected` + same-tick retry!
        ms->currentWorldDt = 1.0 / 60.0;
        const auto vidB = workDir / L"case15b_retry.mp4";
        const auto wavB = workDir / L"case15b_retry.mp4.master.wav";
        const auto jsB  = workDir / L"case15b_retry.mp4.audio.json";
        const std::string stB = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidB) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"engine_capture_options\":{\"fixed_fps\":60},"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\","
            "\"audio_suppress_speakers\":true}");
        if (!Contains(stB, "\"state\":\"starting\"")) {
            std::fprintf(stderr, "[Case 15B] Retry start failed: %s\n", stB.c_str());
            cleanupAll();
            return 20;
        }
        Sleep(25);
        mixer.amp.store(0.0f, std::memory_order_release);
        Sleep(25);
        exp.pumpEngineTick(1.0f / 60.0f); // Apply
        exp.pumpEngineTick(1.0f / 60.0f); // Verify -> off-GT prewarm -> Recording
        {
            const uint64_t dl = GetTickCount64() + 5000u;
            while (Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"starting\"") && GetTickCount64() < dl) Sleep(5);
        }
        // GT advances 2 ticks -> Frame-0 rejected by DXGI -> retried cleanly on same tick!
        exp.pumpEngineTick(1.0f / 60.0f);
        exp.pumpEngineTick(1.0f / 60.0f);
        (void)d3d.PresentRejectedFrame(200);
        for (uint32_t f = 0; f < 10; ++f) {
            if (f == 3) mixer.amp.store(0.40f, std::memory_order_release);
            if (f > 0) exp.pumpEngineTick(1.0f / 60.0f);
            d3d.PresentFrame(201 + f);
        }
        const std::string finB  = SendRpcSyncWithTicksLong(exp, hMod, R"({"op":"stop","timeout_ms":15000})");
        const std::string sideB = ReadWholeText(jsB);
        std::vector<float> pcmB;
        uint64_t framesB = 0;
        const bool okWavB = ParseSimpleFloat32StereoWav(wavB, pcmB, framesB);
        const float headPeakB = okWavB ? MaxAbsStereoWindow(pcmB, 0, 2000) : 1.0f;
        const float bodyPeakB = okWavB ? MaxAbsStereoWindow(pcmB, 3200, 8000) : 0.0f;
        if (!Contains(finB, "\"state\":\"completed\"") ||
            !Contains(finB, "\"host_restored\":true") ||
            !Contains(finB, "\"tier\":\"tier1_verified_deterministic\"") ||
            !Contains(finB, "\"dropped_frames\":0") ||
            !Contains(sideB, "\"tick_delta_mismatches\":0") ||
            Contains(sideB, "\"first_tick_mismatch\"") ||
            !okWavB || framesB != 10ull * 800ull ||
            headPeakB > 1e-6f || bodyPeakB < 0.20f)
        {
            std::fprintf(stderr, "[Case 15B] Retry FAIL: frames=%llu head=%.6f body=%.4f fin=%s side=%s\n",
                         static_cast<unsigned long long>(framesB), headPeakB, bodyPeakB, finB.c_str(), sideB.c_str());
            cleanupAll();
            return 21;
        }
    }

    // --- 15C: Mid-session real 2-tick coalescing on real Mock UE4SS GT -> `first_tick_mismatch` forensics ---
    {
        mixer.amp.store(0.30f, std::memory_order_release);
        ms->currentWorldDt = 1.0 / 60.0;
        const auto vidC = workDir / L"case15c_mid_coalesce.mp4";
        const auto jsC  = workDir / L"case15c_mid_coalesce.mp4.audio.json";
        const std::string stC = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidC) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"engine_capture_options\":{\"fixed_fps\":60},"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
        if (!Contains(stC, "\"state\":\"starting\"")) {
            std::fprintf(stderr, "[Case 15C] Start failed: %s\n", stC.c_str());
            cleanupAll();
            return 22;
        }
        exp.pumpEngineTick(1.0f / 60.0f);
        exp.pumpEngineTick(1.0f / 60.0f);
        {
            const uint64_t dl = GetTickCount64() + 5000u;
            while (Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"starting\"") && GetTickCount64() < dl) Sleep(5);
        }
        for (uint32_t f = 0; f < 8; ++f) {
            exp.pumpEngineTick(1.0f / 60.0f);
            if (f == 4) exp.pumpEngineTick(1.0f / 60.0f); // Real mid-session 2-tick coalesce at Frame 4!
            d3d.PresentFrame(300 + f);
        }
        const std::string finC  = SendRpcSyncWithTicksLong(exp, hMod, R"({"op":"stop","timeout_ms":15000})");
        const std::string sideC = ReadWholeText(jsC);
        if (!Contains(finC, "\"state\":\"completed\"") ||
            !Contains(finC, "\"host_restored\":true") ||
            !Contains(finC, "\"tier\":\"tier2_candidate_deterministic\"") ||
            !Contains(finC, "\"tier_reason\":\"multi_tick_coalesced_per_frame\"") ||
            !Contains(sideC, "\"tick_delta_mismatches\":1") ||
            !Contains(sideC, "\"first_tick_mismatch\":{") ||
            !Contains(sideC, "\"frame_index\":4") ||
            !Contains(sideC, "\"step_ordinal\":4") ||
            !Contains(sideC, "\"tick_delta\":2") ||
            !Contains(sideC, "\"stage\":\"mid_session\""))
        {
            std::fprintf(stderr, "[Case 15C] FAIL: mid-session coalescing diagnostics wrong! fin=%s side=%s\n",
                         finC.c_str(), sideC.c_str());
            cleanupAll();
            return 23;
        }
    }

    cleanupAll();
    if (ms->activeCallbackCount != 0) {
        std::fprintf(stderr, "[Case 15] Callback leak on uninstall: %d\n", ms->activeCallbackCount);
        return 24;
    }
    return 0;
}

bool TestCase15_GtAudioAnchorStartingDrainAndRollback(const std::filesystem::path& workDir) {
    std::printf("[TEST] Case 15: Real Mock UE4SS GT + D3D11 + WASAPI Starting silent drain, GT-ahead Frame-0 anchor, failure speaker recovery & mid-session coalescing forensics\n");
    wchar_t selfPath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
    std::wstring cmd = std::wstring(L"\"") + selfPath + L"\" --case15-gt-audio-child \"" +
                       (workDir / L"case15_gt_audio_child").wstring() + L"\"";
    std::string diag;
    const int childRc = RunHiddenProcess(cmd, 60000, &diag);
    CHECK(childRc == 0, ("Case 15 child failed! rc=" + std::to_string(childRc) + " diag=" + diag).c_str());
    std::printf("[PASS] Case 15: Starting pass-through silent drain, GT-ahead Frame-0 anchor, failure speaker recovery, Frame-0 presentRejected retry & mid-session first_tick_mismatch passed\n");
    return true;
}

int RunCase16GtRhiSyncChildMode(
    const std::filesystem::path& binDir,
    const std::filesystem::path& mainDll,
    const std::filesystem::path& workDir)
{
    std::filesystem::create_directories(workDir);
    auto qpcUsNow = []() -> uint64_t {
        LARGE_INTEGER freq{}, cnt{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&cnt);
        return static_cast<uint64_t>((cnt.QuadPart * 1000000LL) / (freq.QuadPart ? freq.QuadPart : 1LL));
    };

    MockHostBindings exp;
    if (!exp.Load(binDir / L"mock_ue4ss_exp.dll")) {
        std::fprintf(stderr, "[Case 16] Failed to load mock_ue4ss_exp.dll\n");
        return 10;
    }
    exp.resetState();
    auto* ms = exp.getState();
    ms->bUseFixedFrameRate = false;
    ms->fixedFrameRate     = 37.0f;
    ms->currentWorldDt     = 1.0 / 60.0;
    exp.setCvar(L"r.OneFrameThreadLag", 1.0, true);
    exp.setCvar(L"r.GTSyncType", 0.0, true);
    exp.setCvar(L"t.IdleWhenNotForeground", 1.0, true);
    exp.setCvar(L"t.UnfocusedFrameRateLimit", 30.0, true);
    exp.setCvar(L"r.VSync", 1.0, true);
    exp.setCvar(L"t.MaxFPS", 120.0, true);
    exp.setCvar(L"r.ScreenPercentage", 100.0, true);
    exp.setCvar(L"r.MaterialQualityLevel", 2.0, true);
    exp.setCvar(L"r.SkeletalMeshLODBias", 1.0, true);

    void* mod = exp.loadAndStartMod(mainDll.c_str());
    if (!mod) {
        std::fprintf(stderr, "[Case 16] loadAndStartMod failed\n");
        return 11;
    }
    exp.fireUnrealInit(mod);
    HMODULE hMod = exp.getModHandle();
    exp.pumpEngineTick(1.0f / 60.0f);

    using PFN_Shutdown = void(__cdecl*)();
    using PFN_QuarCnt  = uint32_t(__cdecl*)();
    auto fnShutdown = reinterpret_cast<PFN_Shutdown>(GetProcAddress(hMod, "uecap_shutdown"));
    auto fnQuarCnt  = reinterpret_cast<PFN_QuarCnt>(GetProcAddress(hMod, "uecap_get_quarantined_runtime_count_for_test"));
    if (!fnShutdown || !fnQuarCnt) {
        std::fprintf(stderr, "[Case 16] Missing shutdown/quarantine exports\n");
        exp.uninstallMod(mod);
        return 12;
    }

    Gt15HiddenD3D11Host d3d;
    if (!d3d.Init()) {
        std::fprintf(stderr, "[Case 16] HiddenD3D11Host Init failed\n");
        exp.uninstallMod(mod);
        return 13;
    }
    d3d.PresentFrame(0);
    d3d.PresentFrame(1);

    Gt15SynthMixer mixer;
    if (!mixer.Start(hMod)) {
        std::fprintf(stderr, "[Case 16] SynthMixer Start failed\n");
        d3d.Destroy();
        exp.uninstallMod(mod);
        return 14;
    }
    mixer.amp.store(0.25f, std::memory_order_release);
    Sleep(25);

    auto cleanupAll = [&]() {
        mixer.Stop();
        d3d.Destroy();
        if (mod) {
            exp.uninstallMod(mod);
            mod = nullptr;
        }
    };

    auto waitRec16 = [&](uint32_t maxMs = 5000u) {
        const uint64_t dl = GetTickCount64() + maxMs;
        while (Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"starting\"") && GetTickCount64() < dl) Sleep(5);
    };

    // --- 16A: Layer 2 CVar Protection (`r.GTSyncType=1`, `t.IdleWhenNotForeground=0`, caller override, profile, & LIFO restore) ---
    {
        // 16A-1: Deterministic audio auto-applies `r.OneFrameThreadLag=0`, `r.GTSyncType=1`, `t.IdleWhenNotForeground=0` and restores LIFO!
        const auto vidA1 = workDir / L"case16a1_det_cvars.mp4";
        const std::string stA1 = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidA1) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"engine_capture_options\":{\"fixed_fps\":60},"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
        if (!Contains(stA1, "\"state\":\"starting\"")) {
            std::fprintf(stderr, "[Case 16A-1] Start failed: %s\n", stA1.c_str());
            cleanupAll();
            return 15;
        }
        exp.pumpEngineTick(1.0f / 60.0f);
        exp.pumpEngineTick(1.0f / 60.0f);
        waitRec16();
        if (std::fabs(exp.CvarOr(L"r.OneFrameThreadLag") - 0.0) > 0.01 ||
            std::fabs(exp.CvarOr(L"r.GTSyncType") - 1.0) > 0.01 ||
            std::fabs(exp.CvarOr(L"t.IdleWhenNotForeground") - 0.0) > 0.01)
        {
            std::fprintf(stderr, "[Case 16A-1] Layer 2 CVars not applied during recording! lag=%.2f sync=%.2f idle=%.2f\n",
                         exp.CvarOr(L"r.OneFrameThreadLag"), exp.CvarOr(L"r.GTSyncType"), exp.CvarOr(L"t.IdleWhenNotForeground"));
            cleanupAll();
            return 16;
        }
        for (uint32_t f = 0; f < 4; ++f) {
            exp.pumpEngineTick(1.0f / 60.0f);
            d3d.PresentFrame(10 + f);
        }
        const std::string finA1 = SendRpcSyncWithTicksLong(exp, hMod, R"({"op":"stop","timeout_ms":15000})");
        if (!Contains(finA1, "\"state\":\"completed\"") ||
            !Contains(finA1, "\"host_restored\":true") ||
            std::fabs(exp.CvarOr(L"r.OneFrameThreadLag") - 1.0) > 0.01 ||
            std::fabs(exp.CvarOr(L"r.GTSyncType") - 0.0) > 0.01 ||
            std::fabs(exp.CvarOr(L"t.IdleWhenNotForeground") - 1.0) > 0.01)
        {
            std::fprintf(stderr, "[Case 16A-1] Layer 2 CVars not restored on stop! lag=%.2f sync=%.2f idle=%.2f fin=%s\n",
                         exp.CvarOr(L"r.OneFrameThreadLag"), exp.CvarOr(L"r.GTSyncType"), exp.CvarOr(L"t.IdleWhenNotForeground"), finA1.c_str());
            cleanupAll();
            return 17;
        }

        // 16A-2: Caller explicit `r.GTSyncType` / `t.IdleWhenNotForeground` respected & restored!
        const auto vidA2 = workDir / L"case16a2_caller_override.mp4";
        const std::string stA2 = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidA2) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"engine_capture_options\":{\"fixed_fps\":60,\"cvars\":{\"r.GTSyncType\":2,\"t.IdleWhenNotForeground\":1}},"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
        if (!Contains(stA2, "\"state\":\"starting\"")) {
            std::fprintf(stderr, "[Case 16A-2] Start failed: %s\n", stA2.c_str());
            cleanupAll();
            return 18;
        }
        exp.pumpEngineTick(1.0f / 60.0f);
        exp.pumpEngineTick(1.0f / 60.0f);
        waitRec16();
        if (std::fabs(exp.CvarOr(L"r.GTSyncType") - 2.0) > 0.01 ||
            std::fabs(exp.CvarOr(L"t.IdleWhenNotForeground") - 1.0) > 0.01)
        {
            std::fprintf(stderr, "[Case 16A-2] Caller override ignored! sync=%.2f idle=%.2f\n",
                         exp.CvarOr(L"r.GTSyncType"), exp.CvarOr(L"t.IdleWhenNotForeground"));
            cleanupAll();
            return 19;
        }
        for (uint32_t f = 0; f < 4; ++f) {
            exp.pumpEngineTick(1.0f / 60.0f);
            d3d.PresentFrame(20 + f);
        }
        const std::string finA2 = SendRpcSyncWithTicksLong(exp, hMod, R"({"op":"stop","timeout_ms":15000})");
        if (!Contains(finA2, "\"state\":\"completed\"") ||
            !Contains(finA2, "\"host_restored\":true") ||
            std::fabs(exp.CvarOr(L"r.GTSyncType") - 0.0) > 0.01 ||
            std::fabs(exp.CvarOr(L"t.IdleWhenNotForeground") - 1.0) > 0.01)
        {
            std::fprintf(stderr, "[Case 16A-2] Caller override restore failed! sync=%.2f idle=%.2f fin=%s\n",
                         exp.CvarOr(L"r.GTSyncType"), exp.CvarOr(L"t.IdleWhenNotForeground"), finA2.c_str());
            cleanupAll();
            return 20;
        }

        // 16A-3: `opts.hasProfile` (video-only) also disables `t.IdleWhenNotForeground` and restores LIFO!
        const auto vidA3 = workDir / L"case16a3_profile_idle.mp4";
        const std::string stA3 = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidA3) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"encoder\":\"software\",\"zero_copy\":false,"
            "\"engine_capture_options\":{\"profile\":\"balanced_hq\",\"fixed_fps\":60,\"super_realtime\":\"off\"},"
            "\"capture_audio\":false}");
        if (!Contains(stA3, "\"state\":\"starting\"")) {
            std::fprintf(stderr, "[Case 16A-3] Start failed: %s\n", stA3.c_str());
            cleanupAll();
            return 21;
        }
        exp.pumpEngineTick(1.0f / 60.0f);
        exp.pumpEngineTick(1.0f / 60.0f);
        waitRec16();
        if (std::fabs(exp.CvarOr(L"t.UnfocusedFrameRateLimit") - 0.0) > 0.01 ||
            std::fabs(exp.CvarOr(L"t.IdleWhenNotForeground") - 0.0) > 0.01)
        {
            std::fprintf(stderr, "[Case 16A-3] Profile idle CVar not applied! unfocus=%.2f idle=%.2f\n",
                         exp.CvarOr(L"t.UnfocusedFrameRateLimit"), exp.CvarOr(L"t.IdleWhenNotForeground"));
            cleanupAll();
            return 22;
        }
        for (uint32_t f = 0; f < 4; ++f) {
            exp.pumpEngineTick(1.0f / 60.0f);
            d3d.PresentFrame(30 + f);
        }
        const std::string finA3 = SendRpcSyncWithTicksLong(exp, hMod, R"({"op":"stop","timeout_ms":15000})");
        if (!Contains(finA3, "\"state\":\"completed\"") ||
            !Contains(finA3, "\"host_restored\":true") ||
            std::fabs(exp.CvarOr(L"t.UnfocusedFrameRateLimit") - 30.0) > 0.01 ||
            std::fabs(exp.CvarOr(L"t.IdleWhenNotForeground") - 1.0) > 0.01)
        {
            std::fprintf(stderr, "[Case 16A-3] Profile idle CVar not restored! unfocus=%.2f idle=%.2f fin=%s\n",
                         exp.CvarOr(L"t.UnfocusedFrameRateLimit"), exp.CvarOr(L"t.IdleWhenNotForeground"), finA3.c_str());
            cleanupAll();
            return 23;
        }
    }

    // --- 16B: Real Mock UE4SS Level-2 Cross-Thread GT<->RHI Lag (200 frames, 5-45ms) & Real Present-less Tick ---
    {
        // 16B-1: 200-frame cross-thread RHI lag on real Mock UE4SS GT callback!
        constexpr uint32_t kLagFrames = 200u;
        const auto vidB1 = workDir / L"case16b1_gt_rhi_lag_200f.mp4";
        const auto wavB1 = workDir / L"case16b1_gt_rhi_lag_200f.mp4.master.wav";
        const auto jsB1  = workDir / L"case16b1_gt_rhi_lag_200f.mp4.audio.json";
        const std::string stB1 = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidB1) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"strict_no_drop\":true,"
            "\"encoder\":\"software\",\"zero_copy\":false,"
            "\"engine_capture_options\":{\"fixed_fps\":60},"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier1\"}");
        if (!Contains(stB1, "\"state\":\"starting\"")) {
            std::fprintf(stderr, "[Case 16B-1] Start failed: %s\n", stB1.c_str());
            cleanupAll();
            return 24;
        }

        std::mutex qMu;
        std::condition_variable qCv;
        uint32_t gtQueued = 0;
        uint32_t rhiDone  = 0;
        std::atomic<bool> gtReadyRecording{ false };

        std::thread gtThread([&]() {
            exp.pumpEngineTick(1.0f / 60.0f); // Apply
            exp.pumpEngineTick(1.0f / 60.0f); // Verify -> Recording
            waitRec16();
            gtReadyRecording.store(true, std::memory_order_release);
            qCv.notify_all();
            for (uint32_t f = 0; f < kLagFrames; ++f) {
                exp.pumpEngineTick(1.0f / 60.0f);
                {
                    std::lock_guard lk(qMu);
                    gtQueued = f + 1;
                }
                qCv.notify_all();
                if (f == 0) {
                    std::unique_lock lk(qMu);
                    qCv.wait(lk, [&]() { return rhiDone >= 1u; });
                }
            }
        });

        for (uint32_t f = 0; f < kLagFrames; ++f) {
            {
                std::unique_lock lk(qMu);
                qCv.wait(lk, [&]() { return gtReadyRecording.load(std::memory_order_acquire) && gtQueued > f; });
            }
            if (f >= 1u) {
                if (f % 10u == 0u)      Sleep(45);
                else if (f % 5u == 2u)  Sleep(15);
                else if (f % 3u == 1u)  Sleep(5);
            }
            d3d.PresentFrame(100 + f);
            {
                std::lock_guard lk(qMu);
                rhiDone = f + 1;
            }
            qCv.notify_all();
        }
        gtThread.join();

        const std::string finB1  = SendRpcSyncWithTicksLong(exp, hMod, R"({"op":"stop","timeout_ms":30000})");
        const std::string sideB1 = ReadWholeText(jsB1);
        std::vector<float> pcmB1;
        uint64_t framesB1 = 0;
        const bool okWavB1 = ParseSimpleFloat32StereoWav(wavB1, pcmB1, framesB1);
        const uint64_t waitsB1 = ExtractU64Field(finB1, "gt_rhi_sync_waits");
        const uint64_t toB1    = ExtractU64Field(finB1, "gt_rhi_sync_wait_timeouts");
        const uint64_t sWaits  = ExtractU64Field(sideB1, "gt_rhi_sync_waits");
        const uint64_t sTo     = ExtractU64Field(sideB1, "gt_rhi_sync_wait_timeouts");
        if (!Contains(finB1, "\"state\":\"completed\"") ||
            !Contains(finB1, "\"host_restored\":true") ||
            !Contains(finB1, "\"encoded_frames\":200") ||
            !Contains(finB1, "\"dropped_frames\":0") ||
            !Contains(finB1, "\"tier\":\"tier1_verified_deterministic\"") ||
            !Contains(sideB1, "\"tick_delta_mismatches\":0") ||
            Contains(sideB1, "\"first_tick_mismatch\"") ||
            waitsB1 == 0 || sWaits != waitsB1 || toB1 != 0 || sTo != 0 ||
            !okWavB1 || framesB1 != static_cast<uint64_t>(kLagFrames) * 800ull)
        {
            std::fprintf(stderr, "[Case 16B-1] FAIL: waits=(%llu,%llu) to=(%llu,%llu) wavFrames=%llu fin=%s side=%s\n",
                         static_cast<unsigned long long>(waitsB1), static_cast<unsigned long long>(sWaits),
                         static_cast<unsigned long long>(toB1), static_cast<unsigned long long>(sTo),
                         static_cast<unsigned long long>(framesB1), finB1.c_str(), sideB1.c_str());
            cleanupAll();
            return 25;
        }

        // 16B-2: Real Mock UE4SS Level-2 Present-less Tick -> bounded <400ms timeout, timeouts==1, mid_session tick_delta==2!
        const auto vidB2 = workDir / L"case16b2_presentless_tick.mp4";
        const auto jsB2  = workDir / L"case16b2_presentless_tick.mp4.audio.json";
        const std::string stB2 = CmdJson(hMod,
            "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidB2) +
            "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":600,"
            "\"encoder\":\"software\",\"zero_copy\":false,"
            "\"engine_capture_options\":{\"fixed_fps\":60},"
            "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
        if (!Contains(stB2, "\"state\":\"starting\"")) {
            std::fprintf(stderr, "[Case 16B-2] Start failed: %s\n", stB2.c_str());
            cleanupAll();
            return 26;
        }

        int stageB2 = 0;
        uint64_t plWaitUs = 0;
        std::thread gtThreadB2([&]() {
            exp.pumpEngineTick(1.0f / 60.0f);
            exp.pumpEngineTick(1.0f / 60.0f);
            waitRec16();
            for (uint32_t f = 0; f < 8; ++f) {
                {
                    std::unique_lock lk(qMu);
                    qCv.wait(lk, [&]() { return stageB2 == static_cast<int>(f * 2); });
                }
                exp.pumpEngineTick(1.0f / 60.0f);
                if (f == 4) {
                    const uint64_t t0 = qpcUsNow();
                    exp.pumpEngineTick(1.0f / 60.0f);
                    plWaitUs = qpcUsNow() - t0;
                }
                {
                    std::lock_guard lk(qMu);
                    stageB2 = static_cast<int>(f * 2 + 1);
                }
                qCv.notify_all();
            }
        });

        for (uint32_t f = 0; f < 8; ++f) {
            {
                std::unique_lock lk(qMu);
                qCv.wait(lk, [&]() { return stageB2 == static_cast<int>(f * 2 + 1); });
            }
            d3d.PresentFrame(400 + f);
            {
                std::lock_guard lk(qMu);
                stageB2 = static_cast<int>(f * 2 + 2);
            }
            qCv.notify_all();
        }
        gtThreadB2.join();

        const std::string finB2  = SendRpcSyncWithTicksLong(exp, hMod, R"({"op":"stop","timeout_ms":15000})");
        const std::string sideB2 = ReadWholeText(jsB2);
        const double plWaitMs = static_cast<double>(plWaitUs) / 1000.0;
        if (plWaitMs < 240.0 || plWaitMs >= 400.0 ||
            !Contains(finB2, "\"state\":\"completed\"") ||
            !Contains(finB2, "\"host_restored\":true") ||
            !Contains(finB2, "\"tier\":\"tier2_candidate_deterministic\"") ||
            !Contains(finB2, "\"tier_reason\":\"multi_tick_coalesced_per_frame\"") ||
            ExtractU64Field(finB2, "gt_rhi_sync_wait_timeouts") != 1 ||
            ExtractU64Field(sideB2, "gt_rhi_sync_wait_timeouts") != 1 ||
            !Contains(sideB2, "\"tick_delta_mismatches\":1") ||
            !Contains(sideB2, "\"frame_index\":4") ||
            !Contains(sideB2, "\"tick_delta\":2") ||
            !Contains(sideB2, "\"stage\":\"mid_session\""))
        {
            std::fprintf(stderr, "[Case 16B-2] FAIL: waitMs=%.2f fin=%s side=%s\n",
                         plWaitMs, finB2.c_str(), sideB2.c_str());
            cleanupAll();
            return 27;
        }
    }

    // --- 16C: Concurrent `stop`, `uninstallMod`, and direct `uecap_shutdown()` wake GT blocked in `NotifyGameTick()` in < 30 ms ---
    {
        // 16C-1: Concurrent `stop` while GT is blocked in `NotifyGameTick()` (350 ms budget)
        {
            const auto vidC1 = workDir / L"case16c1_concurrent_stop.mp4";
            const std::string stC1 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidC1) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":1500,"
                "\"encoder\":\"software\",\"zero_copy\":false,"
                "\"engine_capture_options\":{\"fixed_fps\":60},"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
            if (!Contains(stC1, "\"state\":\"starting\"")) {
                std::fprintf(stderr, "[Case 16C-1] Start failed: %s\n", stC1.c_str());
                cleanupAll();
                return 28;
            }
            std::mutex qMu;
            std::condition_variable qCv;
            int stage = 0;
            std::atomic<bool> enteredBlock{ false };
            std::atomic<bool> exitedBlock{ false };
            std::atomic<uint64_t> exitUs{ 0 };
            std::atomic<bool> keepPumping{ true };

            std::thread gtThread([&]() {
                exp.pumpEngineTick(1.0f / 60.0f);
                exp.pumpEngineTick(1.0f / 60.0f);
                waitRec16();
                for (int f = 0; f < 3; ++f) {
                    {
                        std::unique_lock lk(qMu);
                        qCv.wait(lk, [&]() { return stage == f * 2; });
                    }
                    exp.pumpEngineTick(1.0f / 60.0f);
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
                exp.pumpEngineTick(1.0f / 60.0f); // Unhandled tick
                enteredBlock.store(true, std::memory_order_release);
                exp.pumpEngineTick(1.0f / 60.0f); // Blocks in NotifyGameTick (350ms budget)!
                exitUs.store(qpcUsNow(), std::memory_order_release);
                exitedBlock.store(true, std::memory_order_release);
                while (keepPumping.load(std::memory_order_acquire)) {
                    exp.pumpEngineTick(1.0f / 60.0f);
                    Sleep(2);
                }
            });

            for (int f = 0; f < 3; ++f) {
                {
                    std::unique_lock lk(qMu);
                    qCv.wait(lk, [&]() { return stage == f * 2 + 1; });
                }
                d3d.PresentFrame(500 + f);
                {
                    std::lock_guard lk(qMu);
                    stage = f * 2 + 2;
                }
                qCv.notify_all();
            }
            const uint64_t tWait0 = GetTickCount64();
            while (!enteredBlock.load(std::memory_order_acquire) && GetTickCount64() - tWait0 < 1000ull) Sleep(1);
            Sleep(20);
            const bool blockedBefore = !exitedBlock.load(std::memory_order_acquire);
            const uint64_t stopStartUs = qpcUsNow();
            const std::string finC1 = CmdJson(hMod, R"({"op":"stop","timeout_ms":15000})");
            keepPumping.store(false, std::memory_order_release);
            gtThread.join();

            const uint64_t gtDoneUs = exitUs.load(std::memory_order_acquire);
            const double wakeMs = (gtDoneUs >= stopStartUs) ? (static_cast<double>(gtDoneUs - stopStartUs) / 1000.0) : 0.0;
            if (!blockedBefore || wakeMs >= 30.0 ||
                ExtractU64Field(finC1, "gt_rhi_sync_wait_timeouts") != 0 ||
                !Contains(finC1, "\"state\":\"completed\"") ||
                !Contains(finC1, "\"host_restored\":true"))
            {
                std::fprintf(stderr, "[Case 16C-1] FAIL: blocked=%d wakeMs=%.2f fin=%s\n",
                             blockedBefore ? 1 : 0, wakeMs, finC1.c_str());
                cleanupAll();
                return 29;
            }
        }

        // 16C-2: Concurrent `uninstallMod` while GT is blocked in `NotifyGameTick()` -> < 30 ms wake, 0 leaks, 0 quarantine, CVars restored!
        {
            const auto vidC2 = workDir / L"case16c2_concurrent_uninstall.mp4";
            const std::string stC2 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidC2) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":1500,"
                "\"encoder\":\"software\",\"zero_copy\":false,"
                "\"engine_capture_options\":{\"fixed_fps\":60},"
                "\"capture_audio\":true,\"audio_mode\":\"deterministic\",\"audio_max_tier\":\"tier2\"}");
            if (!Contains(stC2, "\"state\":\"starting\"")) {
                std::fprintf(stderr, "[Case 16C-2] Start failed: %s\n", stC2.c_str());
                cleanupAll();
                return 30;
            }
            std::mutex qMu;
            std::condition_variable qCv;
            int stage = 0;
            std::atomic<bool> enteredBlock{ false };
            std::atomic<bool> exitedBlock{ false };
            std::atomic<uint64_t> exitUs{ 0 };
            std::atomic<bool> keepPumping{ true };

            std::thread gtThread([&]() {
                exp.pumpEngineTick(1.0f / 60.0f);
                exp.pumpEngineTick(1.0f / 60.0f);
                waitRec16();
                for (int f = 0; f < 3; ++f) {
                    {
                        std::unique_lock lk(qMu);
                        qCv.wait(lk, [&]() { return stage == f * 2; });
                    }
                    exp.pumpEngineTick(1.0f / 60.0f);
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
                exp.pumpEngineTick(1.0f / 60.0f);
                enteredBlock.store(true, std::memory_order_release);
                exp.pumpEngineTick(1.0f / 60.0f);
                exitUs.store(qpcUsNow(), std::memory_order_release);
                exitedBlock.store(true, std::memory_order_release);
                while (keepPumping.load(std::memory_order_acquire)) {
                    exp.pumpEngineTick(1.0f / 60.0f);
                    Sleep(2);
                }
            });

            for (int f = 0; f < 3; ++f) {
                {
                    std::unique_lock lk(qMu);
                    qCv.wait(lk, [&]() { return stage == f * 2 + 1; });
                }
                d3d.PresentFrame(550 + f);
                {
                    std::lock_guard lk(qMu);
                    stage = f * 2 + 2;
                }
                qCv.notify_all();
            }
            const uint64_t tWait0 = GetTickCount64();
            while (!enteredBlock.load(std::memory_order_acquire) && GetTickCount64() - tWait0 < 1000ull) Sleep(1);
            Sleep(20);
            const bool blockedBefore = !exitedBlock.load(std::memory_order_acquire);
            const uint64_t uninstStartUs = qpcUsNow();
            exp.uninstallMod(mod);
            mod = nullptr;
            keepPumping.store(false, std::memory_order_release);
            gtThread.join();

            const uint64_t gtDoneUs = exitUs.load(std::memory_order_acquire);
            const double wakeMs = (gtDoneUs >= uninstStartUs) ? (static_cast<double>(gtDoneUs - uninstStartUs) / 1000.0) : 0.0;
            if (!blockedBefore || wakeMs >= 30.0 ||
                ms->activeCallbackCount != 0 ||
                fnQuarCnt() != 0 ||
                std::fabs(exp.CvarOr(L"r.GTSyncType") - 0.0) > 0.01 ||
                std::fabs(exp.CvarOr(L"t.IdleWhenNotForeground") - 1.0) > 0.01)
            {
                std::fprintf(stderr, "[Case 16C-2] FAIL: blocked=%d wakeMs=%.2f activeCb=%d quar=%u sync=%.2f idle=%.2f\n",
                             blockedBefore ? 1 : 0, wakeMs, ms->activeCallbackCount, fnQuarCnt(),
                             exp.CvarOr(L"r.GTSyncType"), exp.CvarOr(L"t.IdleWhenNotForeground"));
                cleanupAll();
                return 31;
            }
        }

        // 16C-3: Reload mod after uninstall (`m_bridgeSealingAtomic` cleared!), then concurrent direct `uecap_shutdown()`
        //        while a single-shot GT thread is blocked in `NotifyGameTick()` -> < 30 ms wake, 0 quarantined, 0 active callbacks!
        {
            mod = exp.loadAndStartMod(mainDll.c_str());
            if (!mod) {
                std::fprintf(stderr, "[Case 16C-3] Hot-reload loadAndStartMod failed\n");
                cleanupAll();
                return 32;
            }
            exp.fireUnrealInit(mod);
            exp.pumpEngineTick(1.0f / 60.0f);

            const auto vidC3 = workDir / L"case16c3_concurrent_direct_shutdown.mp4";
            const std::string stC3 = CmdJson(hMod,
                "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(vidC3) +
                "\",\"fps\":60,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":1500,"
                "\"encoder\":\"software\",\"zero_copy\":false,\"source_color_space\":\"sdr\","
                "\"capture_audio\":false}");
            if (!Contains(stC3, "\"state\":\"recording\"")) {
                std::fprintf(stderr, "[Case 16C-3] Expected immediate recording state: %s\n", stC3.c_str());
                cleanupAll();
                return 33;
            }
            std::mutex qMu;
            std::condition_variable qCv;
            int stage = 0;
            std::atomic<bool> enteredBlock{ false };
            std::atomic<bool> exitedBlock{ false };
            std::atomic<uint64_t> exitUs{ 0 };

            std::thread gtThread([&]() {
                for (int f = 0; f < 3; ++f) {
                    {
                        std::unique_lock lk(qMu);
                        qCv.wait(lk, [&]() { return stage == f * 2; });
                    }
                    exp.pumpEngineTick(1.0f / 60.0f);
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
                exp.pumpEngineTick(1.0f / 60.0f);
                enteredBlock.store(true, std::memory_order_release);
                exp.pumpEngineTick(1.0f / 60.0f); // Single-shot blocked GT call!
                exitUs.store(qpcUsNow(), std::memory_order_release);
                exitedBlock.store(true, std::memory_order_release);
            });

            for (int f = 0; f < 3; ++f) {
                {
                    std::unique_lock lk(qMu);
                    qCv.wait(lk, [&]() { return stage == f * 2 + 1; });
                }
                d3d.PresentFrame(600 + f);
                {
                    std::lock_guard lk(qMu);
                    stage = f * 2 + 2;
                }
                qCv.notify_all();
            }
            const uint64_t tWait0 = GetTickCount64();
            while (!enteredBlock.load(std::memory_order_acquire) && GetTickCount64() - tWait0 < 1000ull) Sleep(1);
            Sleep(20);
            const bool blockedBefore = !exitedBlock.load(std::memory_order_acquire);
            const uint64_t sdStartUs = qpcUsNow();
            fnShutdown();
            gtThread.join();

            const uint64_t gtDoneUs = exitUs.load(std::memory_order_acquire);
            const double wakeMs = (gtDoneUs >= sdStartUs) ? (static_cast<double>(gtDoneUs - sdStartUs) / 1000.0) : 0.0;
            if (!blockedBefore || wakeMs >= 30.0 ||
                ms->activeCallbackCount != 0 ||
                fnQuarCnt() != 0)
            {
                std::fprintf(stderr, "[Case 16C-3] FAIL: blocked=%d wakeMs=%.2f activeCb=%d quar=%u\n",
                             blockedBefore ? 1 : 0, wakeMs, ms->activeCallbackCount, fnQuarCnt());
                cleanupAll();
                return 34;
            }
        }
    }

    cleanupAll();
    if (ms->activeCallbackCount != 0 || fnQuarCnt() != 0) {
        std::fprintf(stderr, "[Case 16] Callback/quarantine leak at exit: cb=%d quar=%u\n",
                     ms->activeCallbackCount, fnQuarCnt());
        return 35;
    }
    return 0;
}

bool TestCase16_GtRhiSyncCvarsAndConcurrentShutdown(const std::filesystem::path& workDir) {
    std::printf("[TEST] Case 16: Real Mock UE4SS Level-2 Layer-2 CVars (r.GTSyncType/t.IdleWhenNotForeground), 200f cross-thread GT<->RHI lag, real Present-less Tick & <30ms concurrent stop/uninstall/direct-shutdown wakeup\n");
    wchar_t selfPath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
    std::wstring cmd = std::wstring(L"\"") + selfPath + L"\" --case16-gt-rhi-sync-child \"" +
                       (workDir / L"case16_gt_rhi_sync_child").wstring() + L"\"";
    std::string diag;
    const int childRc = RunHiddenProcess(cmd, 90000, &diag);
    CHECK(childRc == 0, ("Case 16 child failed! rc=" + std::to_string(childRc) + " diag=" + diag).c_str());
    std::printf("[PASS] Case 16: Layer-2 CVars + LIFO restore, 200f cross-thread GT<->RHI sync, Present-less Tick timeout & <30ms stop/uninstall/direct-shutdown wakeup passed\n");
    return true;
}

bool TestCase17_StaticFindCacheAndIdleGtFastPath(const std::filesystem::path& binDir, const std::filesystem::path& mainDll, const std::filesystem::path& workDir) {
    std::printf("[TEST] Case 17: Idle EngineTickPre zero-reflection fast path, StaticFind weak-handle cache (normal & zero-serial), invalidation, ProcessEventPre caching & reload reset\n");
    MockHostBindings host;
    CHECK(host.Load(binDir / L"mock_ue4ss_exp.dll"), "Case 17 failed to load mock_ue4ss_exp.dll");

    // 1. Idle authoritative EngineTickPre: 100 ticks -> 0 StaticFind/FindFirstOf/FindAllOf calls, game_ticks +100.
    host.resetState();
    auto* ms = host.getState();
    ms->hasGetFrameCount = true;
    ms->frameCount       = 1000;
    ms->currentWorldDt   = 1.0 / 60.0;
    void* mod = host.loadAndStartMod(mainDll.c_str());
    CHECK(mod != nullptr, "Case 17 start_mod failed");
    host.fireUnrealInit(mod);
    HMODULE hMod = host.getModHandle();

    const uint64_t ticksIdle0 = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    const int sfIdle0 = ms->staticFindSlowCalls;
    const int ffIdle0 = ms->findFirstOfCalls;
    const int faIdle0 = ms->findAllOfCalls;
    for (int i = 0; i < 100; ++i) {
        ++ms->frameCount;
        host.pumpEngineTick(1.0f / 60.0f);
    }
    const std::string stIdle1 = CmdJson(hMod, R"({"op":"status"})");
    const uint64_t ticksIdle1 = ExtractU64Field(stIdle1, "game_ticks");
    CHECK(ms->staticFindSlowCalls == sfIdle0,
          ("Case 17 idle EngineTickPre called StaticFindObject_InternalSlow! delta=" +
           std::to_string(ms->staticFindSlowCalls - sfIdle0) + " status=" + stIdle1).c_str());
    CHECK(ms->findFirstOfCalls == ffIdle0, "Case 17 idle EngineTickPre called FindFirstOf!");
    CHECK(ms->findAllOfCalls == faIdle0, "Case 17 idle EngineTickPre called FindAllOf!");
    CHECK(ticksIdle1 == ticksIdle0 + 100, "Case 17 idle EngineTickPre did not advance game_ticks by 100!");

    // 2. Active recording: warmup populates StaticFind cache, next 100 ticks perform 0 slow StaticFind scans.
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case17_cache.mp4") +
        "\",\"fixed_fps\":60}"), "\"state\":\"starting\""), "Case 17 start failed");
    for (int i = 0; i < 3; ++i) {
        ++ms->frameCount;
        host.pumpEngineTick(1.0f / 60.0f);
    }
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""),
          "Case 17 did not reach recording state after warmup!");
    const int sfRec0 = ms->staticFindSlowCalls;
    const int ffRec = ms->findFirstOfCalls, faRec = ms->findAllOfCalls, namesRec = ms->fullNameCalls;
    const int peRec = ms->processEventCalls, funcsRec = ms->getFuncCalls, fcRec = ms->getFrameCountCalls;
    const uint64_t ticksRec0 = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    CHECK(sfRec0 >= sfIdle0 + 2, "Case 17 expected initial StaticFind cache population during warmup!");
    for (int i = 0; i < 100; ++i) {
        ++ms->frameCount;
        host.pumpEngineTick(1.0f / 60.0f);
    }
    const uint64_t ticksRec1 = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    CHECK(ms->staticFindSlowCalls == sfRec0, "Case 17 active recording repeated StaticFindObject_InternalSlow instead of hitting cache!");
    CHECK(ms->findFirstOfCalls == ffRec && ms->findAllOfCalls == faRec && ms->fullNameCalls == namesRec,
          "Case 17 recording did repeated world/controller discovery or full-name lookups");
    CHECK(ms->processEventCalls == peRec + 100 && ms->getFuncCalls == funcsRec + 100 &&
          ms->getFrameCountCalls == fcRec + 100, "Case 17 stable recording must only invoke GetFrameCount");
    CHECK(ticksRec1 == ticksRec0 + 100, "Case 17 active recording did not advance game_ticks by 100!");

    // 3. Cache invalidation when KSL becomes unreachable/destroyed, then zero-serial CDO re-caching without FWeakObjectPtr ctor.
    ms->kslDestroyed = true;
    const int sfInv0 = ms->staticFindSlowCalls;
    ++ms->frameCount;
    host.pumpEngineTick(1.0f / 60.0f);
    CHECK(ms->staticFindSlowCalls > sfInv0, "Case 17 destroyed KSL did not invalidate StaticFind cache!");

    const int fcLost = ms->getFrameCountCalls;
    ms->kslDestroyed  = false;
    ms->zeroSerialKsl = true;
    for (int i = 0; i < 2; ++i) {
        ++ms->frameCount;
        host.pumpEngineTick(1.0f / 60.0f);
    }
    CHECK(!ms->zeroSerialWeakCtorCalled, "Case 17 zero-serial KSL caching invoked host FWeakObjectPtr ctor!");
    CHECK(ms->getFrameCountCalls == fcLost + 2, "Case 17 GetFrameCount did not recover after KSL became reachable");
    const int sfZs0 = ms->staticFindSlowCalls;
    for (int i = 0; i < 20; ++i) {
        ++ms->frameCount;
        host.pumpEngineTick(1.0f / 60.0f);
    }
    CHECK(ms->staticFindSlowCalls == sfZs0, "Case 17 zero-serial KSL was not cached across ticks!");

    const uint64_t tickZs = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    for (int i = 0; i < 8; ++i) host.pumpEngineTick(1.0f / 60.0f);
    CHECK(ms->getFrameCountCalls == fcLost + 30 &&
          ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == tickZs,
          "Case 17 restored GetFrameCount must deduplicate identical samples");

    // 4. No Present here: verify the idle fast path after failure/completion and restore.
    // Cases 15/16 exercise actual swap-chain commits, media and same-process retry.
    CmdJson(hMod, R"({"op":"stop","timeout_ms":2000})");
    for (int i = 0; i < 2; ++i) {
        ++ms->frameCount;
        host.pumpEngineTick(1.0f / 60.0f);
    }
    CmdJson(hMod, R"({"op":"wait","timeout_ms":2000})");
    for (int i = 0; i < 2; ++i) {
        ++ms->frameCount;
        host.pumpEngineTick(1.0f / 60.0f);
    }
    CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f,
          "Case 17 stop did not restore FixedFrameRate!");
    const std::string stPost = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(stPost, "\"state\":\"completed\"") || Contains(stPost, "\"state\":\"failed\"") || Contains(stPost, "\"state\":\"idle\""),
          ("Case 17 expected inactive state after stop + restore ticks! status=" + stPost).c_str());
    const int sfPost0 = ms->staticFindSlowCalls;
    const int ffPost0 = ms->findFirstOfCalls;
    const int faPost0 = ms->findAllOfCalls;
    for (int i = 0; i < 20; ++i) {
        ++ms->frameCount;
        host.pumpEngineTick(1.0f / 60.0f);
    }
    CHECK(ms->staticFindSlowCalls == sfPost0 && ms->findFirstOfCalls == ffPost0 && ms->findAllOfCalls == faPost0,
          ("Case 17 post-stop inactive EngineTickPre did not resume zero-reflection fast path! dSF=" +
           std::to_string(ms->staticFindSlowCalls - sfPost0) + " dFF=" + std::to_string(ms->findFirstOfCalls - ffPost0) +
           " dFA=" + std::to_string(ms->findAllOfCalls - faPost0) + " status=" + stPost).c_str());
    // Travel while idle, then arm a persistent camera directly in the new world.
    CHECK(Contains(SendRpcSyncWithTicks(host, hMod, R"({"op":"restore_all"})"), "\"ok\":true"),
          "Case 17 idle restore failed");
    CHECK(ms->vectorLookups == 0 && ms->rangeLookups == 0 && ms->playLookups == 0,
          "Case 17 idle restore eagerly loaded CamSeq metadata");
    ms->useWorld2 = true;
    ms->giValid = true;
    ms->manyActors = true;
    ms->ue5DoubleLayout = true;
    auto tick = [&]() { ++ms->frameCount; host.pumpEngineTick(static_cast<float>(ms->currentWorldDt)); };
    tick();
    const auto follow = SendRpcSyncWithTicks(host, hMod,
        R"({"op":"camera_ctl","mode":"follow","target_actor_name":"Hero_0","socket":"head","trigger":"immediate","keyframes":[{"t":0,"dx":0,"dy":0,"dz":0,"fov":70}]})");
    CHECK(Contains(follow, "\"armed\":true") && ms->activeScriptHookCount == 6, follow.c_str());
    CHECK(ms->extraActorNameCalls == 128 && ms->actorLookups == 1,
          "Case 17 named follow must read each candidate name once");
    CHECK(ms->vectorLookups == 1 && ms->rangeLookups == 0 && ms->playLookups == 1 && ms->loopingLookups == 1,
          "Case 17 camera should load only camera/shared metadata and reuse hook lookups");
    tick();
    const int followScans = ms->findAllOfCalls;
    for (int i = 0; i < 32; ++i) tick();
    CHECK(ms->findAllOfCalls == followScans, "Case 17 stable active camera rediscovered controller");
    ms->hasFollowActor = false;
    tick();
    for (int i = 0; i < 10; ++i) tick();
    CHECK(ms->actorLookups == 2 && ms->extraActorNameCalls == 256, "Case 17 missing target scanned during backoff");
    ms->hasFollowActor = true;
    ms->socketHeadX += 300;
    Sleep(275);
    tick();
    CHECK(ms->actorLookups == 3 && ms->extraActorNameCalls == 384 && std::fabs(ms->lastCameraX - ms->socketHeadX) < 0.1,
          "Case 17 did not reacquire the respawned actor/socket");
    CHECK(Contains(SendRpcSyncWithTicks(host, hMod, R"({"op":"restore_all"})"), "\"armed\":false"),
          "Case 17 camera restore failed");
    for (int i = 0; i < 60 && ms->activeScriptHookCount; ++i) { Sleep(10); tick(); }
    CHECK(!ms->activeScriptHookCount && ms->playLookups == 1 && ms->loopingLookups == 1,
          "Case 17 unregister did not reuse cached UFunctions");

    // Replace one serial and one zero-serial slot between unregistration and re-registration.
    ms->replaceHookFunctions = true;
    ms->useWorld2 = false;
    ms->seqStartFrame = 0;
    ms->seqEndFrame = 300;
    tick();
    const auto seq = SendRpcSyncWithTicks(host, hMod,
        R"({"op":"sequence_ctl","ranges":[{"sequence_contains":"CS_BossIntro","start_frame":10,"duration_frames":40,"on_new_play":true}]})");
    CHECK(Contains(seq, "\"ok\":true") && ms->activeScriptHookCount == 6, seq.c_str());
    CHECK(ms->playLookups == 2 && ms->loopingLookups == 2 && ms->rangeLookups == 1 && !ms->zeroSerialWeakCtorCalled,
          "Case 17 stale UFunction cache survived serial/zero-serial slot replacement");
    for (int i = 0; i < 80; ++i) host.simSeqCreateAndPlay(true);
    tick();
    const auto ranges = CmdJson(hMod, R"({"op":"camera_status"})");
    size_t readbacks = 0;
    for (size_t pos = 0; (pos = ranges.find("\"requested_start\"", pos)) != std::string::npos; ++pos) ++readbacks;
    CHECK(readbacks == 64 && ms->seqStartFrame == 10 && ms->seqEndFrame == 50,
          ("Case 17 expected bounded range readbacks, got " + std::to_string(readbacks)).c_str());
    CHECK(Contains(SendRpcSyncWithTicks(host, hMod, R"({"op":"restore_all"})"), "\"ok\":true") &&
          ms->seqStartFrame == 0 && ms->seqEndFrame == 300, "Case 17 history eviction lost the restore baseline");
    ms->useWorld2 = true;
    tick();
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"case17_retry.mp4") +
          "\",\"fixed_fps\":48}"), "\"state\":\"starting\""), "Case 17 post-travel restart failed");
    tick(); // Apply changes the engine rate; the next world delta must reflect it.
    ms->currentWorldDt = 1.0 / 48.0;
    tick(); tick();
    const auto retryStatus = CmdJson(hMod, R"({"op":"status"})");
    CHECK(Contains(retryStatus, "\"state\":\"recording\"") && ms->bUseFixedFrameRate &&
          std::fabs(ms->fixedFrameRate - 48.0f) < 0.01f, ("Case 17 post-travel handshake failed " + retryStatus).c_str());
    const int faBound = ms->findAllOfCalls, ffBound = ms->findFirstOfCalls;
    for (int i = 0; i < 10; ++i) tick();
    CHECK(ms->findAllOfCalls == faBound && ms->findFirstOfCalls == ffBound, "Case 17 stable LocalPlayers binding rediscovered");
    ms->giValid = false;
    tick();
    CHECK(ms->findAllOfCalls > faBound, "Case 17 invalid GameInstance did not force full discovery");
    SendRpcSyncWithTicks(host, hMod, R"({"op":"stop","timeout_ms":2000})");
    tick(); tick();
    CHECK(!ms->bUseFixedFrameRate && std::fabs(ms->fixedFrameRate - 37.0f) < 0.01f, "Case 17 retry restore failed");
    host.uninstallMod(mod);
    CHECK(ms->activeCallbackCount == 0, "Case 17 initial uninstall leaked callbacks!");

    // 5. Hot-reload creates a fresh empty cache; ProcessEventPre fallback also hits StaticFind cache across 50 ticks.
    host.resetState();
    ms = host.getState();
    ms->hasGetFrameCount = true;
    ms->frameCount       = 2000;
    void* mod2 = host.loadAndStartMod(mainDll.c_str());
    CHECK(mod2 != nullptr, "Case 17 reload start_mod failed");
    host.fireUnrealInit(mod2);
    host.pumpProcessEvent();
    ++ms->frameCount;
    host.pumpProcessEvent();
    const int sfPe0 = ms->staticFindSlowCalls;
    const uint64_t ticksPe0 = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    CHECK(sfPe0 >= 2, "Case 17 reloaded mod did not start with an empty StaticFind cache!");
    const int ffPe = ms->findFirstOfCalls, faPe = ms->findAllOfCalls, namesPe = ms->fullNameCalls;
    const int pePe = ms->processEventCalls, funcsPe = ms->getFuncCalls, fcPe = ms->getFrameCountCalls;
    for (int i = 0; i < 512; ++i) host.pumpProcessEvent();
    CHECK(ms->findFirstOfCalls == ffPe && ms->findAllOfCalls == faPe && ms->fullNameCalls == namesPe &&
          ms->processEventCalls == pePe + 512 && ms->getFuncCalls == funcsPe + 512 &&
          ms->getFrameCountCalls == fcPe + 512, "Case 17 same-frame PE did more than GetFrameCount");
    CHECK(ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks") == ticksPe0,
          "Case 17 duplicate PE advanced game_ticks");
    for (int i = 0; i < 50; ++i) {
        ++ms->frameCount;
        host.pumpProcessEvent();
    }
    const uint64_t ticksPe1 = ExtractU64Field(CmdJson(hMod, R"({"op":"status"})"), "game_ticks");
    CHECK(ms->staticFindSlowCalls == sfPe0, "Case 17 ProcessEventPre fallback repeated StaticFindObject_InternalSlow!");
    CHECK(ticksPe1 == ticksPe0 + 50, "Case 17 ProcessEventPre fallback did not advance game_ticks by 50!");
    auto peRpc = [&](const std::string& req) {
        std::string response;
        std::atomic<bool> done{false};
        std::thread caller([&] { response = CmdJson(hMod, req); done.store(true); });
        for (int i = 0; i < 200 && !done.load(); ++i) {
            ++ms->frameCount;
            host.pumpProcessEvent();
            Sleep(2);
        }
        caller.join();
        return response;
    };
    ms->currentWorldDt = 1.0 / 60.0;
    CHECK(Contains(CmdJson(hMod, "{\"op\":\"start\",\"output_path\":\"" + EscapeJsonPath(workDir / L"pe_pending.mp4") +
        "\",\"fixed_fps\":60}"), "\"state\":\"starting\""), "Case 17 PE apply start");
    ++ms->frameCount;
    host.pumpProcessEvent();
    CHECK(ms->bUseFixedFrameRate, "Case 17 PE did not apply");
    const int vf = ms->findFirstOfCalls, va = ms->findAllOfCalls;
    for (int i = 0; i < 4000; ++i) host.pumpProcessEvent();
    CHECK(ms->findFirstOfCalls == vf && ms->findAllOfCalls == va &&
          Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"starting\""), "Case 17 duplicate PE verified or enumerated");
    ++ms->frameCount;
    host.pumpProcessEvent();
    CHECK(Contains(CmdJson(hMod, R"({"op":"status"})"), "\"state\":\"recording\""), "Case 17 next PE failed verify");
    peRpc(R"({"op":"stop","timeout_ms":2000})");
    CHECK(!ms->bUseFixedFrameRate, "Case 17 pending verify restore");
    ms->hasSeqActor = true;
    ms->seqStartFrame = 0;
    ms->seqEndFrame = 300;
    CHECK(Contains(peRpc(R"({"op":"sequence_ctl","ranges":[{"sequence_contains":"CS_BossIntro","start_frame":10,"duration_frames":40,"on_new_play":true}]})"),
                   "\"ok\":true"), "Case 17 PE-only sequence start");
    const int seqScans = ms->findAllOfCalls;
    for (int i = 0; i < 6000; ++i) host.pumpProcessEvent();
    CHECK(ms->findAllOfCalls == seqScans, "Case 17 duplicate sequence PE enumerated controllers");
    const auto plays = ms->seqSetFrameRangeCalls;
    host.simSeqCreateAndPlay(true);
    CHECK(ms->seqSetFrameRangeCalls > plays, "Case 17 sequence PE skipped a Play event");
    CHECK(Contains(peRpc(R"({"op":"restore_all"})"), "\"ok\":true"), "Case 17 PE-only restore");
    ms->pcValid = false;
    ms->giValid = false;
    ++ms->frameCount;
    host.pumpProcessEvent();
    const int absent = ms->findAllOfCalls;
    for (int i = 0; i < 4000; ++i) host.pumpProcessEvent();
    CHECK(ms->findAllOfCalls == absent, "Case 17 missing PC rescanned in same frame");
    ms->pcValid = true;
    ++ms->frameCount;
    host.pumpProcessEvent();
    CHECK(ms->findAllOfCalls > absent, "Case 17 new frame did not retry missing context");
    std::printf("[PASS] PE duplicate scans: verify 0/4000, sequence 0/6000, missing PC 0/4000\n");
    host.uninstallMod(mod2);
    CHECK(ms->activeCallbackCount == 0, "Case 17 reload uninstall leaked callbacks!");

    std::printf("[PASS] Case 17: Idle zero-reflection fast path, StaticFind cache (normal/zero-serial/invalidation/PE/reload) passed\n");
    return true;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    const auto binDir   = GetExeDir();
    const auto repoRoot = GetRepoRoot();
    const auto mainDll  = repoRoot / L"Mods" / L"UECapture" / L"dlls" / L"main.dll";

    if (argc > 1 && std::wcscmp(argv[1], L"--early-observer-child") == 0) {
        return RunEarlyObserverChildMode(binDir, mainDll);
    }
    if (argc > 1 && std::wcscmp(argv[1], L"--late-probe-worker-child") == 0) {
        const auto childWork = (argc > 2 && argv[2][0] != L'\0')
            ? std::filesystem::path(argv[2])
            : (repoRoot / L"build" / L"case12e_worker_child");
        return RunLateProbeWorkerChildMode(mainDll, childWork);
    }
    if (argc > 1 && std::wcscmp(argv[1], L"--case15-gt-audio-child") == 0) {
        const auto childWork = (argc > 2 && argv[2][0] != L'\0')
            ? std::filesystem::path(argv[2])
            : (repoRoot / L"build" / L"case15_gt_audio_child");
        return RunCase15GtAudioChildMode(binDir, mainDll, childWork);
    }
    if (argc > 1 && std::wcscmp(argv[1], L"--case16-gt-rhi-sync-child") == 0) {
        const auto childWork = (argc > 2 && argv[2][0] != L'\0')
            ? std::filesystem::path(argv[2])
            : (repoRoot / L"build" / L"case16_gt_rhi_sync_child");
        return RunCase16GtRhiSyncChildMode(binDir, mainDll, childWork);
    }

    bool case13Only = false;
    bool skip12G    = false;
    std::filesystem::path workDirOverride;
    for (int ai = 1; ai < argc; ++ai) {
        if (std::wcscmp(argv[ai], L"--case13-only") == 0) case13Only = true;
        else if (std::wcscmp(argv[ai], L"--skip-12g") == 0) skip12G = true;
        else if (workDirOverride.empty() && argv[ai][0] != L'\0' && argv[ai][0] != L'-') {
            workDirOverride = std::filesystem::path(argv[ai]);
        }
    }
    const auto workDir = !workDirOverride.empty()
        ? workDirOverride
        : (repoRoot / L"build" / L"verify_gt_cpp_work");

    std::filesystem::create_directories(workDir);
    if (!std::filesystem::is_regular_file(mainDll)) {
        std::fprintf(stderr, "Missing built plugin: %ls\n", mainDll.c_str());
        return 2;
    }

    const uint64_t dllBytesBefore = std::filesystem::file_size(mainDll);
    const auto dllMtimeBefore = std::filesystem::last_write_time(mainDll);

    bool ok = true;
    if (case13Only) {
        ok = TestCase13_Layer1CameraFadeSequencerAndLifo(binDir, mainDll, workDir) && ok;
    } else {
        if (!skip12G) {
            ok = TestCase12G_ColdStartLazyLoadAndWasapiRenderFilter() && ok;
        }
        ok = TestCase12F_MinHookFaultsAndMultiSlots() && ok;
        ok = TestCase12I_PeGateNegatives(binDir, mainDll, workDir) && ok;
        ok = TestCase12B_BadAbiAndLevel1Fallback(binDir, mainDll, workDir) && ok;
        ok = TestCase12A_DualLifecyclePaths(binDir, mainDll) && ok;
        ok = TestCase4B_ProcessEventStationaryAnchor(binDir, mainDll) && ok;
        ok = TestCases1To11D_LiveDllWithMockHost(binDir, mainDll, workDir) && ok;
        ok = TestCase12C_ConcurrentUnregisterAndAntiDeadlock(binDir, mainDll, workDir) && ok;
        ok = TestCase12H_UnloadRestorePreservationAndSignalSafety(binDir, mainDll, workDir) && ok;
        ok = TestRetailProfileHandshake() && ok;
        ok = TestCases11CAnd11E_ContinuousVramAndEviction() && ok;
        ok = TestCase12D_DeployFailClosedAndAtomicSwap(repoRoot, binDir, workDir, L"mock_ue4ss_exp.dll") && ok;
        ok = TestCase12E_LateProbeTimeoutSafety(mainDll, workDir) && ok;
        ok = TestCase13_Layer1CameraFadeSequencerAndLifo(binDir, mainDll, workDir) && ok;
        ok = TestCase14_ZeroSerialWeakAndBlueprintVmHooks(binDir, mainDll, workDir) && ok;
        ok = TestCase15_GtAudioAnchorStartingDrainAndRollback(workDir) && ok;
        ok = TestCase16_GtRhiSyncCvarsAndConcurrentShutdown(workDir) && ok;
        ok = TestCase17_StaticFindCacheAndIdleGtFastPath(binDir, mainDll, workDir) && ok;
    }

    const uint64_t dllBytesAfter = std::filesystem::file_size(mainDll);
    const auto dllMtimeAfter = std::filesystem::last_write_time(mainDll);
    const bool dllStable = (dllBytesBefore == dllBytesAfter && dllMtimeBefore == dllMtimeAfter);

    if (!ok || !dllStable || g_failures > 0) {
        std::fprintf(stderr, "\n[verify_game_thread_cpp] FAILED (%d errors, dllStable=%d)\n", g_failures, dllStable ? 1 : 0);
        return 1;
    }
    if (case13Only) {
        std::printf("\n[verify_game_thread_cpp] FILTERED PASS (--case13-only, Case 13 passed)\n");
    } else {
    std::printf("\n[verify_game_thread_cpp] ALL PASS (Universal Profile Cases 1-11G, 4B, 12A-12I, 13: 5 unexempted /MD mock hosts, FWeakObjectPtr/TObjectPtr safety, IsInGameThreadRaw, ProcessEventPre stationary anchor, serialized hot-reload + worker-drained CreateThread-fail/host-executor-block/audio-auto-stop, direct uecap_shutdown GT drain & reentrant safety, deploy committed-cleanup + -Force recovery invariant, pre-reg/COM-barrier probe cancel + Gen2, minhook_lite post-snap-CAS + aligned-8B/16B + cross-64B-reject, multi-slot D3D12 export retry + zero-mic ActivateAudioInterfaceAsync, PE gate negatives, Layer1 clear_camera_fade/camera_ctl/sequence_playback_ranges/LIFO%s)\n",
                    skip12G ? "; Case 12G skipped via --skip-12g" : "");
    }
    return 0;
}

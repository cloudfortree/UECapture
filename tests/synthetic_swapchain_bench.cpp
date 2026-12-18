#include "encoder_pipe.h"
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <string>
#include <string_view>
#include <vector>

using PFN_uecap_init = int(*)(const wchar_t*);
using PFN_uecap_shut = void(*)(void);
using PFN_uecap_cmd  = int(*)(const char*, char*, int);
using PFN_uecap_tick = void(*)(void);

bool RunNvencCompletionBench(const std::wstring& file, bool asynchronous);

namespace {

std::wstring DesktopName(HDESK desktop) {
    wchar_t name[256]{};
    DWORD used = 0;
    return desktop && GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &used) ? name : L"";
}

std::wstring expectedDesktop;
constexpr std::wstring_view workerArg = L"--uecap-background=";

bool OnPrivateDesktop() {
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    const auto active = DesktopName(input);
    if (input) CloseDesktop(input);
    return !active.empty() && expectedDesktop.starts_with(L"UECaptureBench-") && expectedDesktop != active &&
           expectedDesktop == DesktopName(GetThreadDesktop(GetCurrentThreadId()));
}

// The launcher returns to the OS after its child exits, for every exit code.
int LaunchBackgroundBench() {
    const HWND foreground = GetForegroundWindow();
    std::wstring desktop = L"UECaptureBench-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    HDESK privateDesk = CreateDesktopW(desktop.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!privateDesk) return 3;
    STARTUPINFOW si{sizeof(si)};
    si.lpDesktop = desktop.data();
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION child{};
    std::wstring args = GetCommandLineW();
    args.append(L" ").append(workerArg).append(desktop);
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    DWORD code = 3;
    if (CreateProcessW(exe, args.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &child)) {
        WaitForSingleObject(child.hProcess, INFINITE);
        GetExitCodeProcess(child.hProcess, &code);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
    }
    CloseDesktop(privateDesk);
    std::printf("[LAUNCHER] worker_exit=%lu foreground_same_at_exit=%d\n", code, foreground == GetForegroundWindow());
    return code == 0 ? 0 : 3;
}

uint64_t BenchQpcUs() {
    static LARGE_INTEGER freq{};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return uint64_t(now.QuadPart / freq.QuadPart) * 1000000 + uint64_t(now.QuadPart % freq.QuadPart) * 1000000 / freq.QuadPart;
}

bool JsonGetDouble(const std::string& js, const char* key, double& out) {
    std::string pat = std::string("\"") + key + "\":";
    size_t p = js.find(pat);
    if (p == std::string::npos) return false;
    p += pat.size();
    while (p < js.size() && js[p] == ' ') ++p;
    char* endp = nullptr;
    out = std::strtod(js.c_str() + p, &endp);
    return endp != (js.c_str() + p);
}

bool JsonGetBool(const std::string& js, const char* key, bool& out) {
    std::string pat = std::string("\"") + key + "\":";
    size_t p = js.find(pat);
    if (p == std::string::npos) return false;
    p += pat.size();
    while (p < js.size() && js[p] == ' ') ++p;
    if (js.compare(p, 4, "true") == 0)  { out = true;  return true; }
    if (js.compare(p, 5, "false") == 0) { out = false; return true; }
    return false;
}

std::string JsonGetStr(const std::string& js, const char* key) {
    std::string pat = std::string("\"") + key + "\":\"";
    size_t p = js.find(pat);
    if (p == std::string::npos) return "";
    p += pat.size();
    std::string r;
    while (p < js.size() && js[p] != '\"') {
        if (js[p] == '\\' && p + 1 < js.size()) ++p;
        r.push_back(js[p++]);
    }
    return r;
}

// Real Win32 Named Pipe RPC Client (`\\.\pipe\ue4ss_capture_<PID>`) — exercises Overlapped IPC + Client-EOF Ack (`Correctness #5`)!
bool PipeRpcCall(const std::string& reqJson, std::string& outResp) {
    outResp.clear();
    wchar_t pipeName[128]{};
    std::swprintf(pipeName, 128, L"\\\\.\\pipe\\ue4ss_capture_%lu", GetCurrentProcessId());

    HANDLE hPipe = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 60; ++i) {
        hPipe = CreateFileW(pipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hPipe != INVALID_HANDLE_VALUE) break;
        if (GetLastError() == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(pipeName, 100);
        } else {
            Sleep(15);
        }
    }
    if (hPipe == INVALID_HANDLE_VALUE) return false;

    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(hPipe, &mode, nullptr, nullptr);

    DWORD written = 0;
    if (!WriteFile(hPipe, reqJson.data(), static_cast<DWORD>(reqJson.size()), &written, nullptr)) {
        CloseHandle(hPipe);
        return false;
    }

    char buf[16384];
    while (true) {
        DWORD nRead = 0;
        BOOL ok = ReadFile(hPipe, buf, sizeof(buf), &nRead, nullptr);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (ok) {
            outResp.append(buf, nRead);
            break;
        }
        if (err == ERROR_MORE_DATA) {
            outResp.append(buf, nRead);
            continue;
        }
        break;
    }
    CloseHandle(hPipe);
    return !outResp.empty();
}

uecap::DecodedVideoInfo QueryFfprobeSummary(const std::string& mp4Path) {
    const auto video = std::filesystem::path(std::u8string(mp4Path.begin(), mp4Path.end()));
    return uecap::EncoderPipe::ProbeDecodedVideo(uecap::EncoderPipe::ResolveTrustedFfmpegExecutable(), video.wstring());
}

// Test-only child process. Keep all successful probes/encodes in the installed FFmpeg.
int RunEncoderFixture(int argc, wchar_t** argv) {
    wchar_t mode[64]{}, real[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"UECAP_BENCH_MODE", mode, 64)) return 90;
    const bool probeTool = std::filesystem::path(argv[0]).filename() == L"ffprobe.exe";
    const wchar_t* key = probeTool ? L"UECAP_BENCH_FFPROBE" : L"UECAP_BENCH_FFMPEG";
    if (!GetEnvironmentVariableW(key, real, MAX_PATH)) return 91;
    const std::wstring line = GetCommandLineW();
    const bool micro = line.find(L"-f lavfi") != std::wstring::npos;
    if (!probeTool && !wcscmp(mode, L"eight_bit") &&
        (line.find(L"p010le") != std::wstring::npos || line.find(L"yuv420p10le") != std::wstring::npos)) return 2;
    if (!probeTool && !micro && wcsncmp(mode, L"stall_", 6) == 0) {
        if (!wcscmp(mode, L"stall_writer")) {
            // The test configures raw NV12. Consume exactly the first picture.
            unsigned width = 0, height = 0;
            for (int i = 1; i + 1 < argc; ++i) if (!wcscmp(argv[i], L"-s")) swscanf_s(argv[i+1], L"%ux%u", &width, &height);
            size_t remaining = size_t(width) * height * 3 / 2;
            char buf[8192];
            while (remaining) {
                DWORD n = 0;
                if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), buf, DWORD(std::min<size_t>(remaining, sizeof(buf))), &n, nullptr) || !n) return 92;
                remaining -= n;
            }
        }
        wchar_t name[128]{};
        GetEnvironmentVariableW(L"UECAP_BENCH_STALL_EVENT", name, 128);
        HANDLE entered = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        if (!entered) return 93;
        SetEvent(entered);
        CloseHandle(entered);
        Sleep(20000);
        return 94;
    }
    size_t tail = line.front() == L'"' ? line.find(L'"', 1) + 1 : line.find(L' ');
    std::wstring cmd = L"\"" + std::wstring(real) + L"\"" + line.substr(tail);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(real, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return 95;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return static_cast<int>(code);
}

struct EncoderFixture {
    std::wstring saved;
    bool ready = false;
    EncoderFixture(const std::filesystem::path& folder, const wchar_t* mode) {
        wchar_t self[MAX_PATH]{}, ffmpeg[MAX_PATH]{}, probe[MAX_PATH]{}, prior[32768]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        if (!SearchPathW(nullptr, L"ffmpeg.exe", nullptr, MAX_PATH, ffmpeg, nullptr) ||
            !SearchPathW(nullptr, L"ffprobe.exe", nullptr, MAX_PATH, probe, nullptr)) return;
        GetEnvironmentVariableW(L"UECAP_FFMPEG_PATH", prior, 32768);
        saved = prior;
        auto dir = std::filesystem::absolute(folder / L"encoder_fixture");
        std::filesystem::create_directories(dir);
        auto encoder = dir / L"ffmpeg.exe";
        if (!CopyFileW(self, encoder.c_str(), FALSE) || !CopyFileW(self, (dir / L"ffprobe.exe").c_str(), FALSE)) return;
        SetEnvironmentVariableW(L"UECAP_BENCH_FFMPEG", ffmpeg);
        SetEnvironmentVariableW(L"UECAP_BENCH_FFPROBE", probe);
        SetEnvironmentVariableW(L"UECAP_BENCH_MODE", mode);
        ready = SetEnvironmentVariableW(L"UECAP_FFMPEG_PATH", encoder.c_str()) != FALSE;
    }
    ~EncoderFixture() {
        SetEnvironmentVariableW(L"UECAP_FFMPEG_PATH", saved.empty() ? nullptr : saved.c_str());
        SetEnvironmentVariableW(L"UECAP_BENCH_MODE", nullptr);
        SetEnvironmentVariableW(L"UECAP_BENCH_FFMPEG", nullptr);
        SetEnvironmentVariableW(L"UECAP_BENCH_FFPROBE", nullptr);
    }
};

bool RunVerifier(std::wstring args) {
    auto desktop = DesktopName(GetThreadDesktop(GetCurrentThreadId()));
    STARTUPINFOW si{sizeof(si)};
    si.lpDesktop = desktop.data();
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, args.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        std::printf("  Verifier failed to launch, WinError %lu\n", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    DWORD wait = WaitForSingleObject(pi.hProcess, 180000);
    if (wait != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    if (code) std::printf("  Verifier exit code %lu\n", code);
    return wait == WAIT_OBJECT_0 && code == 0;
}

std::wstring Quoted(const std::filesystem::path& path) { return L"\"" + path.wstring() + L"\""; }

std::filesystem::path ProjectRoot() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return std::filesystem::path(exe).parent_path().parent_path().parent_path();
}

bool VerifyRecording(const std::string& path, const wchar_t* pattern, unsigned expected, const wchar_t* timing) {
    const auto video = std::filesystem::path(std::u8string(path.begin(), path.end()));
    return RunVerifier(L"python -X utf8 " + Quoted(ProjectRoot() / L"tests/verify_recording.py") +
                       L" video " + Quoted(video) + L" " + pattern + L" " + std::to_wstring(expected) + L" " + timing);
}

bool VerifyHostControls(const std::filesystem::path& outDir, const std::filesystem::path& /*dll*/) {
    auto root = ProjectRoot();
    auto output = std::filesystem::absolute(outDir);
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    auto gtExe = std::filesystem::path(exe).parent_path() / L"verify_game_thread_cpp.exe";
    const auto python = L"python -X utf8 ";
    bool audio = RunVerifier(python + Quoted(root / L"tests/verify_recording.py") + L" audio " +
                             Quoted(output / L"test8_path_b_nv12_vfr.mp4"));
    bool control = RunVerifier(python + Quoted(root / L"tests/verify_capture_control.py") + L" " + Quoted(output / L"control"));
    bool bridge = RunVerifier(Quoted(gtExe) + L" " + Quoted(output / L"gt_cpp_work"));
    return audio && control && bridge;
}

HWND CreateHiddenRenderWindow(int w, int h) {
    if (!OnPrivateDesktop()) {
        std::fprintf(stderr, "Aborting before CreateWindowExW: private rendering desktop unavailable\n");
        ExitProcess(3);
    }
    WNDCLASSEXW wc{ sizeof(WNDCLASSEXW) };
    wc.lpfnWndProc   = DefWindowProcW;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"UECapBenchWnd";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"UECap Synthetic UE Viewport",
        WS_POPUP, 0, 0, w, h, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    return hwnd;
}

bool VerifyWindowRestore(HWND viewport) {
    // This window and its siblings are on the private rendering desktop.
    HWND before = CreateHiddenRenderWindow(80, 80);
    HWND after = CreateHiddenRenderWindow(80, 80);
    constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
    SetWindowPos(before, HWND_TOP, 0, 0, 0, 0, flags);
    SetWindowPos(viewport, before, 0, 0, 0, 0, flags);
    SetWindowPos(after, viewport, 0, 0, 0, 0, flags);
    auto pump = [] {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    };
    pump();
    const HWND original = GetWindow(viewport, GW_HWNDPREV);
    const HWND originalNext = GetWindow(viewport, GW_HWNDNEXT);
    auto aboveViewport = [&](HWND sibling) {
        for (HWND prior = GetWindow(viewport, GW_HWNDPREV); prior; prior = GetWindow(prior, GW_HWNDPREV))
            if (prior == sibling) return true;
        return false;
    };
    const bool bracketed = aboveViewport(before) && !aboveViewport(after);
    auto observed = [&](bool originalOrder) {
        auto deadline = GetTickCount64() + 1500;
        while (GetTickCount64() < deadline) {
            pump();
            if (aboveViewport(before) && (originalOrder
                    ? GetWindow(viewport, GW_HWNDPREV) == original && !aboveViewport(after)
                    : aboveViewport(after))) return true;
            Sleep(2);
        }
        return false;
    };
    std::string response;
    auto windowRpc = [&](const std::string& command) {
        bool ok = false;
        std::atomic<bool> done{false};
        std::thread client([&] { ok = PipeRpcCall(command, response); done.store(true); });
        while (!done.load()) { pump(); Sleep(1); }
        client.join();
        double hwnd = 0;
        return ok && JsonGetDouble(response, "hwnd", hwnd) && uintptr_t(hwnd) == reinterpret_cast<uintptr_t>(viewport);
    };
    const bool loweredTarget = windowRpc(R"({"op":"window_ctl","mode":"unocclude_bottom","force_if_foreground":true})");
    bool moved = bracketed && loweredTarget && observed(false);
    const std::string lowerReply = response;
    const HWND lowered = GetWindow(viewport, GW_HWNDPREV);
    bool restored = windowRpc(R"({"op":"window_ctl","mode":"restore"})") && observed(true);
    if (!moved || !restored) {
        wchar_t prevClass[128]{};
        GetClassNameW(original, prevClass, 128);
        std::printf("  Window order original=%p lowered=%p final=%p viewport=%p neighbors=%p/%p original_next=%p original_class=%ls owner=%p bracketed=%d target=%d lower=%s restore=%s\n",
            static_cast<void*>(original), static_cast<void*>(lowered), static_cast<void*>(GetWindow(viewport, GW_HWNDPREV)),
            static_cast<void*>(viewport), static_cast<void*>(before), static_cast<void*>(after),
            static_cast<void*>(originalNext), prevClass, static_cast<void*>(GetWindow(original, GW_OWNER)),
            bracketed, loweredTarget, lowerReply.c_str(), response.c_str());
    }
    DestroyWindow(after);
    DestroyWindow(before);
    std::printf("  Window guard: moved=%d original_predecessor_restored=%d\n", moved, restored);
    return moved && restored;
}

struct D3D12BenchExpect {
    UINT preferredVendor = 0;
    DWORD delayBetweenFrames = 0;
    const wchar_t* stall = nullptr;
    bool        verifyGameThread = false;
    bool        ackDetectedHdr10 = false;
    int         expectSwapColorSpace = -1;
    bool        pqDowngrade = false;
    bool        expectAutomaticSplit = false;
    bool        switchToSdr = false;
    bool        switchToHdr10OnSkip = false;
    uint32_t    skip = 0;
    bool        expectZeroCopy      = false;
    bool        expectCopyQueue     = false;
    bool        expectSemiPlanar    = false;
    bool        expectTelemetry     = false;
    bool        useResizeBuffers1   = false;
    uint32_t    resizeTargetW       = 0;
    uint32_t    resizeTargetH       = 0;
    bool        setHdr10ColorSpace  = false;
    std::string expectColorSpace;
    std::string expectColorTrc;
    bool        runBackToBackSecond = false;
    bool        measureBaseline     = false;
    bool        simulateLate2Queues = false; // Simulates UE4SS late load after UE5 + Streamline created 2 DIRECT queues!
    uint32_t    simulateHitchMs     = 0;     // Simulates a single render hitch in `realtime` VFR mode!
    uint32_t    fpsOverride         = 0;     // Optional explicit FPS override (e.g. `2 fps` >90-frame VerifyDecodedCount check)
    bool        waitStartingFallback= false; // Verifies `m_hdrProbeOnly` falls back to `recording` when 0 ticks arrive
};

bool RunD3D12PipelinedTest(
    PFN_uecap_tick          fnTick,
    const char*             testName,
    uint32_t                w,
    uint32_t                h,
    DXGI_FORMAT             fmt,
    uint32_t                totalFrames,
    bool                    resizeMidway,
    const D3D12BenchExpect& exp,
    const char*             pacingMode,
    const char*             extraStartFields,
    const std::string&      outMp4)
{
    std::printf("\n[BENCH] === %s (%ux%u fmt=%d frames=%u resize=%d late2Q=%d) ===\n",
        testName, w, h, static_cast<int>(fmt), totalFrames, resizeMidway ? 1 : 0, exp.simulateLate2Queues ? 1 : 0);

    HWND hwnd = CreateHiddenRenderWindow(static_cast<int>(w), static_cast<int>(h));
    IDXGIFactory4* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&fac)))) return false;

    IDXGIAdapter1* chosen = nullptr;
    if (exp.preferredVendor) {
        for (UINT i = 0; fac->EnumAdapters1(i, &chosen) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 desc{};
            chosen->GetDesc1(&desc);
            if (desc.VendorId == exp.preferredVendor && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
            chosen->Release();
            chosen = nullptr;
        }
        if (!chosen) {
            std::printf("  Hardware case skipped: vendor 0x%x unavailable\n", exp.preferredVendor);
            fac->Release();
            DestroyWindow(hwnd);
            return true;
        }
    }
    ID3D12Device* dev = nullptr;
    HRESULT deviceHr = D3D12CreateDevice(chosen, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    if (chosen) chosen->Release();
    if (FAILED(deviceHr)) {
        fac->Release();
        DestroyWindow(hwnd);
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* idleAuxQueue = nullptr;
    ID3D12CommandQueue* queue        = nullptr;
    if (exp.simulateLate2Queues) {
        dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&idleAuxQueue));
    }
    dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));

    constexpr UINT kBufCount = 3;
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width       = w;
    sd.Height      = h;
    sd.Format      = fmt;
    sd.SampleDesc  = { 1, 0 };
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kBufCount;
    sd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    // If `simulateLate2Queues` is true, bypass hooked `CreateSwapChainForHwnd` by calling raw DXGI vtable before hook or
    // passing a temporary factory wrapper? Even better: we call `uecap_shutdown()` before creating the 2 queues + SwapChain
    // and `uecap_initialize(nullptr)` AFTER `CreateSwapChainForHwnd` + 1st Aux submit! Let's handle that in dedicated helper below!
    IDXGISwapChain1* sc1 = nullptr;
    HRESULT hr = fac->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr, nullptr, &sc1);
    if (FAILED(hr) || !sc1) {
        std::printf("  CreateSwapChainForHwnd failed: 0x%08X\n", static_cast<unsigned>(hr));
        if (idleAuxQueue) idleAuxQueue->Release();
        queue->Release(); dev->Release(); fac->Release(); DestroyWindow(hwnd);
        return false;
    }
    IDXGISwapChain3* sc = nullptr;
    sc1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&sc));
    sc1->Release();

    if (exp.setHdr10ColorSpace) {
        sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    } else if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
    rtvHeapDesc.NumDescriptors = kBufCount;
    rtvHeapDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    dev->CreateDescriptorHeap(&rtvHeapDesc, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&rtvHeap));
    UINT rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    ID3D12CommandAllocator* cmdAllocs[kBufCount]{};
    uint64_t                allocFenceVals[kBufCount]{};
    for (UINT i = 0; i < kBufCount; ++i) {
        dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&cmdAllocs[i]));
    }
    ID3D12GraphicsCommandList* cmdList = nullptr;
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAllocs[0], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cmdList));
    cmdList->Close();

    if (idleAuxQueue) {
        // Submit one initialization command list on `idleAuxQueue` so UECapture sees 2 DIRECT queues on `dev`!
        ID3D12CommandAllocator* auxAlloc = nullptr;
        ID3D12GraphicsCommandList* auxList = nullptr;
        dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&auxAlloc));
        dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, auxAlloc, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&auxList));
        auxList->Close();
        ID3D12CommandList* aLists[1] = { auxList };
        idleAuxQueue->ExecuteCommandLists(1, aLists);
        ID3D12Fence* auxF = nullptr;
        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&auxF));
        idleAuxQueue->Signal(auxF, 1);
        HANDLE ae = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        auxF->SetEventOnCompletion(1, ae);
        WaitForSingleObject(ae, 1000);
        CloseHandle(ae);
        auxF->Release();
        auxList->Release();
        auxAlloc->Release();
    }

    ID3D12Fence* fence = nullptr;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    HANDLE fEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t fv = 0;

    auto waitFence = [&](uint64_t targetFv) {
        if (targetFv > 0 && fence->GetCompletedValue() < targetFv) {
            fence->SetEventOnCompletion(targetFv, fEvt);
            WaitForSingleObject(fEvt, 3000);
        }
    };

    uint32_t curW = w, curH = h;
    DXGI_FORMAT currentFormat = fmt;
    auto renderOneFrame = [&](uint32_t fIdx, uint32_t totalN, uint64_t& outPresentUs) {
        const UINT slot = fIdx % kBufCount;
        waitFence(allocFenceVals[slot]);

        UINT bbIdx = sc->GetCurrentBackBufferIndex();
        ID3D12Resource* bb = nullptr;
        sc->GetBuffer(bbIdx, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&bb));
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(bbIdx) * rtvStep;
        dev->CreateRenderTargetView(bb, nullptr, rtv);

        cmdAllocs[slot]->Reset();
        cmdList->Reset(cmdAllocs[slot], nullptr);

        D3D12_RESOURCE_BARRIER b0{};
        b0.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b0.Transition.pResource   = bb;
        b0.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b0.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b0.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cmdList->ResourceBarrier(1, &b0);

        float phase  = static_cast<float>(fIdx) / static_cast<float>(std::max(1u, totalN));
        float hdrMul = (currentFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 4.5f : 1.0f;
        float clearCol[4] = {
            (0.15f + 0.75f * phase) * hdrMul,
            (0.25f + 0.50f * std::sin(phase * 6.28318f) * 0.5f + 0.25f) * hdrMul,
            (0.85f - 0.65f * phase) * hdrMul,
            1.0f
        };
        cmdList->ClearRenderTargetView(rtv, clearCol, 0, nullptr);

        D3D12_RECT boxRect{};
        uint32_t span = (curW > 140) ? (curW - 120) : 16;
        uint32_t barX = (fIdx * 29u) % span;
        boxRect.left   = static_cast<LONG>(barX);
        boxRect.top    = static_cast<LONG>(curH / 4);
        boxRect.right  = static_cast<LONG>(std::min<uint32_t>(curW, barX + 100));
        boxRect.bottom = static_cast<LONG>((curH * 3) / 4);
        float barCol[4] = { 1.0f * hdrMul, 0.9f * hdrMul, 0.2f * hdrMul, 1.0f };
        cmdList->ClearRenderTargetView(rtv, barCol, 1, &boxRect);

        for (unsigned bit = 0; bit < 8; ++bit) {
            const float v = (fIdx & (1u << bit)) ? .82f : .025f;
            float gray[] = {v, v, v, 1.f};
            D3D12_RECT cell{LONG(bit * curW / 8), 0, LONG((bit + 1) * curW / 8), LONG(curH / 8)};
            cmdList->ClearRenderTargetView(rtv, gray, 1, &cell);
        }

        D3D12_RESOURCE_BARRIER b1 = b0;
        b1.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b1.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &b1);
        cmdList->Close();

        ID3D12CommandList* lists[1] = { cmdList };
        queue->ExecuteCommandLists(1, lists);
        bb->Release();

        uint64_t p0 = BenchQpcUs();
        sc->Present(0, 0);
        outPresentUs = BenchQpcUs() - p0;

        allocFenceVals[slot] = ++fv;
        queue->Signal(fence, allocFenceVals[slot]);
    };

    for (uint32_t wf = 0; wf < 3; ++wf) {
        uint64_t dummyUs = 0;
        renderOneFrame(wf, 3, dummyUs);
    }
    waitFence(fv);

    double baselineFps = 0.0;
    if (exp.measureBaseline) {
        uint64_t b0 = BenchQpcUs();
        for (uint32_t f = 0; f < totalFrames; ++f) {
            uint64_t pUs = 0;
            renderOneFrame(f, totalFrames, pUs);
        }
        waitFence(fv);
        double bSec = static_cast<double>(BenchQpcUs() - b0) / 1000000.0;
        baselineFps = totalFrames / std::max(0.0001, bSec);
    }

    auto executeOneSession = [&](const std::string& sessionOutMp4, bool allowResize) -> bool {
        std::string escPath;
        for (char c : sessionOutMp4) {
            if (c == '\\') escPath += "\\\\";
            else escPath.push_back(c);
        }

        static uint32_t s_reqCounter = 1;
        std::string reqId = "bench_req_" + std::to_string(s_reqCounter++);
        const uint32_t reqFps = exp.fpsOverride > 0 ? exp.fpsOverride : 60u;
        std::string startJson = std::string("{\"op\":\"start\",\"request_id\":\"") + reqId +
                                "\",\"output_path\":\"" + escPath +
                                "\",\"fps\":" + std::to_string(reqFps) + ",\"pacing\":\"" + pacingMode + "\",\"qp\":20,\"low_vram\":true" +
                                (extraStartFields ? extraStartFields : "") + "}";
        std::string startResp;
        if (!PipeRpcCall(startJson, startResp)) {
            std::printf("  PipeRpcCall(start) failed!\n");
            return false;
        }
        // Verify idempotent retry with identical `request_id` (`Correctness #5`)!
        std::string dupResp;
        if (!PipeRpcCall(startJson, dupResp) || dupResp != startResp) {
            std::printf("  ASSERT FAILED: request_id idempotency mismatch: %s vs %s\n", startResp.c_str(), dupResp.c_str());
            return false;
        }
        std::printf("  start (pipe) -> %s\n", startResp.c_str());
        bool startOk = false;
        if (!JsonGetBool(startResp, "ok", startOk) || !startOk) return false;

        if (exp.verifyGameThread) {
            if (JsonGetStr(startResp, "state") != "starting") return false;
            double sid = 0, frames = -1;
            JsonGetDouble(startResp, "session_id", sid);
            uint64_t cost = 0;
            renderOneFrame(0, totalFrames, cost);
            std::string reply;
            PipeRpcCall(R"({"op":"engine_ack","session_id":0,"applied":true})", reply);
            if (reply.find("stale_engine_ack") == std::string::npos) return false;
            PipeRpcCall(R"({"op":"status"})", reply);
            if (JsonGetStr(reply, "state") != "starting" || !JsonGetDouble(reply, "submitted_frames", frames) || frames != 0) return false;
            const auto ack = "{\"op\":\"engine_ack\",\"session_id\":" + std::to_string(uint64_t(sid)) +
                             (exp.ackDetectedHdr10 ? ",\"detected_source_color_space\":\"hdr10_pq\"" : "") +
                             ",\"applied\":true}";
            if (!PipeRpcCall(ack, reply) || reply.find("\"ok\":true") == std::string::npos) return false;
            std::printf("  GameThread gate: 0 pre-ack frames, stale ack rejected, current session accepted\n");
        }
        if (exp.waitStartingFallback) {
            if (JsonGetStr(startResp, "state") != "starting") return false;
            Sleep(190);
            std::string fbReply;
            const uint64_t fbDeadline = GetTickCount64() + 5000ull;
            while (PipeRpcCall(R"({"op":"status"})", fbReply) &&
                   JsonGetStr(fbReply, "state") == "starting" &&
                   GetTickCount64() < fbDeadline)
            {
                Sleep(20);
            }
            if (JsonGetStr(fbReply, "state") != "recording") {
                std::printf("  ASSERT FAILED: expected probe_hdr fallback to recording, got %s\n", fbReply.c_str());
                std::string stopTmp;
                (void)PipeRpcCall(R"({"op":"stop","timeout_ms":10000})", stopTmp);
                return false;
            }
            std::printf("  No-tick probe_hdr fallback: cleanly entered recording without engine_ack_timeout\n");
        }
        if (exp.stall) {
            std::wstring eventName = L"Local\\UECaptureBenchStall" + std::to_wstring(GetCurrentProcessId());
            HANDLE entered = CreateEventW(nullptr, TRUE, FALSE, eventName.c_str());
            SetEnvironmentVariableW(L"UECAP_BENCH_STALL_EVENT", eventName.c_str());
            std::thread render([&] {
                for (uint32_t f = 0; f < totalFrames; ++f) {
                    uint64_t elapsed = 0;
                    renderOneFrame(f, totalFrames, elapsed);
                }
            });
            bool childStalled = WaitForSingleObject(entered, 6000) == WAIT_OBJECT_0;
            if (!wcscmp(exp.stall, L"stall_writer")) Sleep(350);
            const auto t0 = GetTickCount64();
            std::string status;
            PipeRpcCall(R"({"op":"stop","timeout_ms":150})", status);
            PipeRpcCall(R"({"op":"wait","timeout_ms":4000})", status);
            render.join();
            auto ms = GetTickCount64() - t0;
            CloseHandle(entered);
            SetEnvironmentVariableW(L"UECAP_BENCH_STALL_EVENT", nullptr);
            std::printf("  Cancellation: child_stalled=%d, stop_to_terminal_ms=%llu, state=%s\n", childStalled, ms,
                        JsonGetStr(status, "state").c_str());
            return childStalled && ms < 4000 && JsonGetStr(status, "state") == "failed";
        }
        std::vector<uint64_t> presentLatencies;
        presentLatencies.reserve(totalFrames);

        const bool realtime = std::strcmp(pacingMode, "realtime") == 0;
        std::ofstream reference;
        if (realtime) {
            auto path = std::filesystem::path(std::u8string(sessionOutMp4.begin(), sessionOutMp4.end()));
            reference.open(path.concat(L".qpc.txt"));
        }
        uint64_t firstAfterSkip = 0;
        uint64_t tStart = BenchQpcUs();
        for (uint32_t f = 0; f < totalFrames; ++f) {
            if (exp.switchToHdr10OnSkip && exp.skip > 0 && f == exp.skip) {
                waitFence(fv);
                currentFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
                UINT masks[kBufCount] = { 1, 1, 1 };
                IUnknown* qs[kBufCount] = { queue, queue, queue };
                if (FAILED(sc->ResizeBuffers1(kBufCount, curW, curH, currentFormat, 0, masks, qs)) ||
                    FAILED(sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)))
                {
                    return false;
                }
            }
            if (allowResize && f == totalFrames / 2) {
                waitFence(fv);
                curW = (exp.resizeTargetW > 0) ? exp.resizeTargetW : (w + 128);
                curH = (exp.resizeTargetH > 0) ? exp.resizeTargetH : (h + 64);
                HRESULT rhr = S_OK;
                if (exp.switchToSdr) currentFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
                if (exp.useResizeBuffers1) {
                    UINT masks[kBufCount] = { 1, 1, 1 };
                    IUnknown* qs[kBufCount] = { queue, queue, queue };
                    rhr = sc->ResizeBuffers1(kBufCount, curW, curH, currentFormat, 0, masks, qs);
                } else {
                    rhr = sc->ResizeBuffers(kBufCount, curW, curH, currentFormat, 0);
                }
                std::printf("  Mid-stream %s(%ux%u) -> hr=0x%08X\n",
                    exp.useResizeBuffers1 ? "ResizeBuffers1" : "ResizeBuffers",
                    curW, curH, static_cast<unsigned>(rhr));
                if (FAILED(rhr)) return false;
                if (exp.switchToSdr && FAILED(sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709))) return false;
            }

            if (std::strcmp(pacingMode, "realtime") == 0) {
                if (exp.simulateHitchMs > 0 && f == totalFrames / 2) {
                    Sleep(exp.simulateHitchMs);
                } else if (f > 0) {
                    Sleep(18 + (f * 11) % 27);
                }
            }

            if (f && exp.delayBetweenFrames) Sleep(exp.delayBetweenFrames);
            if (fnTick) fnTick();
            uint64_t pUs = 0;
            const auto before = BenchQpcUs();
            renderOneFrame(f, totalFrames, pUs);
            const auto after = BenchQpcUs();
            if (realtime || (exp.skip && f == exp.skip)) {
                std::string status;
                double qpc = 0, count = 0;
                if (!PipeRpcCall(R"({"op":"status"})", status) || !JsonGetDouble(status, "last_submit_qpc_us", qpc) ||
                    !JsonGetDouble(status, "submitted_frames", count) || count != f + 1 ||
                    uint64_t(qpc) < before || uint64_t(qpc) > after) {
                    std::printf("  Missing source QPC at frame %u: %s\n", f, status.c_str());
                    PipeRpcCall(R"({"op":"stop","timeout_ms":12000})", status);
                    std::printf("  After source failure: %s\n", status.c_str());
                    return false;
                }
                if (realtime) reference << uint64_t(qpc) << '\n';
                else firstAfterSkip = uint64_t(qpc);
            }
            presentLatencies.push_back(pUs);
        }

        double recSec = static_cast<double>(BenchQpcUs() - tStart) / 1000000.0;
        std::string stopStr;
        if (!PipeRpcCall("{\"op\":\"stop\",\"timeout_ms\":12000}", stopStr)) {
            std::printf("  PipeRpcCall(stop) failed!\n");
            return false;
        }

        if (realtime) reference.close();
        std::sort(presentLatencies.begin(), presentLatencies.end());
        uint64_t p50 = presentLatencies[presentLatencies.size() / 2];
        uint64_t p95 = presentLatencies[(presentLatencies.size() * 95) / 100];
        uint64_t p99 = presentLatencies[(presentLatencies.size() * 99) / 100];

        const auto probe = QueryFfprobeSummary(sessionOutMp4);
        std::printf("  stop (baseline=%.1f fps | recorded=%.1f fps | Present p50=%lluus p95=%lluus p99=%lluus | ffprobe=%d cs=%s trc=%s dur=%.3fs)\n  status -> %s\n",
            baselineFps, totalFrames / std::max(0.0001, recSec),
            static_cast<unsigned long long>(p50),
            static_cast<unsigned long long>(p95),
            static_cast<unsigned long long>(p99),
            probe.frames, probe.colorSpace.c_str(), probe.colorTrc.c_str(), probe.duration, stopStr.c_str());

        bool okVal = false, zcVal = false, cqVal = false, spVal = false, telValid = false;
        double encFrames = -1, expFrames = -1, skips = -1, devHr = -1, luma = 0.0, mad = 0.0;
        JsonGetBool(stopStr, "ok", okVal);
        JsonGetBool(stopStr, "zero_copy_active", zcVal);
        JsonGetBool(stopStr, "copy_queue_used", cqVal);
        JsonGetBool(stopStr, "gpu_semiplanar_used", spVal);
        JsonGetBool(stopStr, "telemetry_valid", telValid);
        JsonGetDouble(stopStr, "encoded_frames", encFrames);
        JsonGetDouble(stopStr, "expected_frames", expFrames);
        JsonGetDouble(stopStr, "ring_skips", skips);
        JsonGetDouble(stopStr, "device_removed_hr", devHr);
        JsonGetDouble(stopStr, "luma_mean", luma);
        JsonGetDouble(stopStr, "peak_motion_mad", mad);
        std::string stateStr = JsonGetStr(stopStr, "state");

        if (exp.expectSwapColorSpace >= 0) {
            double scCs = -1;
            if (!JsonGetDouble(stopStr, "swapchain_colorspace", scCs) || static_cast<int>(scCs) != exp.expectSwapColorSpace) {
                std::printf("  ASSERT FAILED: swapchain_colorspace=%.0f expected=%d\n", scCs, exp.expectSwapColorSpace);
                return false;
            }
        }
        if (!okVal || stateStr != "completed" || static_cast<int>(devHr) != 0 || static_cast<int>(skips) != 0) {
            std::printf("  ASSERT FAILED: ok=%d state=%s devHr=%.0f skips=%.0f\n", okVal ? 1 : 0, stateStr.c_str(), devHr, skips);
            return false;
        }
        if (exp.skip) {
            double origin = 0;
            if (!JsonGetDouble(stopStr, "first_video_qpc_us", origin) || uint64_t(origin) != firstAfterSkip) return false;
        }
        const uint32_t expected = totalFrames - exp.skip;
        if (exp.delayBetweenFrames && exp.expectZeroCopy) {
            double split = 0, rate = 0;
            if (!JsonGetDouble(stopStr, "split_encode_mode", split) || split != 15 ||
                !JsonGetDouble(stopStr, "bound_submit_fps", rate) || rate <= 0 || rate > 20) return false;
        }
        if (exp.preferredVendor) {
            double vendor = 0;
            if (!JsonGetDouble(stopStr, "vendor_id", vendor) || UINT(vendor) != exp.preferredVendor ||
                JsonGetStr(stopStr, "active_encoder") != "hevc_qsv") return false;
        }
        if (exp.expectAutomaticSplit && exp.expectZeroCopy) {
            double engines = 0, active = 0, rate = 0;
            JsonGetDouble(stopStr, "nvenc_engines", engines);
            JsonGetDouble(stopStr, "split_encode_mode", active);
            JsonGetDouble(stopStr, "bound_submit_fps", rate);
            if (engines >= 2 && active != 2) {
                std::printf("  ASSERT FAILED: measured rate %.1f and %.0f NVENC engines, split %.0f\n", rate, engines, active);
                return false;
            }
        }
        if (std::strcmp(pacingMode, "realtime") != 0) {
            if (static_cast<uint32_t>(encFrames + 0.5) != expected ||
                static_cast<uint32_t>(expFrames + 0.5) != expected ||
                probe.frames != static_cast<int>(expected))
            {
                std::printf("  ASSERT FAILED: expected %u frames, got expected=%.0f encoded=%.0f ffprobe=%d\n",
                    expected, expFrames, encFrames, probe.frames);
                return false;
            }
        } else {
            if (probe.frames != static_cast<int>(encFrames + 0.5) || probe.duration < 0.25) {
                std::printf("  ASSERT FAILED: realtime VFR mismatch encoded=%.0f ffprobe=%d dur=%.3f\n",
                    encFrames, probe.frames, probe.duration);
                return false;
            }
        }
        if (exp.expectZeroCopy && !zcVal) {
            std::printf("  ASSERT FAILED: expected zero_copy_active=true, fallback=%s\n", JsonGetStr(stopStr, "zerocopy_fallback_reason").c_str());
            return false;
        }
        if (!exp.expectZeroCopy && zcVal) {
            std::printf("  ASSERT FAILED: expected zero_copy_active=false\n");
            return false;
        }
        if (exp.expectCopyQueue && !cqVal) {
            std::printf("  ASSERT FAILED: expected copy_queue_used=true\n");
            return false;
        }
        if (exp.expectSemiPlanar && !spVal) {
            std::printf("  ASSERT FAILED: expected gpu_semiplanar_used=true\n");
            return false;
        }
        if (exp.expectTelemetry && (!telValid || luma < 5.0 || mad < 0.05)) {
            std::printf("  ASSERT FAILED: telemetry invalid (valid=%d luma=%.2f mad=%.2f)\n", telValid ? 1 : 0, luma, mad);
            return false;
        }
        if (!exp.expectColorSpace.empty() && probe.colorSpace != exp.expectColorSpace) {
            std::printf("  ASSERT FAILED: expected color_space=%s, got %s\n", exp.expectColorSpace.c_str(), probe.colorSpace.c_str());
            return false;
        }
        if (!exp.expectColorTrc.empty() && probe.colorTrc != exp.expectColorTrc) {
            std::printf("  ASSERT FAILED: expected color_transfer=%s, got %s\n", exp.expectColorTrc.c_str(), probe.colorTrc.c_str());
            return false;
        }
        const wchar_t* pattern = exp.pqDowngrade ? L"pq_to_sdr" : exp.switchToSdr ? L"locked_pq" : exp.skip ? L"skip" : L"marker";
        return VerifyRecording(sessionOutMp4, pattern, expected, realtime ? L"vfr" : L"cfr");
    };

    bool pass = executeOneSession(outMp4, resizeMidway);
    if (pass && exp.runBackToBackSecond) {
        std::string secondMp4 = outMp4.substr(0, outMp4.size() - 4) + "_session2.mp4";
        pass = executeOneSession(secondMp4, false);
    }

    waitFence(fv);
    CloseHandle(fEvt);
    fence->Release();
    cmdList->Release();
    for (UINT i = 0; i < kBufCount; ++i) cmdAllocs[i]->Release();
    rtvHeap->Release();
    sc->Release();
    if (idleAuxQueue) idleAuxQueue->Release();
    queue->Release();
    dev->Release();
    fac->Release();
    DestroyWindow(hwnd);
    return pass;
}

template <typename Check>
bool WithPausedGpuQueue(ID3D12Device* device, ID3D12CommandQueue* queue, Check&& check) {
    Microsoft::WRL::ComPtr<ID3D12Fence> gate;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)))) return false;
    HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!release) return false;
    if (FAILED(queue->Wait(gate.Get(), 1))) { CloseHandle(release); return false; }
    bool expired = false;
    std::thread watchdog([&] {
        expired = WaitForSingleObject(release, 12000) != WAIT_OBJECT_0;
        gate->Signal(1);
    });
    const bool passed = check();
    SetEvent(release);
    watchdog.join();
    CloseHandle(release);
    return passed && !expired;
}

// Simulates UE4SS late-load (late-attach dual-queue + `Safety #6`):
// Creates `ID3D12Device` + TWO `DIRECT` queues (`idleAuxQueue` + `activeRhiQueue`) + `IDXGISwapChain3` BEFORE loading `ue_capture.dll`!
bool RunLateAttachMultiQueueD3D12Test(
    const std::wstring& dllPath,
    PFN_uecap_init&     outFnInit,
    PFN_uecap_shut&     outFnShut,
    PFN_uecap_cmd&      outFnCmd,
    PFN_uecap_tick&     outFnTick,
    HMODULE&            outHDll,
    uint32_t            w,
    uint32_t            h,
    bool                expectZeroCopy,
    const std::string&  outMp4)
{
    std::printf("\n[BENCH] === Pre-Init Late-Attach D3D12 Multi-DIRECT-Queue Proof Test (%ux%u) ===\n", w, h);

    HWND hwnd = CreateHiddenRenderWindow(static_cast<int>(w), static_cast<int>(h));
    IDXGIFactory4* fac = nullptr;
    CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&fac));
    ID3D12Device* dev = nullptr;
    D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&dev));

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* idleAuxQueue   = nullptr;
    ID3D12CommandQueue* activeRhiQueue = nullptr;
    dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&idleAuxQueue));
    dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&activeRhiQueue));

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width       = w;
    sd.Height      = h;
    sd.Format      = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc  = { 1, 0 };
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;
    sd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    // SwapChain is created BEFORE `LoadLibraryW("ue_capture.dll")` — `CreateSwapChainForHwnd` hook NEVER saw it!
    IDXGISwapChain1* sc1 = nullptr;
    fac->CreateSwapChainForHwnd(activeRhiQueue, hwnd, &sd, nullptr, nullptr, &sc1);
    IDXGISwapChain3* sc = nullptr;
    sc1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&sc));
    sc1->Release();

    // NOW load `ue_capture.dll` (exact match to UE4SS Lua `package.loadlib` late initialization!)
    outHDll = LoadLibraryW(dllPath.c_str());
    if (!outHDll) return false;
    outFnInit = reinterpret_cast<PFN_uecap_init>(GetProcAddress(outHDll, "uecap_initialize"));
    outFnShut = reinterpret_cast<PFN_uecap_shut>(GetProcAddress(outHDll, "uecap_shutdown"));
    outFnCmd  = reinterpret_cast<PFN_uecap_cmd >(GetProcAddress(outHDll, "uecap_command_json"));
    outFnTick = reinterpret_cast<PFN_uecap_tick>(GetProcAddress(outHDll, "uecap_notify_game_tick"));
    if (!outFnInit || !outFnInit(nullptr)) return false;

    D3D12_DESCRIPTOR_HEAP_DESC rhd{};
    rhd.NumDescriptors = 3;
    rhd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    dev->CreateDescriptorHeap(&rhd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&rtvHeap));
    UINT rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cl));
    cl->Close();

    // Submit once on `idleAuxQueue` AFTER hooks are active so BOTH `idleAuxQueue` and `activeRhiQueue` are in `m_seenQueues`!
    ID3D12CommandList* auxLists[1] = { cl };
    idleAuxQueue->ExecuteCommandLists(1, auxLists);

    ID3D12Fence* fence = nullptr;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    HANDLE fEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t fv = 0;

    if (FAILED(idleAuxQueue->Signal(fence, ++fv)) || FAILED(fence->SetEventOnCompletion(fv, fEvt)) ||
        WaitForSingleObject(fEvt, 2000) != WAIT_OBJECT_0) return false;
    ID3D12CommandAllocator* auxAlloc = nullptr;
    ID3D12GraphicsCommandList* auxList = nullptr;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&auxAlloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, auxAlloc, nullptr, IID_PPV_ARGS(&auxList))) ||
        FAILED(auxList->Close())) return false;
    bool bothActive = false;
    auto awaitRender = [&] {
        return SUCCEEDED(fence->SetEventOnCompletion(fv, fEvt)) && WaitForSingleObject(fEvt, 2000) == WAIT_OBJECT_0;
    };
    auto renderSyncFrame = [&](uint32_t f, bool waitForGpu = true) {
        if (bothActive) {
            ID3D12CommandList* empty[] = {auxList};
            idleAuxQueue->ExecuteCommandLists(1, empty);
            idleAuxQueue->Signal(fence, ++fv);
            fence->SetEventOnCompletion(fv, fEvt);
            WaitForSingleObject(fEvt, 2000);
        }
        UINT bbIdx = sc->GetCurrentBackBufferIndex();
        ID3D12Resource* bb = nullptr;
        sc->GetBuffer(bbIdx, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&bb));
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(bbIdx) * rtvStep;
        dev->CreateRenderTargetView(bb, nullptr, rtv);
        alloc->Reset();
        cl->Reset(alloc, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = bb;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cl->ResourceBarrier(1, &b);
        float c[4] = { 0.2f + 0.6f * ((f % 30) / 30.0f), 0.5f, 0.8f, 1.0f };
        cl->ClearRenderTargetView(rtv, c, 0, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cl->ResourceBarrier(1, &b);
        cl->Close();
        ID3D12CommandList* ls[1] = { cl };
        activeRhiQueue->ExecuteCommandLists(1, ls);
        bb->Release();
        sc->Present(0, 0);
        activeRhiQueue->Signal(fence, ++fv);
        if (waitForGpu) awaitRender();
    };

    // 3+ idle gameplay frames establish `dxgi_present_queue` witness across all 3 backbuffers (`0..2`)!
    for (uint32_t wf = 0; wf < 5; ++wf) renderSyncFrame(wf);

    std::string idleStatus;
    PipeRpcCall(R"({"op":"status"})", idleStatus);
    const std::string idleProof = JsonGetStr(idleStatus, "queue_proof_mode");
    std::printf("  Idle late-attach queue_proof_mode=%s\n", idleProof.c_str());

    std::string escPath;
    for (char c : outMp4) { if (c == '\\') escPath += "\\\\"; else escPath.push_back(c); }
    std::string startResp;
    PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escPath + "\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":true}", startResp);
    bool noCircularDeadlock = false;
    for (uint32_t f = 0; f < 30; ++f) {
        if (f != 2) { renderSyncFrame(f); continue; }
        // `P1 #1` Regression Check: `idleAuxQueue` waits on a game fence that `activeRhiQueue` ONLY signals AFTER `Present`!
        // Any cross-queue pre-Present `idleAuxQueue->Signal` -> `activeRhiQueue->Wait` injection would circular-deadlock here.
        Microsoft::WRL::ComPtr<ID3D12Fence> postPresentGameFence, peerDone;
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&postPresentGameFence))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&peerDone)))) return false;
        if (FAILED(idleAuxQueue->Wait(postPresentGameFence.Get(), 1)) ||
            FAILED(idleAuxQueue->Signal(peerDone.Get(), 1))) return false;
        renderSyncFrame(f, false);
        if (FAILED(activeRhiQueue->Signal(postPresentGameFence.Get(), 1)) ||
            FAILED(peerDone->SetEventOnCompletion(1, fEvt))) return false;
        noCircularDeadlock = (WaitForSingleObject(fEvt, 2000) == WAIT_OBJECT_0) && awaitRender();
    }
    std::printf("  Post-Present auxiliary queue dependency (zero circular deadlock)=%d\n", noCircularDeadlock);
    std::string stopStr;
    PipeRpcCall("{\"op\":\"stop\",\"timeout_ms\":12000}", stopStr);

    const auto probe = QueryFfprobeSummary(outMp4);
    std::string qProof = JsonGetStr(stopStr, "queue_proof_mode");
    std::printf("  late-attach stop (queue_proof=%s ffprobe=%d) -> %s\n", qProof.c_str(), probe.frames, stopStr.c_str());

    auto rejectsQueue = [&](bool strict, bool disableWitness, const char* reason) {
        std::string response;
        std::string request = "{\"op\":\"start\",\"output_path\":\"" + escPath + ".rejected.mp4\",\"zero_copy\":false";
        if (strict) request += ",\"require_proven_queue\":true";
        if (disableWitness) request += ",\"disable_dxgi_witness\":true";
        request += "}";
        if (!PipeRpcCall(request, response) || response.find("\"ok\":true") == std::string::npos) return false;
        for (unsigned i = 0; i < 4; ++i) renderSyncFrame(i);
        if (!PipeRpcCall(R"({"op":"stop","timeout_ms":4000})", response)) return false;
        double frames = -1;
        bool rejected = JsonGetStr(response, "state") == "failed" && JsonGetStr(response, "last_error") == reason &&
            JsonGetDouble(response, "encoded_frames", frames) && frames == 0 && dev->GetDeviceRemovedReason() == S_OK;
        std::printf("  Queue gate %s rejected=%d encoded=%.0f device=0x%08X\n", reason, rejected, frames, unsigned(dev->GetDeviceRemovedReason()));
        return rejected;
    };
    std::string timeoutReply;
    PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escPath + ".timeout.mp4\",\"zero_copy\":false,"
        "\"engine_capture_options\":{\"fixed_fps\":30},\"engine_ack_timeout_ms\":150}", timeoutReply);
    renderSyncFrame(0);
    PipeRpcCall(R"({"op":"wait","timeout_ms":4000})", timeoutReply);
    const bool ackTimeout = JsonGetStr(timeoutReply, "state") == "failed" &&
                            JsonGetStr(timeoutReply, "last_error") == "engine_ack_timeout";
    std::printf("  Missing GameThread acknowledgement timed out=%d\n", ackTimeout);
    const bool windowRestored = VerifyWindowRestore(hwnd);
    const auto tailRequest = "{\"op\":\"start\",\"output_path\":\"" + escPath + ".tail.mp4\",\"zero_copy\":false,\"strict_no_drop\":true}";
    std::string tail;
    bool tailStarted = PipeRpcCall(tailRequest, tail) && JsonGetStr(tail, "state") == "recording";
    const UINT newWidth = w - 2;
    const bool guarded = tailStarted && WithPausedGpuQueue(dev, activeRhiQueue, [&] {
        renderSyncFrame(0, false);
        const auto start = GetTickCount64();
        const HRESULT resize = sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags);
        const auto ms = GetTickCount64() - start;
        DXGI_SWAP_CHAIN_DESC1 old{};
        const bool oldBuffers = SUCCEEDED(sc->GetDesc1(&old)) && old.Width == w;
        const bool stopped = PipeRpcCall(R"({"op":"stop","timeout_ms":8000})", tail);
        double expected = -1, encoded = -1;
        const bool counts = JsonGetDouble(tail, "expected_frames", expected) && JsonGetDouble(tail, "encoded_frames", encoded);
        const auto reason = JsonGetStr(tail, "stop_reason");
        std::printf("  Inbound GPU interlock: resize_hr=0x%08X wait_ms=%llu old_buffers=%d tail=%s expected=%.0f encoded=%.0f\n",
            unsigned(resize), ms, oldBuffers, reason.c_str(), expected, encoded);
        return resize == DXGI_ERROR_WAS_STILL_DRAWING && ms >= 2800 && oldBuffers && stopped && counts &&
               JsonGetStr(tail, "state") == "failed" && reason == "tail_drain_failed" && expected == 1 && encoded == 0;
    });
    const bool resumed = awaitRender() && SUCCEEDED(sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags)) &&
                         dev->GetDeviceRemovedReason() == S_OK;
    std::printf("  Resize after GPU release=%d\n", resumed);
    const bool strictRejected = rejectsQueue(true, false, "unproven_swapchain_queue");
    bothActive = true;
    const bool ambiguousRejected = rejectsQueue(false, true, "ambiguous_multi_active_direct_queues");
    bothActive = false;

    // Streamline / FSR3 Late-Attach Dual-Active `DIRECT` Queue Capture (dual-queue present regression test):
    // `idleAuxQueue` acts as UE5 `gameRhiQueue` rendering an animated ramp into an offscreen proxy texture + GPU fence,
    // while `activeRhiQueue` acts as `slPresentQueue` waiting on the GPU fence, blitting into `sc->GetBuffer(bbIdx)`, and presenting!
    bool slDualQueueOk = false;
    {
        D3D12_HEAP_PROPERTIES defHp{};
        defHp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC prd{};
        prd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        prd.Width            = newWidth;
        prd.Height           = h;
        prd.DepthOrArraySize = 1;
        prd.MipLevels        = 1;
        prd.Format           = sd.Format;
        prd.SampleDesc       = { 1, 0 };
        prd.Flags            = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        Microsoft::WRL::ComPtr<ID3D12Resource> slProxyTex;
        D3D12_DESCRIPTOR_HEAP_DESC srhd{};
        srhd.NumDescriptors = 1;
        srhd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> slRtvHeap;
        Microsoft::WRL::ComPtr<ID3D12Fence> slGpuHandoffFence;
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> slRhiAlloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> slRhiList;
        uint64_t slHandoffFv = 0;

        if (SUCCEEDED(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &prd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&slProxyTex))) &&
            SUCCEEDED(dev->CreateDescriptorHeap(&srhd, IID_PPV_ARGS(&slRtvHeap))) &&
            SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slGpuHandoffFence))) &&
            SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slRhiAlloc))) &&
            SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slRhiAlloc.Get(), nullptr, IID_PPV_ARGS(&slRhiList))) &&
            SUCCEEDED(slRhiList->Close()))
        {
            D3D12_CPU_DESCRIPTOR_HANDLE slRtv = slRtvHeap->GetCPUDescriptorHandleForHeapStart();
            dev->CreateRenderTargetView(slProxyTex.Get(), nullptr, slRtv);

            auto renderStreamlineDualQueueFrame = [&](uint32_t f) -> bool {
                // 1. Game RHI Queue (`idleAuxQueue`) renders animated color into offscreen `slProxyTex`
                if (FAILED(slRhiAlloc->Reset()) || FAILED(slRhiList->Reset(slRhiAlloc.Get(), nullptr))) return false;
                const float c[4] = {
                    0.12f + 0.78f * (static_cast<float>(f % 24) / 23.0f),
                    0.25f + 0.55f * (static_cast<float>((f * 3) % 24) / 23.0f),
                    0.85f - 0.65f * (static_cast<float>(f % 24) / 23.0f),
                    1.0f
                };
                slRhiList->ClearRenderTargetView(slRtv, c, 0, nullptr);
                D3D12_RESOURCE_BARRIER toSrc{};
                toSrc.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                toSrc.Transition.pResource   = slProxyTex.Get();
                toSrc.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                toSrc.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                toSrc.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                slRhiList->ResourceBarrier(1, &toSrc);
                if (FAILED(slRhiList->Close())) return false;
                ID3D12CommandList* rhiLists[1] = { slRhiList.Get() };
                idleAuxQueue->ExecuteCommandLists(1, rhiLists);
                const uint64_t handoffVal = ++slHandoffFv;
                if (FAILED(idleAuxQueue->Signal(slGpuHandoffFence.Get(), handoffVal))) return false;

                // 2. Streamline Present Queue (`activeRhiQueue`) GPU-waits on `slGpuHandoffFence`, blits to swapchain backbuffer, and Presents!
                if (FAILED(activeRhiQueue->Wait(slGpuHandoffFence.Get(), handoffVal))) return false;
                const UINT bbIdx = sc->GetCurrentBackBufferIndex();
                Microsoft::WRL::ComPtr<ID3D12Resource> bb;
                if (FAILED(sc->GetBuffer(bbIdx, IID_PPV_ARGS(&bb))) || !bb) return false;
                if (FAILED(alloc->Reset()) || FAILED(cl->Reset(alloc, nullptr))) return false;

                D3D12_RESOURCE_BARRIER bIn{};
                bIn.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                bIn.Transition.pResource   = bb.Get();
                bIn.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                bIn.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                bIn.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                cl->ResourceBarrier(1, &bIn);
                cl->CopyResource(bb.Get(), slProxyTex.Get());

                D3D12_RESOURCE_BARRIER bOut[2]{};
                bOut[0]                        = bIn;
                bOut[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                bOut[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
                bOut[1]                        = toSrc;
                bOut[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bOut[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
                cl->ResourceBarrier(2, bOut);
                if (FAILED(cl->Close())) return false;

                ID3D12CommandList* slLists[1] = { cl };
                activeRhiQueue->ExecuteCommandLists(1, slLists);
                bb.Reset();
                sc->Present(0, 0);
                if (FAILED(activeRhiQueue->Signal(fence, ++fv)) || !awaitRender()) return false;
                return true;
            };

            std::string slMp4 = outMp4 + ".sl_dual_late.mp4";
            {
                const size_t sep = outMp4.find_last_of("\\/");
                if (sep != std::string::npos) {
                    slMp4 = outMp4.substr(0, sep + 1) + "test0b_sl_dual_queue_d3d12.mp4";
                }
            }
            std::string escSl;
            for (char ch : slMp4) { if (ch == '\\') escSl += "\\\\"; else escSl.push_back(ch); }

            // Reset via ResizeBuffers1 -> plain ResizeBuffers so `witnessedMask` starts at 0, then 3 dual-active idle frames witness all 3 buffers!
            {
                const UINT clrMasks[3] = { 1, 1, 1 };
                IUnknown* clrQs[3] = { activeRhiQueue, activeRhiQueue, activeRhiQueue };
                sc->ResizeBuffers1(sd.BufferCount, newWidth, h, sd.Format, sd.Flags, clrMasks, clrQs);
            }
            sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags);
            for (uint32_t wf = 0; wf < 3; ++wf) renderStreamlineDualQueueFrame(wf);

            std::string slStart, slStop;
            if (PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escSl +
                            "\",\"fps\":60,\"pacing\":\"game_tick\",\"strict_no_drop\":false,\"codec\":\"hevc\",\"zero_copy\":" +
                            (expectZeroCopy ? "true}" : "false}"), slStart) &&
                slStart.find("\"ok\":true") != std::string::npos)
            {
                for (uint32_t f = 0; f < 24; ++f) {
                    if (f == 12) {
                        // `UC-5` regression check: mid-recording plain `IDXGISwapChain::ResizeBuffers` MUST preserve
                        // uniform `dxgi_present_queue` witness without dropping to `unproven` or losing game ticks!
                        if (FAILED(sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags))) {
                            slDualQueueOk = false;
                            break;
                        }
                    }
                    if (outFnTick) outFnTick();
                    renderStreamlineDualQueueFrame(f);
                }
                PipeRpcCall(R"({"op":"stop","timeout_ms":12000})", slStop);
                bool slOk = false;
                double slEnc = -1, slDrop = -1;
                JsonGetBool(slStop, "ok", slOk);
                JsonGetDouble(slStop, "encoded_frames", slEnc);
                JsonGetDouble(slStop, "dropped_frames", slDrop);
                const std::string slProof = JsonGetStr(slStop, "queue_proof_mode");
                slDualQueueOk = slOk && slProof == "dxgi_present_queue" && slEnc == 24.0 && slDrop == 0.0 &&
                                VerifyRecording(slMp4, L"unique", 24, L"cfr") && dev->GetDeviceRemovedReason() == S_OK;
                std::printf("  Streamline dual-active DIRECT queues late-attach + mid-ResizeBuffers: ok=%d proof=%s encoded=%.0f dropped=%.0f\n",
                    slDualQueueOk ? 1 : 0, slProof.c_str(), slEnc, slDrop);
            }
        }
    }

    // Streamline `IID_SlGetNativeInterface` (`{0xadec44e2-61f0-45c3-ad9f-1b37379284ff}`) proxy unwrapping & zero-refleak check:
    bool slProxyUnwrapOk = false;
    {
        struct SlMockQueueProxy final : public IUnknown {
            ID3D12CommandQueue* native       = nullptr;
            std::atomic<ULONG>  refs{ 1 };
            uint32_t            slNativeHits = 0;

            explicit SlMockQueueProxy(ID3D12CommandQueue* q) : native(q) {}

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
                if (!ppv) return E_POINTER;
                *ppv = nullptr;
                constexpr GUID kSlNativeIid{0xadec44e2, 0x61f0, 0x45c3, {0xad, 0x9f, 0x1b, 0x37, 0x37, 0x92, 0x84, 0xff}};
                if (IsEqualGUID(riid, __uuidof(IUnknown))) {
                    *ppv = static_cast<IUnknown*>(this);
                    AddRef();
                    return S_OK;
                }
                if (IsEqualGUID(riid, kSlNativeIid)) {
                    ++slNativeHits;
                    return native->QueryInterface(__uuidof(IUnknown), ppv);
                }
                return native->QueryInterface(riid, ppv);
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
            ULONG STDMETHODCALLTYPE Release() override { return --refs; }
        };

        // Start from a clean zero-ref baseline (ResizeBuffers1 -> plain ResizeBuffers clears both `bufferQueues` and `witnessedQueues`):
        {
            const UINT clrMasks[3] = { 1, 1, 1 };
            IUnknown* clrQs[3] = { activeRhiQueue, activeRhiQueue, activeRhiQueue };
            sc->ResizeBuffers1(sd.BufferCount, newWidth, h, sd.Format, sd.Flags, clrMasks, clrQs);
        }
        sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags);
        activeRhiQueue->AddRef();
        const ULONG baseNativeRefs = activeRhiQueue->Release();

        SlMockQueueProxy proxyQ(activeRhiQueue);
        const UINT masks[3] = { 1, 1, 1 };
        IUnknown* proxyArr[3] = { &proxyQ, &proxyQ, &proxyQ };
        const HRESULT r1Hr = sc->ResizeBuffers1(sd.BufferCount, newWidth, h, sd.Format, sd.Flags, masks, proxyArr);
        // While `resize_buffers1` is active, `m_scMap` holds 3 refs on unwrapped `activeRhiQueue` and ZERO refs on `proxyQ`!
        const ULONG midProxyRefs = proxyQ.refs.load();
        std::string r1Start, r1Status;
        const std::string r1Mp4 = outMp4 + ".r1_proxy.mp4";
        std::string escR1;
        for (char ch : r1Mp4) { if (ch == '\\') escR1 += "\\\\"; else escR1.push_back(ch); }
        double r1Enc = -1;
        bool r1CapOk = false;
        if (SUCCEEDED(r1Hr) &&
            PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escR1 + "\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":false,\"require_proven_queue\":true}", r1Start) &&
            r1Start.find("\"ok\":true") != std::string::npos)
        {
            for (uint32_t f = 0; f < 2; ++f) renderSyncFrame(f);
            PipeRpcCall(R"({"op":"stop","timeout_ms":8000})", r1Status);
            JsonGetBool(r1Status, "ok", r1CapOk);
            JsonGetDouble(r1Status, "encoded_frames", r1Enc);
            DeleteFileA(r1Mp4.c_str());
        }
        const std::string r1Proof = JsonGetStr(r1Status, "queue_proof_mode");
        // Reset back via plain ResizeBuffers so `m_scMap` releases its 3 `bufferQueues` references, then verify zero ref leak!
        const HRESULT rPlainHr = sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags);
        activeRhiQueue->AddRef();
        const ULONG afterNativeRefs = activeRhiQueue->Release();
        slProxyUnwrapOk = SUCCEEDED(r1Hr) && SUCCEEDED(rPlainHr) && r1CapOk && r1Enc == 2.0 &&
                          proxyQ.slNativeHits >= 3 && r1Proof == "resize_buffers1" && midProxyRefs == 1 &&
                          proxyQ.refs.load() == 1 && afterNativeRefs == baseNativeRefs;
        std::printf("  Streamline IID_SlGetNativeInterface proxy unwrap: ok=%d hits=%u proof=%s encoded=%.0f midProxyRefs=%lu nativeDelta=%ld\n",
            slProxyUnwrapOk ? 1 : 0, proxyQ.slNativeHits, r1Proof.c_str(), r1Enc,
            static_cast<unsigned long>(midProxyRefs),
            static_cast<long>(afterNativeRefs) - static_cast<long>(baseNativeRefs));
    }

    // `UC-5` mid-session game_tick frame-drop accounting & fail-on-drop integrity gate (`strict_no_drop: false` default vs opt-in lossy):
    bool uc5MidDropGateOk = false;
    {
        const UINT masks1[3] = { 1, 1, 1 };
        IUnknown* nativeQs[3] = { activeRhiQueue, activeRhiQueue, activeRhiQueue };
        const std::string dropFailMp4 = outMp4 + ".uc5_drop_fail.mp4";
        const std::string dropAllowMp4 = outMp4 + ".uc5_drop_allow.mp4";
        std::string escFail, escAllow;
        for (char ch : dropFailMp4)  { if (ch == '\\') escFail  += "\\\\"; else escFail.push_back(ch); }
        for (char ch : dropAllowMp4) { if (ch == '\\') escAllow += "\\\\"; else escAllow.push_back(ch); }

        bothActive = true;
        // 1) Partial 1-buffer OR 2-of-3-buffer witness (including bufferCount shrink 3 -> 2) MUST NOT be expanded
        //    into a full `dxgi_present_queue` proof by plain `ResizeBuffers`:
        bool partialWitnessGuarded = false;
        if (SUCCEEDED(sc->ResizeBuffers1(sd.BufferCount, newWidth, h, sd.Format, sd.Flags, masks1, nativeQs)) &&
            SUCCEEDED(sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags)))
        {
            renderSyncFrame(0); // Only witnesses 1 of 3 backbuffers
            if (SUCCEEDED(sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags))) {
                std::string pSt;
                PipeRpcCall(R"({"op":"status"})", pSt);
                const std::string liveMode1 = JsonGetStr(pSt, "live_queue_proof_mode");
                // Now witness 2 of 3 backbuffers (`0, 1`) and shrink `BufferCount` from 3 -> 2 via plain `ResizeBuffers(2, ...)`:
                renderSyncFrame(0);
                renderSyncFrame(1);
                bool shrinkGuarded = false;
                bool r1DirectShrinkRewitnessed = false;
                if (SUCCEEDED(sc->ResizeBuffers(2, newWidth, h, sd.Format, sd.Flags))) {
                    std::string pSt2;
                    PipeRpcCall(R"({"op":"status"})", pSt2);
                    shrinkGuarded = (JsonGetStr(pSt2, "live_queue_proof_mode") == "unproven");
                    sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags);
                }
                // Direct `ResizeBuffers1(3, ...)` -> plain `ResizeBuffers(2, ...)` MUST update `bufferCount = 2`
                // so 2 witnessed presents reach `dxgi_present_queue`!
                if (SUCCEEDED(sc->ResizeBuffers1(sd.BufferCount, newWidth, h, sd.Format, sd.Flags, masks1, nativeQs)) &&
                    SUCCEEDED(sc->ResizeBuffers(2, newWidth, h, sd.Format, sd.Flags)))
                {
                    renderSyncFrame(0);
                    renderSyncFrame(1);
                    std::string pSt3;
                    PipeRpcCall(R"({"op":"status"})", pSt3);
                    r1DirectShrinkRewitnessed = (JsonGetStr(pSt3, "live_queue_proof_mode") == "dxgi_present_queue");
                    sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags);
                }
                partialWitnessGuarded = (liveMode1 == "unproven") && shrinkGuarded && r1DirectShrinkRewitnessed;
                std::printf("  UC-5 partial 1-slot & 2-of-3->2 shrink & R1->plain(2) rewitness: ok=%d live_mode1=%s shrink_ok=%d r1_shrink_rewitness=%d\n",
                    partialWitnessGuarded ? 1 : 0, liveMode1.c_str(), shrinkGuarded ? 1 : 0, r1DirectShrinkRewitnessed ? 1 : 0);
            }
        }

        auto runMidDropCase = [&](const std::string& extraFields, uint32_t postFrames, bool expectOk, const char* expectState, const char* expectReason) -> bool {
            if (FAILED(sc->ResizeBuffers1(sd.BufferCount, newWidth, h, sd.Format, sd.Flags, masks1, nativeQs))) return false;
            std::string sResp, stResp;
            if (!PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escFail +
                             "\",\"fps\":60,\"pacing\":\"game_tick\",\"strict_no_drop\":false,\"codec\":\"hevc\",\"zero_copy\":false,\"qp\":15,\"disable_dxgi_witness\":true" +
                             extraFields + "}", sResp) ||
                sResp.find("\"ok\":true") == std::string::npos)
            {
                DeleteFileA(dropFailMp4.c_str());
                return false;
            }
            for (uint32_t f = 0; f < 4; ++f) {
                if (outFnTick) outFnTick();
                renderSyncFrame(f);
            }
            sc->ResizeBuffers(sd.BufferCount, newWidth, h, sd.Format, sd.Flags);
            for (uint32_t f = 0; f < postFrames; ++f) {
                if (outFnTick) outFnTick();
                renderSyncFrame(4 + f);
            }
            PipeRpcCall(R"({"op":"stop","timeout_ms":10000})", stResp);
            DeleteFileA(dropFailMp4.c_str());
            bool stOk = !expectOk;
            double stEnc = -1, stDrop = -1;
            JsonGetBool(stResp, "ok", stOk);
            JsonGetDouble(stResp, "encoded_frames", stEnc);
            JsonGetDouble(stResp, "dropped_frames", stDrop);
            const bool matched = (stOk == expectOk) &&
                                 (JsonGetStr(stResp, "state") == expectState) &&
                                 (!expectReason || JsonGetStr(stResp, "stop_reason") == expectReason) &&
                                 (stEnc == 4.0) && (stDrop == static_cast<double>(postFrames));
            std::printf("  UC-5 drop gate (%s): ok=%d state=%s reason=%s enc=%.0f drop=%.0f\n",
                extraFields.empty() ? "default" : extraFields.c_str(), matched ? 1 : 0,
                JsonGetStr(stResp, "state").c_str(), JsonGetStr(stResp, "stop_reason").c_str(), stEnc, stDrop);
            return matched;
        };

        // Default, single-flag `allow_frame_drop:true` alone, AND single-flag `fail_on_drop:false` alone MUST ALL fail on `game_tick` drops;
        // ONLY explicit `allow_frame_drop:true` + `fail_on_drop:false` together permits lossy completion!
        const bool failGateDefault  = runMidDropCase("", 4, false, "failed", "frames_dropped");
        const bool failSingleAllow  = runMidDropCase(",\"allow_frame_drop\":true", 2, false, "failed", "frames_dropped");
        const bool failSingleNoFail = runMidDropCase(",\"fail_on_drop\":false", 2, false, "failed", "frames_dropped");
        const bool explicitBothOk   = runMidDropCase(",\"allow_frame_drop\":true,\"fail_on_drop\":false", 2, true, "completed", nullptr);
        (void)escAllow;

        bothActive = false;
        // Re-witness swapchain backbuffers cleanly before subsequent tests
        for (uint32_t wf = 0; wf < 3; ++wf) renderSyncFrame(wf);
        uc5MidDropGateOk = partialWitnessGuarded && failGateDefault && failSingleAllow && failSingleNoFail && explicitBothOk;
    }
    auxList->Release();
    auxAlloc->Release();

    CloseHandle(fEvt);
    fence->Release(); cl->Release(); alloc->Release(); rtvHeap->Release();
    sc->Release(); idleAuxQueue->Release(); activeRhiQueue->Release(); dev->Release(); fac->Release();
    DestroyWindow(hwnd);

    bool okVal = false, zcVal = false;
    JsonGetBool(stopStr, "ok", okVal);
    JsonGetBool(stopStr, "zero_copy_active", zcVal);
    return (idleProof == "dxgi_present_queue") && noCircularDeadlock && guarded && resumed && windowRestored && ackTimeout &&
           strictRejected && ambiguousRejected && slDualQueueOk && slProxyUnwrapOk && uc5MidDropGateOk &&
           VerifyRecording(outMp4, L"unique", 30, L"cfr") && okVal && (qProof == "dxgi_present_queue") &&
           (probe.frames == 30) && (!expectZeroCopy || zcVal);
}

enum class D11Probe { None, Burst, Paced16, NoMotion, Idle };

bool CheckD3D11Motion(IDXGISwapChain* sc, ID3D11Device* dev, ID3D11DeviceContext* ctx,
                      bool zc, const std::string& path, const std::string& escapedPath,
                      D11Probe probe, bool fp16) {
    const bool trigger = probe == D11Probe::Burst || probe == D11Probe::Paced16;
    const bool idle = probe == D11Probe::Idle;
    std::string reply;
    const std::string start = "{\"op\":\"start\",\"output_path\":\"" + escapedPath +
        "\",\"pacing\":\"every_present\",\"fps\":60,\"low_vram\":true,\"chroma\":\"444\","
        "\"strict_no_drop\":true," +
        (trigger ? "\"trigger_on_motion\":true,\"skip_initial_frames\":4," :
         idle ? "\"stop_on_idle_frames\":3," : "") +
        (zc ? "\"codec\":\"av1\",\"zero_copy\":true}" : "\"codec\":\"hevc\",\"zero_copy\":false}");
    bool ok = false;
    if (!PipeRpcCall(start, reply) || !JsonGetBool(reply, "ok", ok) || !ok) {
        std::printf("Motion start failed: %s\n", reply.c_str());
        return false;
    }
    auto present = [&](float level, unsigned count) {
        for (unsigned i = 0; i < count; ++i) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> bb;
            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
            if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) ||
                FAILED(dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv))) return false;
            const float gray[4] = {level, level, level, 1.f};
            ctx->ClearRenderTargetView(rtv.Get(), gray);
            if (FAILED(sc->Present(0, 0))) return false;
            if (probe != D11Probe::Burst) Sleep(16);
        }
        return true;
    };
    if (!trigger) {
        // Exercise asynchronous telemetry before any blocking drain. Idle counts start at frame 17.
        bool valid = false, active = false;
        const bool sampled = present(.25f, 10) && PipeRpcCall(R"({"op":"status"})", reply) &&
            JsonGetStr(reply, "state") == "recording" && JsonGetBool(reply, "telemetry_valid", valid) && valid &&
            JsonGetBool(reply, "zero_copy_active", active) && active;
        const bool submitted = sampled && (!idle || present(.25f, 10));
        if (idle && submitted) PipeRpcCall(R"({"op":"wait","timeout_ms":5000})", reply);
        const bool stopped = PipeRpcCall(R"({"op":"stop","timeout_ms":12000})", reply);
        double frames = 0;
        const int expected = idle ? 19 : 10;
        ok = submitted && stopped && JsonGetStr(reply, "state") == "completed" &&
             JsonGetStr(reply, "stop_reason") == (idle ? "auto_idle_detected" : "manual_stop") &&
             JsonGetDouble(reply, "encoded_frames", frames) && frames == expected &&
             QueryFfprobeSummary(path).frames == expected;
        std::printf("[D3D11-01] %s paced16 %s telemetry_valid=%s frames=%.0f reason=%s %s\n",
                    fp16 ? "FP16" : "SDR", idle ? "idle" : "nomot", valid ? "true" : "false",
                    frames, JsonGetStr(reply, "stop_reason").c_str(), ok ? "PASS" : reply.c_str());
        return ok;
    }
    auto checkStage = [&](bool waiting) {
        const auto deadline = GetTickCount64() + 4000;
        do {
            double harvested = 0, slots = 0, luma = 0, mad = -1, encoded = -1;
            bool active = false, valid = false;
            if (!PipeRpcCall(R"({"op":"status"})", reply)) return false;
            if (JsonGetStr(reply, "state") != "recording") break;
            if (JsonGetDouble(reply, "harvested_frames", harvested) && harvested >= (waiting ? 5 : 1) &&
                JsonGetBool(reply, "telemetry_valid", valid) && valid == waiting &&
                JsonGetDouble(reply, "encoded_frames", encoded) && encoded == 0 &&
                JsonGetBool(reply, "zero_copy_active", active) && active == zc &&
                JsonGetDouble(reply, "active_ring_slots", slots) && slots == (zc ? 3 : 4) &&
                JsonGetStr(reply, "requested_chroma") == "444" && JsonGetStr(reply, "effective_chroma") == "420" &&
                JsonGetStr(reply, "chroma_fallback_reason") == (zc ? "av1_zerocopy_420_only" : "readback_semiplanar_420_only") &&
                JsonGetDouble(reply, "motion_mad", mad) && mad == 0 &&
                JsonGetDouble(reply, "luma_mean", luma) && (!waiting || !fp16 || luma == 244)) {
                std::printf("[R6-05/06] %s %s slots=%.0f 444->420 reason=%s harvested=%.0f luma=%.0f mad=%.0f\n",
                            zc ? "ZC" : "readback", waiting ? "waiting" : "skip", slots,
                            JsonGetStr(reply, "chroma_fallback_reason").c_str(), harvested, luma, mad);
                return true;
            }
            Sleep(10);
        } while (GetTickCount64() < deadline);
        std::printf("Motion stage failed: %s\n", reply.c_str());
        return false;
    };
    // FP16 scRGB at 200 nits paper white: single ACES gives 244 -> 246,
    // double ACES gives 229 -> 229 and never crosses the default 1.2 MAD gate.
    const bool stages = present(0.f, 4) && checkStage(false) &&
                        present(fp16 ? 4.5f : .25f, 4) && checkStage(true) && present(fp16 ? 5.25f : .75f, 3);
    if (!PipeRpcCall(R"({"op":"stop","timeout_ms":12000})", reply) || !stages) return false;
    double frames = 0, luma = 0, peak = 0;
    ok = JsonGetStr(reply, "state") == "completed" && JsonGetDouble(reply, "encoded_frames", frames) && frames == 3 &&
         JsonGetDouble(reply, "luma_mean", luma) && JsonGetDouble(reply, "peak_motion_mad", peak) &&
         (fp16 ? (luma == 246 && peak == 2) : peak >= 1.2) && QueryFfprobeSummary(path).frames == 3;
    std::printf("[R6-02/06] %s luma=%.0f peak_mad=%.2f frames=%.0f %s\n",
                fp16 ? "FP16 CS_Telemetry11" : zc ? "SDR CS_Telemetry11" : "readback", luma, peak, frames, ok ? "PASS" : reply.c_str());
    return ok;
}

bool RunD3D11Test(
    const char*        title,
    uint32_t           w,
    uint32_t           h,
    uint32_t           totalFrames,
    bool               expectZeroCopy,
    bool               resizeMidway,
    const std::string& outMp4,
    D11Probe           motionProbe = D11Probe::None,
    bool               fp16 = false)
{
    std::printf("\n[BENCH] === %s (%ux%u exact_presents=%u resize=%d) ===\n",
        title, w, h, totalFrames, resizeMidway ? 1 : 0);
    HWND hwnd = CreateHiddenRenderWindow(static_cast<int>(w), static_cast<int>(h));

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount       = 2;
    sd.BufferDesc.Width  = w;
    sd.BufferDesc.Height = h;
    sd.BufferDesc.Format = fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow      = hwnd;
    sd.SampleDesc.Count  = 1;
    sd.Windowed          = TRUE;
    sd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx)))
    {
        DestroyWindow(hwnd);
        return false;
    }

    sc->Present(0, 0);

    std::string escPath;
    for (char c : outMp4) {
        if (c == '\\') escPath += "\\\\";
        else escPath.push_back(c);
    }

    if (motionProbe != D11Probe::None) {
        const bool result = CheckD3D11Motion(sc, dev, ctx, expectZeroCopy, outMp4, escPath, motionProbe, fp16);
        ctx->Release();
        dev->Release();
        sc->Release();
        DestroyWindow(hwnd);
        return result;
    }

    std::string startResp;
    std::string startJson = "{\"op\":\"start\",\"output_path\":\"" + escPath +
                            "\",\"fps\":60,\"codec\":\"hevc\",\"pacing\":\"every_present\",\"qp\":20,\"low_vram\":true," +
                            (expectZeroCopy ? "\"zero_copy\":true}" : "\"zero_copy\":false}");
    if (!PipeRpcCall(startJson, startResp)) return false;
    std::printf("  start (pipe) -> %s\n", startResp.c_str());

    std::string warm;
    double warmSlots = 0;
    const bool prewarmed = PipeRpcCall(R"({"op":"status"})", warm) &&
                           JsonGetDouble(warm, "active_ring_slots", warmSlots);
    for (uint32_t f = 0; f < totalFrames; ++f) {
        if (resizeMidway && f == totalFrames / 2) {
            HRESULT rhr = sc->ResizeBuffers(2, w + 64, h + 32, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
            std::printf("  D3D11 Mid-stream ResizeBuffers(%ux%u) -> hr=0x%08X\n", w + 64, h + 32, static_cast<unsigned>(rhr));
            if (FAILED(rhr)) return false;
        }
        ID3D11Texture2D* bb = nullptr;
        sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb));
        ID3D11RenderTargetView* rtv = nullptr;
        dev->CreateRenderTargetView(bb, nullptr, &rtv);
        float t = static_cast<float>(f) / static_cast<float>(totalFrames);
        float col[4] = { 0.85f * t + 0.1f, 0.35f, 0.9f * (1.0f - t), 1.0f };
        ctx->ClearRenderTargetView(rtv, col);
        rtv->Release();
        bb->Release();
        sc->Present(0, 0);
    }

    std::string stopStr;
    PipeRpcCall("{\"op\":\"stop\",\"timeout_ms\":12000}", stopStr);
    const auto probe = QueryFfprobeSummary(outMp4);
    std::printf("  stop (ffprobe=%d cs=%s) -> %s\n", probe.frames, probe.colorSpace.c_str(), stopStr.c_str());

    ctx->Release();
    dev->Release();
    sc->Release();
    DestroyWindow(hwnd);

    bool okVal = false, zcVal = false, telValid = false;
    double subFrames = -1, encFrames = -1, expFrames = -1, luma = 0.0, mad = 0.0;
    JsonGetBool(stopStr, "ok", okVal);
    JsonGetBool(stopStr, "zero_copy_active", zcVal);
    JsonGetBool(stopStr, "telemetry_valid", telValid);
    JsonGetDouble(stopStr, "submitted_frames", subFrames);
    JsonGetDouble(stopStr, "encoded_frames", encFrames);
    JsonGetDouble(stopStr, "expected_frames", expFrames);
    JsonGetDouble(stopStr, "luma_mean", luma);
    JsonGetDouble(stopStr, "peak_motion_mad", mad);

    double finalSlots = 0;
    if (!prewarmed || !JsonGetDouble(stopStr, "active_ring_slots", finalSlots) ||
        warmSlots != finalSlots || finalSlots != (zcVal ? 3 : 4)) {
        std::printf("  ASSERT FAILED: D3D11 slots prewarm=%.0f final=%.0f\n", warmSlots, finalSlots);
        return false;
    }
    std::printf("[R6-05/06] D3D11 slots prewarm=%.0f final=%.0f\n", warmSlots, finalSlots);
    if (!okVal ||
        static_cast<uint32_t>(subFrames + 0.5) != totalFrames ||
        static_cast<uint32_t>(encFrames + 0.5) != totalFrames ||
        static_cast<uint32_t>(expFrames + 0.5) != totalFrames ||
        probe.frames != static_cast<int>(totalFrames))
    {
        std::printf("  ASSERT FAILED: submitted=%.0f expected=%.0f encoded=%.0f ffprobe=%d target=%u\n",
            subFrames, expFrames, encFrames, probe.frames, totalFrames);
        return false;
    }
    if (probe.colorSpace != "bt709") {
        std::printf("  ASSERT FAILED: expected D3D11 color_space=bt709, got %s\n", probe.colorSpace.c_str());
        return false;
    }
    if (!telValid || luma < 5.0 || mad < 0.05) {
        std::printf("  ASSERT FAILED: expected valid D3D11 telemetry (valid=%d luma=%.2f mad=%.2f)\n", telValid ? 1 : 0, luma, mad);
        return false;
    }
    if (expectZeroCopy && !zcVal) {
        std::printf("  ASSERT FAILED: expected D3D11 Zero-Copy active\n");
        return false;
    }
    return VerifyRecording(outMp4, L"ramp", totalFrames, L"cfr");
}

// Combination Regression Test (`6.2 Sol` Turn 2 Calibration):
// Exercises async NVENC Lookahead (`master_uhq`, `lookahead=2`, holding slots 0 & 1 inside NVENC) combined with
// `max_frames = 2`, `strict_no_drop = true`, and 8 rapid back-to-back `Present`s (frames 2..7 cleared to solid GREEN
// so slots 2..4 are discarded post-boundary while frames 5..7 wrap around onto NVENC-held slots 0 & 1 and wake on `m_sessionStopEvt`)!
bool RunZeroCopyLookaheadStopComboTest(bool useD3D12, uint32_t w, uint32_t h, const std::string& outMp4) {
    std::printf("\n[BENCH] === Test 17%c: %s Zero-Copy Async Lookahead + Strict max_frames=2 Stop + Wrap Guard (%ux%u) ===\n",
        useD3D12 ? 'A' : 'B', useD3D12 ? "D3D12" : "D3D11", w, h);

    HWND hwnd = CreateHiddenRenderWindow(static_cast<int>(w), static_cast<int>(h));
    std::string escPath;
    for (char c : outMp4) {
        if (c == '\\') escPath += "\\\\";
        else escPath.push_back(c);
    }

    const std::string startJson =
        "{\"op\":\"start\",\"output_path\":\"" + escPath +
        "\",\"fps\":60,\"codec\":\"hevc\",\"quality_mode\":\"master_uhq\",\"zero_copy\":true,"
        "\"low_vram\":false,\"max_frames\":3,\"strict_no_drop\":true,\"pacing\":\"every_present\"}";

    auto awaitLookaheadHold = [&]() -> bool {
        const auto deadline = GetTickCount64() + 1500;
        while (GetTickCount64() < deadline) {
            std::string st;
            double harv = 0, enc = -1;
            if (PipeRpcCall("{\"op\":\"status\"}", st) &&
                JsonGetDouble(st, "harvested_frames", harv) &&
                JsonGetDouble(st, "encoded_frames", enc) &&
                static_cast<int>(harv + 0.5) == 2)
            {
                std::printf("  pre_burst_lookahead_hold: harvested=%.0f encoded=%.0f state=%s\n",
                    harv, enc, JsonGetStr(st, "state").c_str());
                return static_cast<int>(enc + 0.5) == 0 && JsonGetStr(st, "state") == "recording";
            }
            Sleep(1);
        }
        return false;
    };

    std::string startResp, stopStr;
    if (useD3D12) {
        Microsoft::WRL::ComPtr<IDXGIFactory4> fac;
        Microsoft::WRL::ComPtr<ID3D12Device> dev;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
        Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
        Microsoft::WRL::ComPtr<IDXGISwapChain3> sc;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) ||
            FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
            DestroyWindow(hwnd);
            return false;
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) { DestroyWindow(hwnd); return false; }

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = w; sd.Height = h;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 3;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(fac->CreateSwapChainForHwnd(q.Get(), hwnd, &sd, nullptr, nullptr, &sc1)) ||
            FAILED(sc1.As(&sc))) {
            DestroyWindow(hwnd);
            return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap;
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cl;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap))) ||
            FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            DestroyWindow(hwnd);
            return false;
        }
        cl->Close();
        HANDLE fEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        uint64_t fv = 0;
        const UINT rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        auto renderFrame = [&](const float col[4]) {
            if (fv > 0 && fence->GetCompletedValue() < fv) {
                fence->SetEventOnCompletion(fv, fEvt);
                WaitForSingleObject(fEvt, 2000);
            }
            const UINT bbIdx = sc->GetCurrentBackBufferIndex();
            Microsoft::WRL::ComPtr<ID3D12Resource> bb;
            sc->GetBuffer(bbIdx, IID_PPV_ARGS(&bb));
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            rtv.ptr += static_cast<SIZE_T>(bbIdx) * rtvStep;
            dev->CreateRenderTargetView(bb.Get(), nullptr, rtv);
            alloc->Reset();
            cl->Reset(alloc.Get(), nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = bb.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            cl->ResourceBarrier(1, &b);
            cl->ClearRenderTargetView(rtv, col, 0, nullptr);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            cl->ResourceBarrier(1, &b);
            cl->Close();
            ID3D12CommandList* ls[1] = { cl.Get() };
            q->ExecuteCommandLists(1, ls);
            bb.Reset();
            sc->Present(0, 0);
            q->Signal(fence.Get(), ++fv);
        };

        const float warmCol[4] = { 0.2f, 0.2f, 0.2f, 1.0f };
        renderFrame(warmCol);
        if (!PipeRpcCall(startJson, startResp)) { CloseHandle(fEvt); DestroyWindow(hwnd); return false; }

        for (uint32_t f = 0; f < 2; ++f) {
            float t = static_cast<float>(f) / 3.0f;
            const float rampCol[4] = { 0.1f + 0.85f * t, 0.35f, 0.9f * (1.0f - t), 1.0f };
            renderFrame(rampCol);
        }
        if (!awaitLookaheadHold()) { CloseHandle(fEvt); DestroyWindow(hwnd); return false; }

        const uint64_t t0 = BenchQpcUs();
        for (uint32_t f = 2; f < 8; ++f) {
            float t = static_cast<float>(f) / 3.0f;
            const float rampCol[4]     = { 0.1f + 0.85f * t, 0.35f, 0.9f * (1.0f - t), 1.0f };
            const float poisonGreen[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
            renderFrame(f < 3 ? rampCol : poisonGreen);
        }
        const uint64_t burstMs = (BenchQpcUs() - t0) / 1000;
        PipeRpcCall("{\"op\":\"wait\",\"timeout_ms\":8000}", stopStr);
        if (fv > 0 && fence->GetCompletedValue() < fv) {
            fence->SetEventOnCompletion(fv, fEvt);
            WaitForSingleObject(fEvt, 2000);
        }
        CloseHandle(fEvt);
        std::printf("  burst_ms=%llu stop -> %s\n", static_cast<unsigned long long>(burstMs), stopStr.c_str());
        if (burstMs > 3000) return false;
    } else {
        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 2;
        sd.BufferDesc.Width = w;
        sd.BufferDesc.Height = h;
        sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        Microsoft::WRL::ComPtr<IDXGISwapChain> sc;
        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL fl{};
        if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx))) {
            DestroyWindow(hwnd);
            return false;
        }
        sc->Present(0, 0);
        if (!PipeRpcCall(startJson, startResp)) { DestroyWindow(hwnd); return false; }

        auto renderD11 = [&](const float col[4]) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> bb;
            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
            sc->GetBuffer(0, IID_PPV_ARGS(&bb));
            dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
            ctx->ClearRenderTargetView(rtv.Get(), col);
            rtv.Reset();
            bb.Reset();
            sc->Present(0, 0);
        };
        for (uint32_t f = 0; f < 2; ++f) {
            float t = static_cast<float>(f) / 3.0f;
            const float rampCol[4] = { 0.1f + 0.85f * t, 0.35f, 0.9f * (1.0f - t), 1.0f };
            renderD11(rampCol);
        }
        if (!awaitLookaheadHold()) { DestroyWindow(hwnd); return false; }

        const uint64_t t0 = BenchQpcUs();
        for (uint32_t f = 2; f < 8; ++f) {
            float t = static_cast<float>(f) / 3.0f;
            const float rampCol[4]     = { 0.1f + 0.85f * t, 0.35f, 0.9f * (1.0f - t), 1.0f };
            const float poisonGreen[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
            renderD11(f < 3 ? rampCol : poisonGreen);
        }
        const uint64_t burstMs = (BenchQpcUs() - t0) / 1000;
        PipeRpcCall("{\"op\":\"wait\",\"timeout_ms\":8000}", stopStr);
        std::printf("  burst_ms=%llu stop -> %s\n", static_cast<unsigned long long>(burstMs), stopStr.c_str());
        if (burstMs > 3000) return false;
    }

    DestroyWindow(hwnd);
    const auto probe = QueryFfprobeSummary(outMp4);
    bool okVal = false, zcVal = false;
    double expFrames = -1, encFrames = -1, skips = -1, drops = -1;
    JsonGetBool(stopStr, "ok", okVal);
    JsonGetBool(stopStr, "zero_copy_active", zcVal);
    JsonGetDouble(stopStr, "expected_frames", expFrames);
    JsonGetDouble(stopStr, "encoded_frames", encFrames);
    JsonGetDouble(stopStr, "ring_skips", skips);
    JsonGetDouble(stopStr, "dropped_frames", drops);
    const std::string st = JsonGetStr(stopStr, "state");
    const std::string sr = JsonGetStr(stopStr, "stop_reason");
    if (!okVal || !zcVal || st != "completed" || sr != "max_frames_reached" ||
        static_cast<int>(expFrames + 0.5) != 3 || static_cast<int>(encFrames + 0.5) != 3 ||
        static_cast<int>(skips + 0.5) != 0 || static_cast<int>(drops + 0.5) != 0 || probe.frames != 3)
    {
        std::printf("  ASSERT FAILED: ok=%d zc=%d state=%s reason=%s exp=%.0f enc=%.0f skips=%.0f drops=%.0f ffprobe=%d\n",
            okVal ? 1 : 0, zcVal ? 1 : 0, st.c_str(), sr.c_str(), expFrames, encFrames, skips, drops, probe.frames);
        return false;
    }
    return VerifyRecording(outMp4, L"ramp", 3, L"cfr");
}

// Regression Test (`6.2 Sol` Turn 2 Calibration):
// Saturates a 2-buffer flip-model swapchain behind a paused GPU queue so `Present(0, DXGI_PRESENT_DO_NOT_WAIT)`
// deterministically returns `DXGI_ERROR_WAS_STILL_DRAWING` AFTER `OnPresent` already queued its copy, then verifies
// the rejected frame is cancelled, tick pacing rolls back cleanly, and the retry frame encodes with exact identity!
bool RunPresentDoNotWaitCancelTest(PFN_uecap_tick fnTick, uint32_t w, uint32_t h, const std::string& outMp4) {
    std::printf("\n[BENCH] === Test 18: DXGI_PRESENT_DO_NOT_WAIT (WAS_STILL_DRAWING) Verdict Cancellation + Retry (%ux%u) ===\n", w, h);
    HWND hwnd = CreateHiddenRenderWindow(static_cast<int>(w), static_cast<int>(h));
    Microsoft::WRL::ComPtr<IDXGIFactory4> fac;
    Microsoft::WRL::ComPtr<ID3D12Device> dev;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> sc;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) ||
        FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        DestroyWindow(hwnd);
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) { DestroyWindow(hwnd); return false; }

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = w; sd.Height = h;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc = { 1, 0 };
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (FAILED(fac->CreateSwapChainForHwnd(q.Get(), hwnd, &sd, nullptr, nullptr, &sc1)) ||
        FAILED(sc1.As(&sc))) {
        DestroyWindow(hwnd);
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocs[8];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cl;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        DestroyWindow(hwnd);
        return false;
    }
    for (int i = 0; i < 8; ++i) {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[i])))) {
            DestroyWindow(hwnd);
            return false;
        }
    }
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[0].Get(), nullptr, IID_PPV_ARGS(&cl)))) {
        DestroyWindow(hwnd);
        return false;
    }
    cl->Close();
    HANDLE fEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t fv = 0;
    uint32_t cmdSlot = 0;
    const UINT rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    auto renderMarkerPresent = [&](uint32_t markerId, bool useBadPresent1, UINT presentFlags) -> HRESULT {
        const uint32_t aIdx = (cmdSlot++) % 8;
        const UINT bbIdx = sc->GetCurrentBackBufferIndex();
        Microsoft::WRL::ComPtr<ID3D12Resource> bb;
        sc->GetBuffer(bbIdx, IID_PPV_ARGS(&bb));
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(bbIdx) * rtvStep;
        dev->CreateRenderTargetView(bb.Get(), nullptr, rtv);
        allocs[aIdx]->Reset();
        cl->Reset(allocs[aIdx].Get(), nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = bb.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cl->ResourceBarrier(1, &b);
        float phase = static_cast<float>(markerId % 6) / 6.0f;
        float bg[4] = { 0.15f + 0.75f * phase, 0.45f, 0.85f - 0.65f * phase, 1.0f };
        cl->ClearRenderTargetView(rtv, bg, 0, nullptr);
        for (unsigned bit = 0; bit < 8; ++bit) {
            const float v = (markerId & (1u << bit)) ? .82f : .025f;
            float gray[] = { v, v, v, 1.f };
            D3D12_RECT cell{ LONG(bit * w / 8), 0, LONG((bit + 1) * w / 8), LONG(h / 8) };
            cl->ClearRenderTargetView(rtv, gray, 1, &cell);
        }
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cl->ResourceBarrier(1, &b);
        cl->Close();
        ID3D12CommandList* ls[1] = { cl.Get() };
        q->ExecuteCommandLists(1, ls);
        bb.Reset();
        HRESULT phr = S_OK;
        if (useBadPresent1) {
            DXGI_PRESENT_PARAMETERS badParams{};
            badParams.DirtyRectsCount = 1;
            badParams.pDirtyRects     = nullptr;
            phr = sc->Present1(0, presentFlags, &badParams);
        } else {
            phr = sc->Present(0, presentFlags);
        }
        q->Signal(fence.Get(), ++fv);
        return phr;
    };

    renderMarkerPresent(0, false, 0);
    if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }

    std::string escPath;
    for (char c : outMp4) { if (c == '\\') escPath += "\\\\"; else escPath.push_back(c); }
    std::string startResp;
    if (!PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escPath +
            "\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":false,\"strict_no_drop\":true,\"pacing\":\"game_tick\"}", startResp)) {
        CloseHandle(fEvt);
        DestroyWindow(hwnd);
        return false;
    }

    // Frames 0 and 1 succeed normally (`S_OK` / `DXGI_STATUS_OCCLUDED` on private desktop)
    for (uint32_t f = 0; f < 2; ++f) {
        fnTick();
        if (FAILED(renderMarkerPresent(f, false, 0))) { CloseHandle(fEvt); DestroyWindow(hwnd); return false; }
        if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
    }

    // Rejected Attempt A (`Hook_Present`): bogus marker 63 copied onto GPU BEFORE `dxgi.dll::Present` rejects `ALLOW_TEARING`!
    fnTick();
    const HRESULT rejHr1 = renderMarkerPresent(63u, false, DXGI_PRESENT_ALLOW_TEARING);
    if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
    Sleep(35); // Let WorkerThread harvest and discard the cancelled slot!

    // Retry Frame 2 WITHOUT advancing `fnTick()` (proving `m_lastCapturedTick` rollback!) + Frame 3
    if (FAILED(renderMarkerPresent(2u, false, 0))) { CloseHandle(fEvt); DestroyWindow(hwnd); return false; }
    if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
    fnTick();
    if (FAILED(renderMarkerPresent(3u, false, 0))) { CloseHandle(fEvt); DestroyWindow(hwnd); return false; }
    if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }

    // Rejected Attempt B (`Hook_Present1` + `DXGI_PRESENT_DO_NOT_WAIT`): bogus marker 62 copied onto GPU BEFORE `Present1` rejects!
    fnTick();
    const HRESULT rejHr2 = renderMarkerPresent(62u, true, DXGI_PRESENT_DO_NOT_WAIT);
    if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
    Sleep(35);

    // Retry Frame 4 WITHOUT advancing `fnTick()` + Frame 5
    if (FAILED(renderMarkerPresent(4u, false, 0))) { CloseHandle(fEvt); DestroyWindow(hwnd); return false; }
    if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
    fnTick();
    if (FAILED(renderMarkerPresent(5u, false, 0))) { CloseHandle(fEvt); DestroyWindow(hwnd); return false; }
    if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }

    std::string stopStr;
    PipeRpcCall("{\"op\":\"stop\",\"timeout_ms\":8000}", stopStr);

    // Also verify `UC-5`: when a rejected `Present` is NOT retried on the same tick (game steps straight to the next tick
    // or stops session without retrying), `m_droppedFrames` increments for each unretried tick and default `game_tick` fails!
    bool unretriedTickDropCaught = false;
    {
        const std::string unretMp4 = outMp4 + ".uc5_drop_unretried.mp4";
        std::string escUnret;
        for (char c : unretMp4) { if (c == '\\') escUnret += "\\\\"; else escUnret.push_back(c); }
        std::string urStart, urStop;
        if (PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escUnret +
                "\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":false,\"strict_no_drop\":false,\"pacing\":\"game_tick\"}", urStart) &&
            urStart.find("\"ok\":true") != std::string::npos)
        {
            // Tick A: delivered Frame 0
            fnTick();
            renderMarkerPresent(0u, false, 0);
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            // Tick B: rejected `Present` WITHOUT same-tick retry -> skipped when Tick C arrives!
            fnTick();
            (void)renderMarkerPresent(63u, false, DXGI_PRESENT_ALLOW_TEARING);
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            Sleep(25);
            // Tick C: game advances directly to next tick (delivers Frame 1, marking Tick B as 1 dropped frame)
            fnTick();
            renderMarkerPresent(1u, false, 0);
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            // Tick D: rejected trailing `Present` followed immediately by `stop` (marks Tick D as 2nd dropped frame)
            fnTick();
            (void)renderMarkerPresent(62u, true, DXGI_PRESENT_DO_NOT_WAIT);
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            Sleep(25);
            PipeRpcCall("{\"op\":\"stop\",\"timeout_ms\":8000}", urStop);
            bool urOk = true;
            double urEnc = -1, urDrop = -1;
            JsonGetBool(urStop, "ok", urOk);
            JsonGetDouble(urStop, "encoded_frames", urEnc);
            JsonGetDouble(urStop, "dropped_frames", urDrop);
            unretriedTickDropCaught = !urOk && JsonGetStr(urStop, "state") == "failed" &&
                                      JsonGetStr(urStop, "stop_reason") == "frames_dropped" &&
                                      urEnc == 2.0 && urDrop == 2.0;
            std::printf("  UC-5 unretried rejected Present skipped by next tick/stop: ok=%d state=%s reason=%s enc=%.0f drop=%.0f\n",
                unretriedTickDropCaught ? 1 : 0, JsonGetStr(urStop, "state").c_str(),
                JsonGetStr(urStop, "stop_reason").c_str(), urEnc, urDrop);
        }
        DeleteFileA(unretMp4.c_str());

        // Post-`max_frames` boundary rejected `Present` MUST NOT mark an already-complete clip as `frames_dropped`!
        const std::string maxfMp4 = outMp4 + ".uc5_drop_postmax.mp4";
        std::string escMaxf;
        for (char c : maxfMp4) { if (c == '\\') escMaxf += "\\\\"; else escMaxf.push_back(c); }
        std::string mfStart, mfStop;
        bool postMaxBoundaryClean = false;
        if (PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escMaxf +
                "\",\"fps\":60,\"max_frames\":2,\"codec\":\"hevc\",\"zero_copy\":false,\"strict_no_drop\":false,\"pacing\":\"game_tick\"}", mfStart) &&
            mfStart.find("\"ok\":true") != std::string::npos)
        {
            for (uint32_t f = 0; f < 2; ++f) {
                fnTick();
                renderMarkerPresent(f, false, 0);
                if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            }
            // Extra Tick 3 rejected `Present` followed immediately by Tick 4 step BEFORE `stop` (verifying deferred final-boundary classification!):
            fnTick();
            (void)renderMarkerPresent(63u, false, DXGI_PRESENT_ALLOW_TEARING);
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            fnTick();
            renderMarkerPresent(2u, false, 0);
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            PipeRpcCall("{\"op\":\"stop\",\"timeout_ms\":8000}", mfStop);
            bool mfOk = false;
            double mfEnc = -1, mfDrop = -1;
            JsonGetBool(mfStop, "ok", mfOk);
            JsonGetDouble(mfStop, "encoded_frames", mfEnc);
            JsonGetDouble(mfStop, "dropped_frames", mfDrop);
            postMaxBoundaryClean = mfOk && JsonGetStr(mfStop, "state") == "completed" && mfEnc == 2.0 && mfDrop == 0.0;
            std::printf("  UC-5 post-max_frames rejected Present ignored cleanly: ok=%d state=%s enc=%.0f drop=%.0f\n",
                postMaxBoundaryClean ? 1 : 0, JsonGetStr(mfStop, "state").c_str(), mfEnc, mfDrop);
        }
        DeleteFileA(maxfMp4.c_str());

        // Same-tick consecutive rejections (2 rejected Presents on the SAME tick) followed by a 3rd successful same-tick
        // retry MUST clear the tick's pending retry cleanly (`dropped_frames == 0`, `state == "completed"`)!
        const std::string dblRejMp4 = outMp4 + ".uc5_drop_dblretry.mp4";
        std::string escDbl;
        for (char c : dblRejMp4) { if (c == '\\') escDbl += "\\\\"; else escDbl.push_back(c); }
        std::string drStart, drStop;
        bool doubleRejectSameTickRetryOk = false;
        if (PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escDbl +
                "\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":false,\"strict_no_drop\":true,\"pacing\":\"game_tick\"}", drStart) &&
            drStart.find("\"ok\":true") != std::string::npos)
        {
            fnTick();
            renderMarkerPresent(0u, false, 0);
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            // Next tick: TWO consecutive rejected Presents on the same tick, then a 3rd successful retry on that SAME tick!
            fnTick();
            (void)renderMarkerPresent(63u, false, DXGI_PRESENT_ALLOW_TEARING);
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            (void)renderMarkerPresent(62u, true, DXGI_PRESENT_DO_NOT_WAIT);
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            Sleep(25);
            renderMarkerPresent(1u, false, 0);
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, fEvt); WaitForSingleObject(fEvt, 2000); }
            PipeRpcCall("{\"op\":\"stop\",\"timeout_ms\":8000}", drStop);
            bool drOk = false;
            double drEnc = -1, drDrop = -1;
            JsonGetBool(drStop, "ok", drOk);
            JsonGetDouble(drStop, "encoded_frames", drEnc);
            JsonGetDouble(drStop, "dropped_frames", drDrop);
            doubleRejectSameTickRetryOk = drOk && JsonGetStr(drStop, "state") == "completed" && drEnc == 2.0 && drDrop == 0.0;
            std::printf("  UC-5 same-tick double-rejection + retry clean: ok=%d state=%s enc=%.0f drop=%.0f\n",
                doubleRejectSameTickRetryOk ? 1 : 0, JsonGetStr(drStop, "state").c_str(), drEnc, drDrop);
        }
        DeleteFileA(dblRejMp4.c_str());
        // Wrap the 128-slot verdict ring while retiring rejections on successive FIFO harvests.
        constexpr int retryTicks = 132;
        std::string wrapStart, wrapStop;
        bool wrapOk = false;
        if (PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escDbl +
                "\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":false,\"strict_no_drop\":true,\"pacing\":\"game_tick\"}", wrapStart) &&
            wrapStart.find("\"ok\":true") != std::string::npos) {
            auto waitForGpu = [&]() {
                return fence->GetCompletedValue() >= fv ||
                    (SUCCEEDED(fence->SetEventOnCompletion(fv, fEvt)) && WaitForSingleObject(fEvt, 2000) == WAIT_OBJECT_0);
            };
            fnTick();
            bool presented = SUCCEEDED(renderMarkerPresent(0, false, 0)) && waitForGpu();
            for (int f = 1; f <= retryTicks && presented; ++f) {
                fnTick();
                presented = FAILED(renderMarkerPresent(255, false, DXGI_PRESENT_ALLOW_TEARING)) && waitForGpu() &&
                            SUCCEEDED(renderMarkerPresent(f, false, 0)) && waitForGpu();
            }
            PipeRpcCall("{\"op\":\"stop\",\"timeout_ms\":15000}", wrapStop);
            double submitted = -1, expected = -1, encoded = -1, dropped = -1;
            JsonGetDouble(wrapStop, "submitted_frames", submitted);
            JsonGetDouble(wrapStop, "expected_frames", expected);
            JsonGetDouble(wrapStop, "encoded_frames", encoded);
            JsonGetDouble(wrapStop, "dropped_frames", dropped);
            wrapOk = presented && JsonGetStr(wrapStop, "state") == "completed" && submitted == 1 + 2 * retryTicks &&
                     expected == 1 + retryTicks && encoded == expected && dropped == 0;
            std::printf("  UC-5 verdict ring wrap + same-tick retries: ok=%d sub=%.0f exp=%.0f enc=%.0f drop=%.0f\n",
                        wrapOk ? 1 : 0, submitted, expected, encoded, dropped);
        }
        DeleteFileA(dblRejMp4.c_str());
        unretriedTickDropCaught = unretriedTickDropCaught && postMaxBoundaryClean && doubleRejectSameTickRetryOk && wrapOk;
    }

    CloseHandle(fEvt);
    DestroyWindow(hwnd);

    const auto probe = QueryFfprobeSummary(outMp4);
    std::printf("  rejHr1=0x%08X rejHr2=0x%08X stop (ffprobe=%d) -> %s\n",
        static_cast<unsigned>(rejHr1), static_cast<unsigned>(rejHr2), probe.frames, stopStr.c_str());
    bool okVal = false;
    double subFrames = -1, expFrames = -1, encFrames = -1, drops = -1, skips = -1;
    JsonGetBool(stopStr, "ok", okVal);
    JsonGetDouble(stopStr, "submitted_frames", subFrames);
    JsonGetDouble(stopStr, "expected_frames", expFrames);
    JsonGetDouble(stopStr, "encoded_frames", encFrames);
    JsonGetDouble(stopStr, "dropped_frames", drops);
    JsonGetDouble(stopStr, "ring_skips", skips);
    if (!FAILED(rejHr1) || !FAILED(rejHr2) || !okVal ||
        JsonGetStr(stopStr, "state") != "completed" ||
        static_cast<int>(subFrames + 0.5) != 8 ||
        static_cast<int>(expFrames + 0.5) != 6 || static_cast<int>(encFrames + 0.5) != 6 ||
        static_cast<int>(drops + 0.5) != 0 || static_cast<int>(skips + 0.5) != 0 || probe.frames != 6)
    {
        std::printf("  ASSERT FAILED: rej1=0x%08X rej2=0x%08X ok=%d sub=%.0f exp=%.0f enc=%.0f drops=%.0f skips=%.0f ffprobe=%d\n",
            static_cast<unsigned>(rejHr1), static_cast<unsigned>(rejHr2), okVal ? 1 : 0, subFrames, expFrames, encFrames, drops, skips, probe.frames);
        return false;
    }
    if (!VerifyRecording(outMp4, L"marker", 6, L"cfr") || !unretriedTickDropCaught) return false;

    // Also verify combined Video + Audio session propagates WAV write failure (`audio.ok=false`) to top-level `state="failed"`!
    {
        HWND hwndAud = CreateHiddenRenderWindow(320, 192);
        DXGI_SWAP_CHAIN_DESC sd11{};
        sd11.BufferCount = 2;
        sd11.BufferDesc.Width = 320;
        sd11.BufferDesc.Height = 192;
        sd11.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd11.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd11.OutputWindow = hwndAud;
        sd11.SampleDesc.Count = 1;
        sd11.Windowed = TRUE;
        sd11.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        Microsoft::WRL::ComPtr<IDXGISwapChain> scA;
        Microsoft::WRL::ComPtr<ID3D11Device> devA;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctxA;
        D3D_FEATURE_LEVEL flA{};
        if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                D3D11_SDK_VERSION, &sd11, &scA, &devA, &flA, &ctxA))) {
            DestroyWindow(hwndAud);
            return false;
        }
        scA->Present(0, 0);
        const std::string audVidMp4 = outMp4 + ".audio_fault.mp4";
        const std::string audWav    = outMp4 + ".audio_fault.wav";
        std::string escVid, escWav;
        for (char c : audVidMp4) { if (c == '\\') escVid += "\\\\"; else escVid.push_back(c); }
        for (char c : audWav)    { if (c == '\\') escWav += "\\\\"; else escWav.push_back(c); }
        std::string audStart, audStop;
        if (!PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escVid + "\",\"audio_wav_path\":\"" + escWav +
                "\",\"capture_audio\":true,\"audio_mode\":\"realtime\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":false,\"pacing\":\"every_present\"}", audStart)) {
            DestroyWindow(hwndAud);
            return false;
        }
        auto wWav = std::filesystem::path(std::u8string(audWav.begin(), audWav.end())).wstring();
        HANDLE hLock = CreateFileW(wWav.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        OVERLAPPED ov{};
        const bool locked = (hLock != INVALID_HANDLE_VALUE) &&
                            LockFileEx(hLock, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 0xFFFFFFFFu, 0, &ov);
        for (int i = 0; i < 6; ++i) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> bb;
            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
            scA->GetBuffer(0, IID_PPV_ARGS(&bb));
            devA->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
            const float c[4] = { 0.2f + 0.1f * i, 0.4f, 0.6f, 1.0f };
            ctxA->ClearRenderTargetView(rtv.Get(), c);
            scA->Present(0, 0);
            Sleep(15);
        }
        PipeRpcCall("{\"op\":\"stop\",\"timeout_ms\":8000}", audStop);
        if (hLock != INVALID_HANDLE_VALUE) CloseHandle(hLock);
        if (ctxA) { ctxA->ClearState(); ctxA->Flush(); }
        ctxA.Reset();
        scA.Reset();
        devA.Reset();
        DestroyWindow(hwndAud);
        bool audTopOk = true, svcOk = false, capReady = false;
        JsonGetBool(audStop, "ok", audTopOk);
        JsonGetBool(audStop, "service_ok", svcOk);
        JsonGetBool(audStop, "capture_ready", capReady);
        const bool propagated = locked && !audTopOk && svcOk && capReady &&
                                JsonGetStr(audStop, "state") == "failed" &&
                                JsonGetStr(audStop, "stop_reason") == "audio_stop_error" &&
                                audStop.find("\"audio\":{\"active\":false,\"ok\":false") != std::string::npos;
        std::printf("  Combined video+audio fault propagation=%d (service_ok=%d capture_ready=%d) -> %s\n",
                    propagated ? 1 : 0, svcOk ? 1 : 0, capReady ? 1 : 0, audStop.c_str());
        if (!propagated) return false;
    }
    return true;
}

bool RunGameTickHonestPacingTest(HMODULE hDll, PFN_uecap_tick fnTick, const std::string& outPrefix) {
    std::printf("\n=== Test 18B: Honest game_tick Wall-Clock Stall Timeout, Post-Handshake Fallback & External engine_ack Lock ===\n");
    using PFN_set_ext_ack = void(__cdecl*)(int);
    auto fnSetExtAck = reinterpret_cast<PFN_set_ext_ack>(GetProcAddress(hDll, "uecap_set_external_engine_ack_for_test"));
    if (!fnSetExtAck) {
        std::printf("  Missing uecap_set_external_engine_ack_for_test export!\n");
        return false;
    }
    fnSetExtAck(0);

    // 0. Default production gate: external Named Pipe `op:engine_ack` MUST be rejected with `external_engine_ack_disabled`!
    std::string forgedAckResp;
    const bool okAckLocked = PipeRpcCall(R"({"op":"engine_ack","session_id":1,"applied":true})", forgedAckResp) &&
                             forgedAckResp.find("external_engine_ack_disabled") != std::string::npos;
    std::printf("  External RPC engine_ack locked by default=%d resp=%s\n", okAckLocked ? 1 : 0, forgedAckResp.c_str());

    HWND hwnd = CreateHiddenRenderWindow(320, 192);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount        = 2;
    sd.BufferDesc.Width   = 320;
    sd.BufferDesc.Height  = 192;
    sd.BufferDesc.Format  = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferUsage        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow       = hwnd;
    sd.SampleDesc.Count   = 1;
    sd.Windowed           = TRUE;
    sd.SwapEffect         = DXGI_SWAP_EFFECT_DISCARD;
    Microsoft::WRL::ComPtr<IDXGISwapChain> sc;
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx))) {
        DestroyWindow(hwnd);
        return false;
    }

    auto escapePath = [](const std::string& p) {
        std::string out;
        for (char c : p) {
            if (c == '\\') out += "\\\\";
            else out.push_back(c);
        }
        return out;
    };
    auto presentFrames = [&](int count, int sleepMs = 0) {
        for (int i = 0; i < count; ++i) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> bb;
            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
            sc->GetBuffer(0, IID_PPV_ARGS(&bb));
            dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
            const float c[4] = { 0.1f + 0.004f * (i % 200), 0.35f, 0.7f, 1.0f };
            ctx->ClearRenderTargetView(rtv.Get(), c);
            sc->Present(0, 0);
            if (sleepMs > 0) Sleep(sleepMs);
        }
    };

    // Prime swapchain so backend binds it cleanly.
    presentFrames(2);

    // 1. 0 ticks + 0 Presents -> worker wall-clock `game_tick_timeout_ms:250` auto-fails WITHOUT manual stop!
    bool okZeroPresentAutoFail = false;
    {
        const std::string mp4 = outPrefix + "_zero_present_timeout.mp4";
        std::string sResp, wResp;
        if (PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escapePath(mp4) +
                "\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":false,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":250}", sResp) &&
            sResp.find("\"ok\":true") != std::string::npos)
        {
            PipeRpcCall("{\"op\":\"wait\",\"timeout_ms\":4000}", wResp);
            bool wOk = true;
            JsonGetBool(wResp, "ok", wOk);
            okZeroPresentAutoFail = !wOk &&
                                    JsonGetStr(wResp, "state") == "failed" &&
                                    JsonGetStr(wResp, "stop_reason") == "game_tick_stalled_no_ticks";
            std::printf("  0-tick 0-Present auto-timeout fail=%d state=%s reason=%s\n",
                okZeroPresentAutoFail ? 1 : 0, JsonGetStr(wResp, "state").c_str(), JsonGetStr(wResp, "stop_reason").c_str());
        }
    }

    // 2. 0 ticks + <180 Presents (12 frames) -> auto-fails on wall-clock timeout!
    bool okLowPresentAutoFail = false;
    {
        const std::string mp4 = outPrefix + "_low_present_timeout.mp4";
        std::string sResp, wResp;
        if (PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escapePath(mp4) +
                "\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":false,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":250}", sResp) &&
            sResp.find("\"ok\":true") != std::string::npos)
        {
            presentFrames(12, 10);
            PipeRpcCall("{\"op\":\"wait\",\"timeout_ms\":4000}", wResp);
            bool wOk = true;
            JsonGetBool(wResp, "ok", wOk);
            okLowPresentAutoFail = !wOk &&
                                   JsonGetStr(wResp, "state") == "failed" &&
                                   JsonGetStr(wResp, "stop_reason") == "game_tick_stalled_no_ticks";
            std::printf("  0-tick 12-Present auto-timeout fail=%d state=%s reason=%s\n",
                okLowPresentAutoFail ? 1 : 0, JsonGetStr(wResp, "state").c_str(), JsonGetStr(wResp, "stop_reason").c_str());
        }
    }

    // 3. Mid-session tick loss (4 ticks + 4 Presents, then ticks stop!) -> auto-fails with `game_tick_stalled_no_ticks`!
    bool okMidLossAutoFail = false;
    {
        const std::string mp4 = outPrefix + "_mid_loss_timeout.mp4";
        std::string sResp, wResp;
        if (PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escapePath(mp4) +
                "\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":false,\"pacing\":\"game_tick\",\"game_tick_timeout_ms\":250}", sResp) &&
            sResp.find("\"ok\":true") != std::string::npos)
        {
            for (int f = 0; f < 4; ++f) {
                if (fnTick) fnTick();
                presentFrames(1, 10);
            }
            presentFrames(10, 15); // No more ticks!
            PipeRpcCall("{\"op\":\"wait\",\"timeout_ms\":4000}", wResp);
            bool wOk = true;
            JsonGetBool(wResp, "ok", wOk);
            okMidLossAutoFail = !wOk &&
                                JsonGetStr(wResp, "state") == "failed" &&
                                JsonGetStr(wResp, "stop_reason") == "game_tick_stalled_no_ticks";
            std::printf("  Mid-session tick-loss auto-timeout fail=%d state=%s reason=%s\n",
                okMidLossAutoFail ? 1 : 0, JsonGetStr(wResp, "state").c_str(), JsonGetStr(wResp, "stop_reason").c_str());
        }
    }

    // 4. Opt-in `allow_present_fallback:true` EVEN WITH `engine_capture_options` handshake completes with `pacing_degraded:true`!
    const std::string optMp4 = outPrefix + "_optin_post_handshake_degraded.mp4";
    std::string optStart, optAck, optStop;
    bool okOptIn = false;
    if (PipeRpcCall("{\"op\":\"start\",\"output_path\":\"" + escapePath(optMp4) +
            "\",\"fps\":60,\"codec\":\"hevc\",\"zero_copy\":false,\"pacing\":\"game_tick\","
            "\"allow_present_fallback\":true,\"game_tick_timeout_ms\":200,"
            "\"engine_capture_options\":{\"fixed_fps\":60}}", optStart) &&
        optStart.find("\"state\":\"starting\"") != std::string::npos)
    {
        double sid = 0.0;
        JsonGetDouble(optStart, "session_id", sid);
        fnSetExtAck(1);
        const bool acked = PipeRpcCall("{\"op\":\"engine_ack\",\"session_id\":" + std::to_string(uint64_t(sid)) +
                                       ",\"applied\":true}", optAck) &&
                           optAck.find("\"ok\":true") != std::string::npos;
        fnSetExtAck(0);
        if (acked) {
            Sleep(260); // Cross 200ms wall-clock stall threshold -> worker sets pacing_degraded=true!
            presentFrames(10, 10);
            PipeRpcCall("{\"op\":\"stop\",\"timeout_ms\":8000}", optStop);
            bool stopOk = false, deg = false;
            double enc = -1.0;
            JsonGetBool(optStop, "ok", stopOk);
            JsonGetBool(optStop, "pacing_degraded", deg);
            JsonGetDouble(optStop, "encoded_frames", enc);
            double mismatches = -1, firstDelta = -1;
            JsonGetDouble(optStop, "tick_delta_mismatches", mismatches);
            JsonGetDouble(optStop, "tick_delta", firstDelta);
            std::printf("[R6-04] fallback encoded=%.0f tick_delta_mismatches=%.0f first_delta=%.0f\n",
                        enc, mismatches, firstDelta);
            const auto probe = QueryFfprobeSummary(optMp4);
            okOptIn = stopOk && deg && mismatches == enc && firstDelta == 0 &&
                      optStop.find("\"first_tick_mismatch\":{\"frame_index\":0,") != std::string::npos &&
                      JsonGetStr(optStop, "state") == "completed" &&
                      static_cast<int>(enc + 0.5) >= 6 &&
                      probe.frames == static_cast<int>(enc + 0.5);
            std::printf("  Opt-in allow_present_fallback post-handshake ok=%d state=%s enc=%.0f ffprobe=%d deg=%d\n",
                okOptIn ? 1 : 0, JsonGetStr(optStop, "state").c_str(), enc, probe.frames, deg ? 1 : 0);
        }
    }

    if (ctx) { ctx->ClearState(); ctx->Flush(); }
    ctx.Reset();
    sc.Reset();
    dev.Reset();
    DestroyWindow(hwnd);
    return okAckLocked && okZeroPresentAutoFail && okLowPresentAutoFail && okMidLossAutoFail && okOptIn;
}

bool CheckTopLevelStrings(PFN_uecap_cmd cmd) {
    auto check = [&](const std::string& request, const char* expected) {
        char response[8192]{};
        cmd(request.c_str(), response, sizeof(response));
        if (std::strstr(response, expected)) return true;
        std::printf("[R6-03] expected %s, got %s\n", expected, response);
        return false;
    };
    const char* keyError = "invalid_top_level_json_key";
    const char* opError = "invalid_op_json_string";
    const bool ok =
        check(R"({"\u006fp" : "p\u0069ng","nested":{"op":"start"},"\uD83D\uDE00":0})", "\"pipe\":") &&
        check(R"({"op":"ping"x})", opError) && check("{\"op\":\"ping\"", opError) &&
        check("{\"op\":\"pin\tg\"}", opError) && check(R"({"op":"\u0000"})", opError) &&
        check(R"({"op":"ping","\q":0})", keyError) && check(R"({"\ud800":0,"op":"ping"})", keyError) &&
        check(R"({"op":"ping","\u0000":0})", keyError) && check(R"({"op"x:"ping"})", keyError) &&
        check("{\"op\":\"ping\",\"a\nb\":1}", keyError) &&
        check(R"({"op":"start","request_id":"a\uD83D\uDE00\tb","output_path":"x"junk})", "invalid_output_path") &&
        check(R"({"op":"start","ffmpeg_path":"x"x})", "invalid_ffmpeg_path") &&
        check(R"({"op":"start","request_id":")" + std::string(4096, 'a') + "\"}", "output_path is required") &&
        check(R"({"op":"start","request_id":")" + std::string(4097, 'a') + "\"}", "invalid_request_id");
    std::printf("[R6-03] JSON escaped keys, controls, delimiters, surrogate pairs, 4096-byte limit: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    auto leaf = std::filesystem::path(argv[0]).filename().wstring();
    if (leaf == L"ffmpeg.exe" || leaf == L"ffprobe.exe") return RunEncoderFixture(argc, argv);
    const std::wstring_view last = argc > 1 ? argv[argc - 1] : L"";
    if (!last.starts_with(workerArg)) return LaunchBackgroundBench();
    expectedDesktop = last.substr(workerArg.size());
    --argc;
    if (!OnPrivateDesktop()) return 3;
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    std::printf("[BENCH] background desktop=%ls input=%ls\n", expectedDesktop.c_str(), DesktopName(input).c_str());
    if (input) CloseDesktop(input);
    if (argc == 2 && !wcscmp(argv[1], L"--check-background-exit")) {
        std::printf("[BENCH] fault-exit test, no render windows created\n");
        std::fflush(stdout);
        ExitProcess(0xffffffffu);
    }
    if (argc == 3 && !wcscmp(argv[1], L"--nvenc-completion")) {
        std::filesystem::path root = argv[2];
        return RunNvencCompletionBench((root / L"test15_sync_uhq.mp4").wstring(), false) &&
               RunNvencCompletionBench((root / L"test16_async_lookahead.mp4").wstring(), true) ? 0 : 2;
    }
    if (argc == 3 && !wcscmp(argv[1], L"--r6-control")) {
        return RunVerifier(L"python -B -X utf8 " + Quoted(ProjectRoot() / L"tests/verify_capture_control.py") +
                           L" " + Quoted(std::filesystem::absolute(argv[2])) + L" --sticky-only") ? 0 : 2;
    }
    std::wstring dllPath = L"Mods\\UECapture\\dlls\\main.dll";
    std::wstring outDir  = L"build\\test_outputs";
    bool lightweight     = false;
    bool lateOnly        = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wcscmp(argv[i], L"--lightweight") == 0) lightweight = true;
        else if (std::wcscmp(argv[i], L"--late-attach-only") == 0) lateOnly = true;
        else if (i == 1) dllPath = argv[i];
        else if (i == 2) outDir  = argv[i];
    }

    dllPath = std::filesystem::absolute(dllPath).wstring();
    CreateDirectoryW(outDir.c_str(), nullptr);

    auto makePath = [&](const char* leaf) {
        int n = WideCharToMultiByte(CP_UTF8, 0, outDir.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string base(n > 0 ? n - 1 : 0, '\0');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, outDir.c_str(), -1, base.data(), n, nullptr, nullptr);
        return base + "\\" + leaf;
    };

    const uint32_t w1   = lightweight ? 320  : 1920;
    const uint32_t h1   = lightweight ? 240  : 1080;
    const uint32_t w2   = lightweight ? 1280 : 3840;
    const uint32_t h2   = lightweight ? 720  : 2160;
    const uint32_t wOdd = lightweight ? 319  : 1279;
    const uint32_t hOdd = lightweight ? 239  : 719;

    // Test 0: Late-Attached D3D12 Multi-DIRECT-Queue Proof BEFORE LoadLibrary + AVX2 sRGB Monotonicity + Pipe Burst!
    HMODULE hDll         = nullptr;
    PFN_uecap_init fnInit= nullptr;
    PFN_uecap_shut fnShut= nullptr;
    PFN_uecap_cmd  fnCmd = nullptr;
    PFN_uecap_tick fnTick= nullptr;

    if (argc == 4 && !wcscmp(argv[3], L"--r6-native")) {
        hDll = LoadLibraryW(dllPath.c_str());
        if (!hDll) return 1;
        fnInit = reinterpret_cast<PFN_uecap_init>(GetProcAddress(hDll, "uecap_initialize"));
        fnShut = reinterpret_cast<PFN_uecap_shut>(GetProcAddress(hDll, "uecap_shutdown"));
        fnCmd  = reinterpret_cast<PFN_uecap_cmd>(GetProcAddress(hDll, "uecap_command_json"));
        fnTick = reinterpret_cast<PFN_uecap_tick>(GetProcAddress(hDll, "uecap_notify_game_tick"));
        if (!fnInit || !fnShut || !fnCmd || !fnTick || !fnInit(outDir.c_str())) return 1;
        const bool json = CheckTopLevelStrings(fnCmd);
        const bool warm = RunD3D11Test("D3D11 prewarm", 320, 192, 8, false, false, makePath("r6_warm.mp4"));
        const bool rb = RunD3D11Test("D3D11 readback motion", 320, 192, 11, false, false, makePath("r6_rb.mp4"), D11Probe::Burst);
        bool asyncOk = true;
        for (bool fp16 : {true, false}) {
            for (auto probe : {D11Probe::Burst, D11Probe::Paced16, D11Probe::NoMotion, D11Probe::Idle}) {
                const std::string tag = std::string(fp16 ? "FP16_" : "SDR_") +
                    (probe == D11Probe::Burst ? "burst" : probe == D11Probe::Paced16 ? "paced16" :
                     probe == D11Probe::NoMotion ? "nomot_paced16" : "idle_paced16");
                asyncOk &= RunD3D11Test(tag.c_str(), 640, 360, probe == D11Probe::Idle ? 20 :
                    probe == D11Probe::NoMotion ? 10 : 11, true, false,
                    makePath(("r7_" + tag + ".mp4").c_str()), probe, fp16);
            }
        }
        const bool tick = RunGameTickHonestPacingTest(hDll, fnTick, makePath("r6_tick"));
        fnShut();
        FreeLibrary(hDll);
        std::printf("[R6] json=%d prewarm=%d readback=%d async=%d fallback=%d\n", json, warm, rb, asyncOk, tick);
        return json && warm && rb && asyncOk && tick ? 0 : 2;
    }

    bool ok0 = RunLateAttachMultiQueueD3D12Test(
        dllPath, fnInit, fnShut, fnCmd, fnTick, hDll, w1, h1, false, makePath("test0_d3d12_late_attach_multiqueue.mp4"));
    if (!hDll || !fnCmd || !fnShut || !fnTick) {
        std::fprintf(stderr, "Late-attach LoadLibrary failed\n");
        return 1;
    }
    if (lateOnly) {
        fnShut();
        FreeLibrary(hDll);
        return ok0 ? 0 : 2;
    }

    // Verify AVX2 sRGB monotonicity & accuracy (`Correctness #3`) + 25 rapid Named Pipe RPC round-trips (`Correctness #5`)!
    std::string selfTestResp;
    bool selfOk = false;
    if (!PipeRpcCall("{\"op\":\"self_test\"}", selfTestResp) || !JsonGetBool(selfTestResp, "ok", selfOk) || !selfOk) {
        std::printf("ASSERT FAILED: self_test failed -> %s\n", selfTestResp.c_str());
        return 2;
    }
    std::printf("[BENCH] Self-Test (Pipe): %s\n", selfTestResp.c_str());

    for (int r = 0; r < 25; ++r) {
        std::string pingResp;
        if (!PipeRpcCall("{\"op\":\"ping\"}", pingResp) || pingResp.find("\"ok\":true") == std::string::npos) {
            std::printf("ASSERT FAILED: Pipe rapid round-trip %d dropped reply!\n", r);
            return 2;
        }
    }

    std::string probeResp;
    PipeRpcCall("{\"op\":\"probe_encoders\"}", probeResp);
    std::printf("[BENCH] Hardware Encoder Probe: %s\n", probeResp.c_str());
    const bool hwZeroCopySupported = (probeResp.find("\"nvenc_d3d12_zerocopy\"") != std::string::npos);
    const bool hwD11ZeroCopy       = (probeResp.find("\"nvenc_d3d11_zerocopy\"") != std::string::npos);

    D3D12BenchExpect e1{};
    e1.expectZeroCopy      = hwZeroCopySupported;
    e1.expectTelemetry     = hwZeroCopySupported;
    e1.expectColorSpace    = "bt709";
    e1.expectAutomaticSplit = !lightweight;
    e1.runBackToBackSecond = true;
    e1.measureBaseline     = true;
    bool ok1 = RunD3D12PipelinedTest(
        fnTick, "Test 1: D3D12 Pipelined Zero-Copy AV1 Split + >90-Frame Fast Verify + Back-to-Back Sessions + Baseline",
        w2, h2, DXGI_FORMAT_B8G8R8A8_UNORM, 96, false, e1, "game_tick",
        ",\"codec\":\"auto\",\"zero_copy\":true",
        makePath("test1_d3d12_zerocopy_av1_split.mp4"));

    D3D12BenchExpect e2a{};
    e2a.expectZeroCopy     = hwZeroCopySupported;
    e2a.expectTelemetry    = hwZeroCopySupported;
    e2a.setHdr10ColorSpace = true;
    e2a.expectColorSpace   = "bt709";
    bool ok2a = RunD3D12PipelinedTest(
        fnTick, "Test 2A: D3D12 Zero-Copy HDR10 ST.2084 PQ -> ACES Tonemapped BT.709 10-bit HEVC",
        w1, h1, DXGI_FORMAT_R10G10B10A2_UNORM, 40, false, e2a, "game_tick",
        ",\"codec\":\"hevc\",\"zero_copy\":true,\"preserve_hdr10\":false",
        makePath("test2_d3d12_zerocopy_10bit_hevc.mp4"));

    D3D12BenchExpect e2b{};
    e2b.expectZeroCopy     = hwZeroCopySupported;
    e2b.expectTelemetry    = hwZeroCopySupported;
    e2b.setHdr10ColorSpace = true;
    e2b.useResizeBuffers1  = true;
    e2b.expectColorSpace   = "bt2020nc";
    e2b.expectColorTrc     = "smpte2084";
    bool ok2b = RunD3D12PipelinedTest(
        fnTick, "Test 2B: D3D12 Zero-Copy Native HDR10 Passthrough (BT.2020 PQ) + Mid-Flight ResizeBuffers1",
        w1, h1, DXGI_FORMAT_R10G10B10A2_UNORM, 40, true, e2b, "game_tick",
        ",\"codec\":\"hevc\",\"zero_copy\":true,\"preserve_hdr10\":true",
        makePath("test2b_d3d12_hdr10_pq_passthrough_resize.mp4"));

    D3D12BenchExpect e3{};
    e3.expectZeroCopy    = hwZeroCopySupported;
    e3.expectTelemetry   = hwZeroCopySupported;
    e3.useResizeBuffers1 = true;
    e3.expectColorSpace  = "bt709";
    bool ok3 = RunD3D12PipelinedTest(
        fnTick, "Test 3: D3D12 Zero-Copy L2 Compute ScRGB FP16 HDR (10-bit UAV) + Mid-Flight ResizeBuffers1",
        w1, h1, DXGI_FORMAT_R16G16B16A16_FLOAT, 40, true, e3, "game_tick",
        ",\"codec\":\"hevc\",\"zero_copy\":true",
        makePath("test3_d3d12_zerocopy_cs_fp16_resize.mp4"));

    // Safety #1 Stress Test: start at `width % 4 == 0` NV12 and hot-switch mid-stream to `(w1 - 2) x (h1 - 2)` (`width % 4 == 2`, forcing RGB fallback into locked NV12 canvas!)
    D3D12BenchExpect e4{};
    e4.expectZeroCopy    = false;
    e4.expectCopyQueue   = true;
    e4.expectSemiPlanar  = true;
    e4.useResizeBuffers1 = true;
    e4.resizeTargetW     = w1 - 2; // Non-multiple-of-4 width!
    e4.resizeTargetH     = h1 - 2;
    e4.expectColorSpace  = "bt709";
    bool ok4 = RunD3D12PipelinedTest(
        fnTick, "Test 4: D3D12 Path B NV12 -> Mid-Stream Non-Mod4 RGB Fallback Hot-Resize (Safety #1 Bounds Stress!)",
        w1, h1, DXGI_FORMAT_B8G8R8A8_UNORM, 40, true, e4, "game_tick",
        ",\"codec\":\"hevc\",\"zero_copy\":false",
        makePath("test4_d3d12_copyqueue_nv12_readback.mp4"));

    bool ok5 = RunD3D11Test(
        "Test 5: D3D11 Odd-Dimension Staging + BT.709 YUV + Exact Trailing-Frame Drain",
        wOdd, hOdd, 40, false, false, makePath("test5_d3d11_odd_window.mp4"));

    bool ok6 = RunD3D11Test(
        "Test 6: D3D11 In-VRAM Zero-Copy + GPU 8x8 Telemetry + Mid-Stream ResizeBuffers",
        w1, h1, 40, hwD11ZeroCopy, true, makePath("test6_d3d11_zerocopy.mp4"));

    // F5-1: Archiving a completed Zero-Copy MP4 before a subsequent D3D11 readback session must not fail EndSession().
    bool ok6b = ok6;
    if (ok6 && hwD11ZeroCopy) {
        const std::string t6Path = makePath("test6_d3d11_zerocopy.mp4");
        const std::string t6Arch = makePath("test6_d3d11_zerocopy_archived.mp4");
        std::error_code ec;
        std::filesystem::remove(t6Arch, ec);
        std::filesystem::rename(t6Path, t6Arch, ec);
        const bool moved = !ec && !std::filesystem::exists(t6Path, ec);
        ok6b = moved && RunD3D11Test(
            "Test 6b: D3D11 Readback After Archived Zero-Copy",
            w1, h1, 20, false, false, makePath("test6b_d3d11_readback_after_archived_zc.mp4"));
        std::error_code ec2;
        std::filesystem::rename(t6Arch, t6Path, ec2);
    }

    D3D12BenchExpect e7{};
    e7.expectZeroCopy  = hwZeroCopySupported;
    e7.expectTelemetry = hwZeroCopySupported;
    e7.simulateHitchMs = 90;
    bool ok7 = RunD3D12PipelinedTest(
        fnTick, "Test 7: Realtime VFR Microsecond IVF Timeline Under 90ms Render Hitch",
        w1, h1, DXGI_FORMAT_B8G8R8A8_UNORM, 22, false, e7, "realtime",
        ",\"codec\":\"hevc\",\"zero_copy\":true",
        makePath("test7_d3d12_realtime_vfr_hitch.mp4"));
    // F5-2: Also cover AV1 Zero-Copy realtime VFR so the final sample duration (>1 us) is verified on AV1 IVF->MP4.
    bool ok7b = ok7;
    if (probeResp.find("\"hw_av1\":true") != std::string::npos) {
        ok7b = RunD3D12PipelinedTest(
            fnTick, "Test 7b: Realtime VFR AV1 Zero-Copy Tail Duration",
            w1, h1, DXGI_FORMAT_B8G8R8A8_UNORM, 22, false, e7, "realtime",
            ",\"codec\":\"av1\",\"zero_copy\":true",
            makePath("test7b_d3d12_realtime_av1_vfr.mp4"));
    }

    D3D12BenchExpect readback = e4;
    readback.simulateHitchMs = 330;
    bool ok8 = RunD3D12PipelinedTest(fnTick, "Test 8: Path B NV12 VFR", w1, h1,
        DXGI_FORMAT_B8G8R8A8_UNORM, 22, false, readback, "realtime", R"(,"codec":"hevc","zero_copy":false)",
        makePath("test8_path_b_nv12_vfr.mp4"));
    readback.setHdr10ColorSpace = true;
    readback.expectColorSpace = "bt2020nc";
    readback.expectColorTrc = "smpte2084";
    bool ok9 = RunD3D12PipelinedTest(fnTick, "Test 9: Path B P010 PQ VFR", w1, h1,
        DXGI_FORMAT_R10G10B10A2_UNORM, 22, false, readback, "realtime", R"(,"codec":"hevc","zero_copy":false,"preserve_hdr10":true)",
        makePath("test9_path_b_p010_vfr.mp4"));
    std::printf("  Path B NV12 VFR=%d P010 VFR=%d\n", ok8, ok9);
    D3D12BenchExpect fall = readback;
    fall.setHdr10ColorSpace = true;
    fall.pqDowngrade = true;
    fall.verifyGameThread = true;
    fall.expectColorSpace = "bt709";
    fall.expectColorTrc = "bt709";
    bool ok10 = false;
    {
    using PFN_set_ext_ack = void(__cdecl*)(int);
    auto fnSetExtAck = reinterpret_cast<PFN_set_ext_ack>(GetProcAddress(hDll, "uecap_set_external_engine_ack_for_test"));
    if (fnSetExtAck) fnSetExtAck(1);
    EncoderFixture fixture(outDir, L"eight_bit");
    ok10 = fnSetExtAck && fixture.ready && RunD3D12PipelinedTest(fnTick, "Test 10: PQ P010 to SDR NV12 on encoder fallback + GameThread gate",
        320, 192, DXGI_FORMAT_R10G10B10A2_UNORM, 12, false, fall, "game_tick",
        R"(,"encoder":"software","codec":"hevc","zero_copy":false,"preserve_hdr10":true,"engine_capture_options":{"fixed_fps":60})",
        makePath("test10_pq_to_sdr_fallback.mp4"));
    if (fnSetExtAck) fnSetExtAck(0);
    }
    D3D12BenchExpect transition = e2b;
    transition.switchToSdr = true;
    bool ok11 = RunD3D12PipelinedTest(fnTick, "Test 11: locked PQ canvas with SDR source after resize", 640, 360,
        DXGI_FORMAT_R10G10B10A2_UNORM, 16, true, transition, "game_tick", R"(,"codec":"hevc","preserve_hdr10":true)",
        makePath("test11_pq_then_sdr_source.mp4"));
    bool cancelOk = true;
    for (const auto* mode : {L"stall_first", L"stall_writer"}) {
        EncoderFixture fixture(outDir, mode);
        D3D12BenchExpect stalled{};
        stalled.stall = mode;
        cancelOk &= fixture.ready && RunD3D12PipelinedTest(fnTick, "Stop interrupted child I/O", 1280, 720,
            DXGI_FORMAT_B8G8R8A8_UNORM, 24, false, stalled, "every_present", R"(,"encoder":"software","zero_copy":false)",
            makePath("cancelled_session.mp4"));
    }

    D3D12BenchExpect skip = e2a;
    skip.setHdr10ColorSpace = false;
    skip.skip = 3;
    bool ok12 = RunD3D12PipelinedTest(fnTick, "Test 12A: deterministic skip and file boundary", 640, 360,
        DXGI_FORMAT_B8G8R8A8_UNORM, 15, false, skip, "game_tick", R"(,"codec":"hevc","skip_initial_frames":3)",
        makePath("test12_skip_initial.mp4"));
    if (ok12) {
        D3D12BenchExpect skipHdr{};
        skipHdr.expectZeroCopy      = hwZeroCopySupported;
        skipHdr.expectTelemetry     = hwZeroCopySupported;
        skipHdr.skip                = 3;
        skipHdr.switchToHdr10OnSkip = true;
        skipHdr.expectColorSpace    = "bt2020nc";
        skipHdr.expectColorTrc      = "smpte2084";
        ok12 = RunD3D12PipelinedTest(fnTick, "Test 12B: SDR during skip_initial_frames=3 -> HDR10 PQ lock on Frame 3", 640, 360,
            DXGI_FORMAT_B8G8R8A8_UNORM, 15, false, skipHdr, "game_tick",
            R"(,"codec":"hevc","zero_copy":true,"preserve_hdr10":true,"skip_initial_frames":3)",
            makePath("test12b_skip_sdr_to_hdr10.mp4"));
    }
    if (ok12) {
        D3D12BenchExpect lateHdr{};
        lateHdr.expectZeroCopy   = hwZeroCopySupported;
        lateHdr.expectTelemetry  = hwZeroCopySupported;
        lateHdr.expectColorSpace = "bt2020nc";
        lateHdr.expectColorTrc   = "smpte2084";
        ok12 = RunD3D12PipelinedTest(fnTick, "Test 12C: Late-attached R10G10B10A2 HDR10 source_color_space override", 640, 360,
            DXGI_FORMAT_R10G10B10A2_UNORM, 12, false, lateHdr, "game_tick",
            R"(,"codec":"hevc","zero_copy":true,"preserve_hdr10":true,"source_color_space":"hdr10_pq")",
            makePath("test12c_late_hdr10_override.mp4"));
    }
    if (ok12) {
        // Exact regression check for `6.2 Sol` P1 finding:
        // D3D12 `R10G10B10A2` Path B semi-planar readback (`zero_copy:false`) with `source_color_space:"hdr10_pq"`,
        // `allow_10bit:true`, `preserve_hdr10:false` MUST tonemap PQ->BT.709 SDR P010 ONCE on GPU without CPU double-tonemapping!
        D3D12BenchExpect pathBHdrToSdr10{};
        pathBHdrToSdr10.expectZeroCopy   = false;
        pathBHdrToSdr10.expectCopyQueue  = true;
        pathBHdrToSdr10.expectSemiPlanar = true;
        pathBHdrToSdr10.pqDowngrade      = true;
        pathBHdrToSdr10.expectColorSpace = "bt709";
        pathBHdrToSdr10.expectColorTrc   = "bt709";
        ok12 = RunD3D12PipelinedTest(fnTick, "Test 12D: Path B R10G10B10A2 source_color_space=hdr10_pq -> Single-Pass BT.709 SDR 10-bit P010", 640, 360,
            DXGI_FORMAT_R10G10B10A2_UNORM, 12, false, pathBHdrToSdr10, "game_tick",
            R"(,"codec":"hevc","zero_copy":false,"allow_10bit":true,"preserve_hdr10":false,"source_color_space":"hdr10_pq")",
            makePath("test12d_path_b_hdr10_override_to_sdr_10bit.mp4"));
    }
    if (ok12) {
        // `UC-2` regression: `R10G10B10A2_UNORM` without `SetColorSpace1` MUST stay SDR (`swapchain_colorspace == 0`, `bt709`)
        // even when `preserve_hdr10:true` and even on a Windows System HDR monitor!
        D3D12BenchExpect r10Sdr{};
        r10Sdr.expectZeroCopy       = hwZeroCopySupported;
        r10Sdr.expectTelemetry      = hwZeroCopySupported;
        r10Sdr.setHdr10ColorSpace   = false;
        r10Sdr.expectSwapColorSpace = 0;
        r10Sdr.expectColorSpace     = "bt709";
        r10Sdr.expectColorTrc       = "bt709";
        ok12 = RunD3D12PipelinedTest(fnTick, "Test 12E: R10G10B10A2_UNORM SDR without SetColorSpace1 stays BT.709 SDR on Windows HDR", 640, 360,
            DXGI_FORMAT_R10G10B10A2_UNORM, 12, false, r10Sdr, "game_tick",
            R"(,"codec":"hevc","zero_copy":true,"preserve_hdr10":true)",
            makePath("test12e_r10_sdr_no_false_hdr10.mp4"));
    }
    if (ok12) {
        // `UC-2` plain `start` (NO `engine_capture_options`, NO `fixed_fps`!) late-attach UE HDR auto-detection:
        // When the native C++ GameThread bridge is active (`uecap_set_gt_bridge_active_for_test`), a plain `start` on a late-attached
        // `R10G10B10A2_UNORM` swapchain without observed `SetColorSpace1` MUST enter `"starting"`, queue `probe_hdr`,
        // and promote to HDR10 PQ upon `engine_ack(detected_source_color_space="hdr10_pq")`!
        using PFN_set_gt_bridge = void(*)(int);
        auto fnSetBridge = reinterpret_cast<PFN_set_gt_bridge>(GetProcAddress(hDll, "uecap_set_gt_bridge_active_for_test"));
        auto fnSetExtAck = reinterpret_cast<PFN_set_gt_bridge>(GetProcAddress(hDll, "uecap_set_external_engine_ack_for_test"));
        if (!fnSetBridge || !fnSetExtAck) {
            ok12 = false;
        } else {
            fnSetBridge(1);
            fnSetExtAck(1);
            D3D12BenchExpect ackHdr{};
            ackHdr.expectZeroCopy     = hwZeroCopySupported;
            ackHdr.expectTelemetry    = hwZeroCopySupported;
            ackHdr.setHdr10ColorSpace = false;
            ackHdr.verifyGameThread   = true;
            ackHdr.ackDetectedHdr10   = true;
            ackHdr.expectColorSpace   = "bt2020nc";
            ackHdr.expectColorTrc     = "smpte2084";
            ok12 = RunD3D12PipelinedTest(fnTick, "Test 12F: Plain start (no engine_capture_options) late-attached R10G10B10A2_UNORM promoted via probe_hdr engine_ack", 640, 360,
                DXGI_FORMAT_R10G10B10A2_UNORM, 12, false, ackHdr, "game_tick",
                R"(,"codec":"hevc","zero_copy":true,"preserve_hdr10":true)",
                makePath("test12f_late_engine_ack_hdr10.mp4"));
            fnSetExtAck(0);
            if (ok12) {
                // `UC-2` no-tick fallback: if GameThread bridge was armed earlier (e.g. before map unload) and 0 GameThread
                // ticks arrive during `probe_hdr`, plain `every_present` `start` MUST fall back cleanly to DXGI color space and
                // record normally instead of failing with `engine_ack_timeout`!
                D3D12BenchExpect noTickFb{};
                noTickFb.expectZeroCopy       = hwZeroCopySupported;
                noTickFb.expectTelemetry      = hwZeroCopySupported;
                noTickFb.setHdr10ColorSpace   = false;
                noTickFb.waitStartingFallback = true;
                noTickFb.expectColorSpace     = "bt709";
                noTickFb.expectColorTrc       = "bt709";
                ok12 = RunD3D12PipelinedTest(nullptr, "Test 12G: Plain start probe_hdr zero-tick fallback to DXGI color space", 640, 360,
                    DXGI_FORMAT_R10G10B10A2_UNORM, 8, false, noTickFb, "every_present",
                    R"(,"codec":"hevc","zero_copy":true,"preserve_hdr10":true,"engine_ack_timeout_ms":120,"engine_capture_options":{})",
                    makePath("test12g_probe_hdr_notick_fallback.mp4"));
            }
            fnSetBridge(0);
        }
    }
    if (ok12) {
        // `UC-4` low-FPS (`2 fps`, `96` frames = `48.0s` MP4 duration, `> 90` branch) native `EncoderPipe::VerifyDecodedCount` check!
        D3D12BenchExpect lowFps96{};
        lowFps96.expectZeroCopy   = hwZeroCopySupported;
        lowFps96.expectTelemetry  = hwZeroCopySupported;
        lowFps96.fpsOverride      = 2;
        lowFps96.expectColorSpace = "bt709";
        lowFps96.expectColorTrc   = "bt709";
        ok12 = RunD3D12PipelinedTest(nullptr, "Test 12H: Native >90-frame VerifyDecodedCount at 2 fps (96 frames, 48.0s)", 320, 192,
            DXGI_FORMAT_B8G8R8A8_UNORM, 96, false, lowFps96, "every_present",
            R"(,"codec":"hevc","zero_copy":true,"strict_no_drop":true)",
            makePath("test12h_2fps_96f_final_gop_verify.mp4"));
    }
    std::printf("  PQ downgrade/ack=%d HDR color switch=%d skip=%d\n", ok10, ok11, ok12);
    D3D12BenchExpect qsv{};
    qsv.preferredVendor = 0x8086;
    qsv.expectSemiPlanar = true;
    qsv.expectColorSpace = "bt709";
    qsv.simulateHitchMs = 275;
    bool ok13 = RunD3D12PipelinedTest(fnTick, "Test 13: Intel adapter-derived QSV VFR + Hybrid NVIDIA->Intel QSV Cascade", 640, 360,
        DXGI_FORMAT_B8G8R8A8_UNORM, 16, false, qsv, "realtime", R"(,"codec":"hevc","encoder":"qsv","zero_copy":false)",
        makePath("test13_qsv_vfr.mp4"));
    if (ok13 && hwZeroCopySupported) {
        D3D12BenchExpect hybridQsv{};
        hybridQsv.preferredVendor  = 0x10DE; // Render on NVIDIA dGPU, encode on Intel iGPU QSV (`Perf #A` regression check!)
        hybridQsv.expectSemiPlanar = true;
        hybridQsv.expectColorSpace = "bt709";
        ok13 = RunD3D12PipelinedTest(fnTick, "Test 13B: Hybrid NVIDIA dGPU Render -> Intel iGPU QSV Path B Cross-Vendor Encode", 640, 360,
            DXGI_FORMAT_B8G8R8A8_UNORM, 16, false, hybridQsv, "game_tick", R"(,"codec":"hevc","encoder":"qsv","zero_copy":false)",
            makePath("test13b_hybrid_nv_to_qsv.mp4"));
    }
    D3D12BenchExpect slow{};
    slow.expectZeroCopy = hwZeroCopySupported;
    slow.delayBetweenFrames = 85;
    bool ok14 = RunD3D12PipelinedTest(fnTick, "Test 14: low-throughput split gate", w2, h2,
        DXGI_FORMAT_B8G8R8A8_UNORM, 8, false, slow, "every_present", R"(,"codec":"hevc")",
        makePath("test14_low_rate_split_off.mp4"));

    bool ok17 = true;
    if (hwZeroCopySupported) {
        ok17 &= RunZeroCopyLookaheadStopComboTest(true, 640, 360, makePath("test17a_d3d12_zc_lookahead_stop.mp4"));
    }
    if (hwD11ZeroCopy) {
        ok17 &= RunZeroCopyLookaheadStopComboTest(false, 640, 360, makePath("test17b_d3d11_zc_lookahead_stop.mp4"));
    }
    bool ok18  = RunPresentDoNotWaitCancelTest(fnTick, 640, 360, makePath("test18_present_do_not_wait_cancel.mp4"));
    bool ok18b = RunGameTickHonestPacingTest(hDll, fnTick, makePath("test18b_game_tick_pacing"));

    fnShut();
    FreeLibrary(hDll);
    bool modesOk = true;
    if (hwD11ZeroCopy) {
        for (bool async : {false, true}) {
            const auto path = makePath(async ? "test16_async_lookahead.mp4" : "test15_sync_uhq.mp4");
            auto wide = std::filesystem::path(std::u8string(path.begin(), path.end())).wstring();
            modesOk &= RunNvencCompletionBench(wide, async) && VerifyRecording(path, L"ramp", 12, L"cfr");
        }
    }

    const bool hostOk = ok8 && VerifyHostControls(outDir, dllPath);
    std::printf("\n[BENCH SUMMARY] ok0=%d ok1=%d ok2a=%d ok2b=%d ok3=%d ok4=%d ok5=%d ok6=%d ok6b=%d ok7=%d ok7b=%d "
                "ok8=%d ok9=%d ok10=%d ok11=%d ok12=%d ok13=%d ok14=%d ok17=%d ok18=%d ok18b=%d cancellation=%d nvenc_modes=%d host=%d\n",
                ok0, ok1, ok2a, ok2b, ok3, ok4, ok5, ok6, ok6b, ok7, ok7b, ok8, ok9, ok10, ok11, ok12, ok13, ok14, ok17, ok18, ok18b, cancelOk, modesOk, hostOk);
    return (ok0 && ok1 && ok2a && ok2b && ok3 && ok4 && ok5 && ok6 && ok6b && ok7 && ok7b && ok8 && ok9 && ok10 && ok11 && ok12 && ok13 && ok14 && ok17 && ok18 && ok18b && cancelOk && modesOk && hostOk) ? 0 : 2;
}

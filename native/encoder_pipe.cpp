#include "encoder_pipe.h"
#include "minhook_lite.h"

#include <dxgi1_4.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <charconv>
#include <sstream>

namespace uecap {

namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string WideToUtf8Short(const std::wstring& w) {
    if (w.empty()) return "";
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

bool FileExistsW(const std::wstring& p) {
    if (p.empty()) return false;
    DWORD attr = GetFileAttributesW(p.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

std::wstring CanonicalizeLocalFfmpegPath(const std::wstring& raw) {
    if (raw.empty()) return L"";
    if (raw.size() >= 2 && raw[0] == L'\\' && raw[1] == L'\\') return L""; // Disallow UNC shares
    wchar_t fullBuf[MAX_PATH]{};
    DWORD n = GetFullPathNameW(raw.c_str(), MAX_PATH, fullBuf, nullptr);
    if (n == 0 || n >= MAX_PATH) return L"";
    std::wstring full(fullBuf, n);
    if (!FileExistsW(full)) return L"";
    size_t slash = full.find_last_of(L"\\/");
    std::wstring leaf = (slash == std::wstring::npos) ? full : full.substr(slash + 1);
    if (_wcsicmp(leaf.c_str(), L"ffmpeg.exe") != 0) return L"";
    return full;
}

std::wstring QuoteArgW(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring q = L"\"";
    for (wchar_t c : arg) {
        if (c == L'\"') q += L"\\\"";
        else q += c;
    }
    q += L"\"";
    return q;
}

std::wstring HardwareDeviceArgs(const EncoderCandidate& candidate, int ordinal) {
    if (candidate.qsvChildDevice)
        return L" -init_hw_device qsv=hw:hw,child_device=" + std::to_wstring(ordinal) + L",child_device_type=d3d11va -filter_hw_device hw";
    if (candidate.vendorTag == "intel") return L" -init_hw_device d3d11va=dx:" + std::to_wstring(ordinal) +
                                  L" -init_hw_device qsv=hw@dx -filter_hw_device hw";
    if (candidate.vendorTag == "amd") return L" -init_hw_device d3d11va=hw:" + std::to_wstring(ordinal) + L" -filter_hw_device hw";
    return {};
}

// Streamable Matroska keeps the track's nominal frame rate separate from the timestamp
// resolution. Hardware encoders such as QSV require both quantities at initialization.
using Bytes = std::vector<uint8_t>;

void AppendBigEndian(Bytes& dst, uint64_t value, unsigned count) {
    while (count) dst.push_back(static_cast<uint8_t>(value >> (8 * --count)));
}

void AppendElementHeader(Bytes& dst, uint32_t id, uint64_t size) {
    unsigned idBytes = id > 0xffffff ? 4u : id > 0xffff ? 3u : id > 0xff ? 2u : 1u;
    AppendBigEndian(dst, id, idBytes);
    unsigned width = 1;
    while (size >= (uint64_t{1} << (7 * width)) - 1) ++width;
    AppendBigEndian(dst, size | (uint64_t{1} << (7 * width)), width);
}

void AppendBytes(Bytes& dst, uint32_t id, const void* src, size_t size) {
    AppendElementHeader(dst, id, size);
    const auto* data = static_cast<const uint8_t*>(src);
    dst.insert(dst.end(), data, data + size);
}

void AppendInt(Bytes& dst, uint32_t id, uint64_t value) {
    unsigned bytes = 1;
    for (auto rest = value >> 8; rest; rest >>= 8) ++bytes;
    AppendElementHeader(dst, id, bytes);
    AppendBigEndian(dst, value, bytes);
}

Bytes MatroskaHeader(const EncoderConfig& cfg) {
    Bytes file, header, info, tracks, track, video;
    AppendInt(header, 0x4286, 1);
    AppendInt(header, 0x42f7, 1);
    AppendInt(header, 0x42f2, 4);
    AppendInt(header, 0x42f3, 8);
    AppendBytes(header, 0x4282, "matroska", 8);
    AppendInt(header, 0x4287, 4);
    AppendInt(header, 0x4285, 2);
    AppendBytes(file, 0x1a45dfa3, header.data(), header.size());
    AppendBigEndian(file, 0x18538067, 4);
    AppendBigEndian(file, 0x01ffffffffffffffULL, 8); // Unknown segment length on stdin.
    AppendInt(info, 0x2ad7b1, 1000); // Nanoseconds per timestamp tick.
    AppendBytes(info, 0x4d80, "UECapture", 9);
    AppendBytes(info, 0x5741, "UECapture", 9);
    AppendBytes(file, 0x1549a966, info.data(), info.size());

    const char* tag = "NV12";
    if (cfg.pixFmt == simd::OutputPixFmt::P010LE) tag = "Y3\x0b\x0a"; // planar YUV420P10LE
    if (cfg.pixFmt == simd::OutputPixFmt::X2BGR10LE) tag = "G3\x00\x0a"; // planar GBRP10LE
    if (cfg.pixFmt == simd::OutputPixFmt::BGR0) tag = "BGR\0";
    if (cfg.pixFmt == simd::OutputPixFmt::RGB0) tag = "RGB\0";
    BITMAPINFOHEADER bitmap{};
    bitmap.biSize = sizeof(bitmap);
    bitmap.biWidth = cfg.width;
    bitmap.biHeight = cfg.height;
    bitmap.biPlanes = 1;
    bitmap.biBitCount = cfg.pixFmt == simd::OutputPixFmt::NV12 ? 12 :
                        cfg.pixFmt == simd::OutputPixFmt::P010LE ? 24 :
                        cfg.pixFmt == simd::OutputPixFmt::X2BGR10LE ? 48 : 32;
    std::memcpy(&bitmap.biCompression, tag, 4);
    bitmap.biSizeImage = cfg.width * cfg.height * bitmap.biBitCount / 8;
    AppendInt(track, 0xd7, 1);
    AppendInt(track, 0x73c5, 1);
    AppendInt(track, 0x83, 1);
    AppendInt(track, 0x23e383, static_cast<uint64_t>(1.e9 / cfg.fps + .5));
    AppendBytes(track, 0x86, "V_MS/VFW/FOURCC", 15);
    AppendBytes(track, 0x63a2, &bitmap, sizeof(bitmap));
    AppendInt(video, 0xb0, cfg.width);
    AppendInt(video, 0xba, cfg.height);
    AppendBytes(track, 0xe0, video.data(), video.size());
    AppendBytes(tracks, 0xae, track.data(), track.size());
    AppendBytes(file, 0x1654ae6b, tracks.data(), tracks.size());
    return file;
}

bool CreateEncoderInput(HANDLE& read, HANDLE& write, SECURITY_ATTRIBUTES& inheritable) {
    static std::atomic<unsigned long> serial{0};
    wchar_t name[128];
    std::swprintf(name, 128, L"\\\\.\\pipe\\uecap_input_%lu_%lu", GetCurrentProcessId(), ++serial);
    write = CreateNamedPipeW(name, PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 1 << 20, 0, 0, nullptr);
    if (write == INVALID_HANDLE_VALUE) return false;
    read = CreateFileW(name, GENERIC_READ, 0, &inheritable, OPEN_EXISTING, 0, nullptr);
    if (read != INVALID_HANDLE_VALUE) return true;
    CloseHandle(write);
    return false;
}

// Spawn child with explicit `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` (`Practical-Note`)
BOOL SpawnPipeChildExplicitHandles(
    const std::wstring& exePath,
    std::wstring        cmdLine,
    HANDLE              hStdIn,
    HANDLE              hStdErr,
    DWORD               priorityFlags,
    PROCESS_INFORMATION& outPi)
{
    std::vector<wchar_t> mutableCmd(cmdLine.begin(), cmdLine.end());
    mutableCmd.push_back(L'\0');

    HANDLE inheritList[2]{};
    DWORD handleCount = 0;
    if (hStdIn) inheritList[handleCount++] = hStdIn;
    if (hStdErr && hStdErr != hStdIn) inheritList[handleCount++] = hStdErr;

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (!InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize)) {
        return FALSE;
    }
    if (handleCount > 0 && !UpdateProcThreadAttribute(
            attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            inheritList, handleCount * sizeof(HANDLE), nullptr, nullptr))
    {
        DeleteProcThreadAttributeList(attrList);
        return FALSE;
    }

    STARTUPINFOEXW siEx{};
    siEx.StartupInfo.cb          = sizeof(STARTUPINFOEXW);
    siEx.StartupInfo.dwFlags     = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    siEx.StartupInfo.wShowWindow = SW_HIDE;
    siEx.StartupInfo.hStdInput   = hStdIn;
    siEx.StartupInfo.hStdOutput  = hStdErr;
    siEx.StartupInfo.hStdError   = hStdErr;
    siEx.lpAttributeList         = attrList;

    BOOL ok = CreateProcessW(
        exePath.c_str(),
        mutableCmd.data(),
        nullptr, nullptr,
        handleCount > 0 ? TRUE : FALSE,
        CREATE_NO_WINDOW | priorityFlags | EXTENDED_STARTUPINFO_PRESENT,
        nullptr, nullptr,
        &siEx.StartupInfo,
        &outPi);

    DeleteProcThreadAttributeList(attrList);
    return ok;
}

DWORD ResolveShortProbeThreads() noexcept {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    DWORD n = si.dwNumberOfProcessors;
    if (n < 1u) n = 1u;
    if (n > 8u) n = 8u;
    return n;
}

bool IsUnsupportedThreadsOptionError(const std::string& out) noexcept {
    return out.find("Unrecognized option") != std::string::npos ||
           out.find("Option threads not found") != std::string::npos ||
           out.find("Failed to set value") != std::string::npos;
}

} // namespace

bool EncoderPipe::EnsureParentDirs(const std::wstring& path) {
    const auto parent = std::filesystem::path(path).parent_path();
    std::error_code ec;
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    return !ec;
}

bool EncoderPipe::VerifyDecodedCount(const std::wstring& ffmpeg, const std::wstring& path, uint64_t expected,
                                     std::string* outFailureReason) {
    auto setFail = [&](const std::string& r) {
        if (outFailureReason && outFailureReason->empty()) *outFailureReason = r;
    };
    if (outFailureReason) outFailureReason->clear();
    if (ffmpeg.empty() || expected == 0) {
        setFail("verify_probe_failed");
        return false;
    }
    // For short clips (<= 90 frames), full frame decode verification completes in < 100 ms.
    if (expected <= 90) {
        const int frames = ProbeDecodedVideo(ffmpeg, path, &m_cancelled).frames;
        if (m_cancelled.load()) { setFail("verify_probe_cancelled"); return false; }
        if (frames < 0) { setFail("verify_probe_failed"); return false; }
        if (static_cast<uint64_t>(frames) != expected) { setFail("decoded_frame_count_mismatch"); return false; }
        return true;
    }

    // `UC-4`: On long 4K 10-bit HEVC/AV1 sessions, stream the packet table (`-show_packets`) line-by-line
    // with O(3 GOPs) memory (no fixed 64 MiB stdout cap), AND multithread-decode the head frames plus the
    // final GOP (`last_kf_idx .. EOF`) so any corrupt/truncated tail packet is caught without OOMing.
    const std::wstring probe = (std::filesystem::path(ffmpeg).parent_path() / L"ffprobe.exe").wstring();
    auto runHiddenToolStream = [&](const std::wstring& exe, const std::wstring& args, DWORD timeoutMs,
                                   auto&& onLine, bool& outCallbackRejected,
                                   const char* nonZeroExitReason = "verify_probe_failed") -> bool {
        outCallbackRejected = false;
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE rPipe = nullptr, wPipe = nullptr;
        if (!CreatePipe(&rPipe, &wPipe, &sa, 65536)) { setFail("verify_probe_failed"); return false; }
        SetHandleInformation(rPipe, HANDLE_FLAG_INHERIT, 0);
        PROCESS_INFORMATION child{};
        const bool spawned = SpawnPipeChildExplicitHandles(exe, args, nullptr, wPipe, 0, child) != FALSE;
        CloseHandle(wPipe);
        if (!spawned) {
            CloseHandle(rPipe);
            setFail("verify_probe_failed");
            return false;
        }
        CloseHandle(child.hThread);
        static constexpr size_t kMaxLineBytes = 1024u * 1024u;
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        bool clean = true;
        bool timedOut = false;
        bool overflowed = false;
        std::string lineBuf;
        lineBuf.reserve(256);
        auto feedBytes = [&](const char* data, DWORD len) {
            for (DWORD i = 0; i < len && clean; ++i) {
                const char ch = data[i];
                if (ch == '\n') {
                    if (!lineBuf.empty() && lineBuf.back() == '\r') lineBuf.pop_back();
                    if (!onLine(lineBuf)) {
                        clean = false;
                        outCallbackRejected = true;
                    }
                    lineBuf.clear();
                } else if (lineBuf.size() < kMaxLineBytes) {
                    lineBuf.push_back(ch);
                } else {
                    clean = false;
                    overflowed = true;
                }
            }
        };
        char buf[8192];
        for (;;) {
            const DWORD st = WaitForSingleObject(child.hProcess, 5);
            DWORD avail = 0, got = 0;
            while (PeekNamedPipe(rPipe, nullptr, 0, nullptr, &avail, nullptr) && avail &&
                   ReadFile(rPipe, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) && got) {
                if (clean) feedBytes(buf, got);
            }
            if (!clean) {
                TerminateProcess(child.hProcess, 1);
                WaitForSingleObject(child.hProcess, 1000);
                break;
            }
            if (st == WAIT_OBJECT_0) {
                while (ReadFile(rPipe, buf, sizeof(buf), &got, nullptr) && got) {
                    if (clean) feedBytes(buf, got);
                }
                if (clean && !lineBuf.empty()) {
                    if (lineBuf.back() == '\r') lineBuf.pop_back();
                    if (!onLine(lineBuf)) {
                        clean = false;
                        outCallbackRejected = true;
                    }
                    lineBuf.clear();
                }
                break;
            }
            if (st != WAIT_TIMEOUT || m_cancelled.load() || GetTickCount64() >= deadline) {
                if (GetTickCount64() >= deadline && !m_cancelled.load()) timedOut = true;
                TerminateProcess(child.hProcess, 1);
                WaitForSingleObject(child.hProcess, 1000);
                clean = false;
                break;
            }
        }
        DWORD code = 1;
        GetExitCodeProcess(child.hProcess, &code);
        CloseHandle(child.hProcess);
        CloseHandle(rPipe);
        if (m_cancelled.load()) setFail("verify_probe_cancelled");
        else if (overflowed) setFail("verify_probe_overflow");
        else if (timedOut) setFail("verify_probe_timeout");
        else if (!outCallbackRejected && (!clean || code != 0)) setFail(nonZeroExitReason);
        return clean && code == 0;
    };
    auto runHiddenTool = [&](const std::wstring& exe, const std::wstring& args, std::string* outStdout, DWORD timeoutMs,
                             const char* nonZeroExitReason = "verify_probe_failed") -> bool {
        static constexpr size_t kMaxCaptureBytes = 64u * 1024u * 1024u;
        bool cbRej = false;
        const bool ok = runHiddenToolStream(exe, args, timeoutMs, [&](const std::string& line) -> bool {
            if (!outStdout) return true;
            if (outStdout->size() + line.size() + 1 > kMaxCaptureBytes) {
                setFail("verify_probe_overflow");
                return false;
            }
            outStdout->append(line);
            outStdout->push_back('\n');
            return true;
        }, cbRej, nonZeroExitReason);
        return ok;
    };

    auto parseFramemd5 = [](const std::string& raw, int64_t defTbNum, int64_t defTbDen, bool allowMidSeekMmco,
                            std::vector<int64_t>* outPts, int64_t* outTbNum, int64_t* outTbDen, bool* outSawMmco) -> bool {
        outPts->clear();
        *outTbNum = defTbNum;
        *outTbDen = defTbDen;
        *outSawMmco = false;
        bool prevWasMmco = false;
        std::istringstream ss(raw);
        for (std::string line; std::getline(ss, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            if (line[0] == '#') {
                prevWasMmco = false;
                if (line.starts_with("#tb 0:")) {
                    const char* b = line.data() + 6;
                    const char* e = line.data() + line.size();
                    while (b < e && *b == ' ') ++b;
                    const char* slash = static_cast<const char*>(std::memchr(b, '/', static_cast<size_t>(e - b)));
                    if (slash) {
                        int64_t n = 0, d = 0;
                        auto pn = std::from_chars(b, slash, n);
                        auto pd = std::from_chars(slash + 1, e, d);
                        if (pn.ec == std::errc{} && pn.ptr == slash && pd.ec == std::errc{} && pd.ptr == e && n > 0 && d > 0) {
                            *outTbNum = n;
                            *outTbDen = d;
                        }
                    }
                }
                continue;
            }
            if (!line.starts_with("0,")) {
                if (allowMidSeekMmco &&
                    (line.find("mmco: unref short failure") != std::string::npos ||
                     (prevWasMmco && line.find("Last message repeated") != std::string::npos))) {
                    *outSawMmco = true;
                    prevWasMmco = true;
                    continue;
                }
                return false;
            }
            prevWasMmco = false;
            const size_t c1 = line.find(',');
            const size_t c2 = (c1 == std::string::npos) ? std::string::npos : line.find(',', c1 + 1);
            const size_t c3 = (c2 == std::string::npos) ? std::string::npos : line.find(',', c2 + 1);
            if (c2 == std::string::npos || c3 == std::string::npos) return false;
            const char* pb = line.data() + c2 + 1;
            const char* pe = line.data() + c3;
            while (pb < pe && *pb == ' ') ++pb;
            while (pe > pb && *(pe - 1) == ' ') --pe;
            int64_t ptsVal = 0;
            auto pr = std::from_chars(pb, pe, ptsVal);
            if (pr.ec != std::errc{} || pr.ptr != pe) return false;
            outPts->push_back(ptsVal);
        }
        return true;
    };

    struct PktMeta {
        int64_t pts = 0;
        bool hasPts = false;
    };
    uint64_t pktCount = 0;
    uint64_t windowBaseIdx = 0;
    std::vector<PktMeta> windowPkts;
    windowPkts.reserve(static_cast<size_t>(std::min<uint64_t>(expected, 4096u)));
    std::vector<uint64_t> kfIndices; // Retain at most the last 3 keyframe indices (O(3 GOPs) memory).
    int64_t maxAllPts = 0;
    bool hasAnyPts = false;
    int64_t tbNum = 0, tbDen = 0;
    int64_t hdrFrames = -1;

    const std::wstring pktArgs = QuoteArgW(probe) +
        L" -v error -select_streams v:0 -show_packets -show_entries stream=time_base,nb_frames:packet=pts,flags -of compact " +
        QuoteArgW(path);
    const DWORD pktTimeoutMs = static_cast<DWORD>(std::clamp<uint64_t>(20000ull + (expected / 25000ull) * 1000ull, 20000ull, 300000ull));
    bool pktCbRej = false;
    const bool pktProbeOk = runHiddenToolStream(probe, pktArgs, pktTimeoutMs, [&](const std::string& line) -> bool {
        if (line.empty()) return true;
        if (line.starts_with("packet|")) {
            PktMeta pm{};
            bool isKf = false;
            size_t pos = 7;
            while (pos < line.size()) {
                size_t next = line.find('|', pos);
                if (next == std::string::npos) next = line.size();
                std::string_view tok(line.data() + pos, next - pos);
                if (tok.starts_with("pts=") && tok != "pts=N/A") {
                    int64_t v = 0;
                    auto pr = std::from_chars(tok.data() + 4, tok.data() + tok.size(), v);
                    if (pr.ec == std::errc{} && pr.ptr == tok.data() + tok.size()) {
                        pm.pts = v;
                        pm.hasPts = true;
                    }
                } else if (tok.starts_with("flags=")) {
                    if (tok.substr(6).find('K') != std::string_view::npos) isKf = true;
                }
                pos = next + 1;
            }
            if (isKf) {
                kfIndices.push_back(pktCount);
                if (kfIndices.size() > 3u) {
                    kfIndices.erase(kfIndices.begin());
                    const uint64_t newBase = kfIndices.front();
                    if (newBase > windowBaseIdx) {
                        const size_t drop = static_cast<size_t>(std::min<uint64_t>(newBase - windowBaseIdx, windowPkts.size()));
                        windowPkts.erase(windowPkts.begin(), windowPkts.begin() + static_cast<ptrdiff_t>(drop));
                        windowBaseIdx += drop;
                    }
                }
            }
            if (pm.hasPts) {
                if (!hasAnyPts || pm.pts > maxAllPts) maxAllPts = pm.pts;
                hasAnyPts = true;
            }
            constexpr size_t kMaxWindowPkts = 262144u;
            if (windowPkts.size() >= kMaxWindowPkts) {
                setFail("verify_probe_overflow");
                return false;
            }
            windowPkts.push_back(pm);
            ++pktCount;
            return true;
        }
        if (line.starts_with("stream|")) {
            size_t pos = 7;
            while (pos < line.size()) {
                size_t next = line.find('|', pos);
                if (next == std::string::npos) next = line.size();
                std::string_view tok(line.data() + pos, next - pos);
                if (tok.starts_with("time_base=")) {
                    std::string_view tb = tok.substr(10);
                    size_t sl = tb.find('/');
                    if (sl != std::string_view::npos) {
                        int64_t n = 0, d = 0;
                        auto pn = std::from_chars(tb.data(), tb.data() + sl, n);
                        auto pd = std::from_chars(tb.data() + sl + 1, tb.data() + tb.size(), d);
                        if (pn.ec == std::errc{} && pn.ptr == tb.data() + sl &&
                            pd.ec == std::errc{} && pd.ptr == tb.data() + tb.size()) {
                            tbNum = n;
                            tbDen = d;
                        }
                    }
                } else if (tok.starts_with("nb_frames=") && tok != "nb_frames=N/A") {
                    std::from_chars(tok.data() + 10, tok.data() + tok.size(), hdrFrames);
                }
                pos = next + 1;
            }
            return true;
        }
        setFail("verify_probe_failed");
        return false;
    }, pktCbRej);
    if (!pktProbeOk) return false;

    if (pktCount != expected) { setFail("decoded_frame_count_mismatch"); return false; }
    if (hdrFrames > 0 && static_cast<uint64_t>(hdrFrames) != expected) { setFail("decoded_frame_count_mismatch"); return false; }
    if (tbNum <= 0 || tbDen <= 0) { setFail("verify_probe_failed"); return false; }

    const uint64_t lastKfIdx = kfIndices.empty() ? 0ull : kfIndices.back();
    if (lastKfIdx > 0) {
        std::string headOut;
        const std::wstring headArgs = QuoteArgW(ffmpeg) +
            L" -v error -xerror -threads 0 -i " + QuoteArgW(path) +
            L" -map 0:v:0 -fps_mode passthrough -frames:v 2 -f framemd5 -";
        std::vector<int64_t> headPts;
        int64_t hNum = 0, hDen = 0;
        bool hMmco = false;
        if (!runHiddenTool(ffmpeg, headArgs, &headOut, 15000, "verify_decode_failed") ||
            !parseFramemd5(headOut, tbNum, tbDen, false, &headPts, &hNum, &hDen, &hMmco) ||
            headPts.size() < 2) {
            setFail("verify_decode_failed");
            return false;
        }
    }

    // Build candidate seek keyframes from retained trailing GOPs (plus 0 when the full window is still retained).
    std::vector<uint64_t> candidateKfs;
    candidateKfs.push_back(lastKfIdx);
    if (lastKfIdx > 0) {
        if (kfIndices.size() >= 2 && kfIndices[kfIndices.size() - 2] != lastKfIdx) {
            candidateKfs.push_back(kfIndices[kfIndices.size() - 2]);
        }
        if (kfIndices.size() >= 3 && kfIndices[kfIndices.size() - 3] != candidateKfs.back()) {
            candidateKfs.push_back(kfIndices[kfIndices.size() - 3]);
        }
        if (windowBaseIdx == 0 && candidateKfs.back() != 0) candidateKfs.push_back(0);
    }

    for (size_t attempt = 0; attempt < candidateKfs.size(); ++attempt) {
        const uint64_t startKfIdx = candidateKfs[attempt];
        if (startKfIdx < windowBaseIdx) { setFail("verify_decode_failed"); return false; }
        bool hasSeekPts = false;
        int64_t minSeekPts = 0;
#pragma loop(no_vector)
        for (uint64_t i = startKfIdx; i < pktCount; ++i) {
            const PktMeta& pm = windowPkts[static_cast<size_t>(i - windowBaseIdx)];
            if (pm.hasPts) {
                if (!hasSeekPts || pm.pts < minSeekPts) minSeekPts = pm.pts;
                hasSeekPts = true;
            }
        }

        std::wstring tailArgs;
        if (startKfIdx > 0 && hasSeekPts) {
            const double rawSec = (static_cast<double>(minSeekPts) - 0.25) *
                                  (static_cast<double>(tbNum) / static_cast<double>(tbDen));
            const double seekSec = rawSec > 0.0 ? rawSec : 0.0;
            char cbuf[64]{};
            auto tc = std::to_chars(cbuf, cbuf + sizeof(cbuf) - 1, seekSec, std::chars_format::fixed, 6);
            if (tc.ec != std::errc{}) return false;
            const std::wstring seekW = Utf8ToWide(std::string(cbuf, static_cast<size_t>(tc.ptr - cbuf)));
            tailArgs = QuoteArgW(ffmpeg) +
                L" -v error -xerror -threads 0 -noaccurate_seek -ss " + seekW +
                L" -copyts -i " + QuoteArgW(path) +
                L" -map 0:v:0 -fps_mode passthrough -enc_time_base demux -f framemd5 -";
        } else {
            tailArgs = QuoteArgW(ffmpeg) +
                L" -v error -xerror -threads 0 -copyts -i " + QuoteArgW(path) +
                L" -map 0:v:0 -fps_mode passthrough -enc_time_base demux -f framemd5 -";
        }

        std::string tailOut;
        std::vector<int64_t> decPts;
        int64_t outTbNum = 0, outTbDen = 0;
        bool sawMmco = false;
        if (!runHiddenTool(ffmpeg, tailArgs, &tailOut, 30000, "verify_decode_failed") ||
            !parseFramemd5(tailOut, tbNum, tbDen, startKfIdx > 0, &decPts, &outTbNum, &outTbDen, &sawMmco)) {
            setFail("verify_decode_failed");
            return false; // Hard decode failure or non-MMCO bitstream diagnostic -> reject immediately!
        }

        // If `attempt == 0` (`startKfIdx == lastKfIdx > 0`) emitted H.264 Open-GOP mid-seek `mmco`, step back one GOP
        // so `lastKfIdx` itself is entered with a warm DPB!
        if (attempt == 0 && startKfIdx > 0 && sawMmco && candidateKfs.size() > 1) {
            continue;
        }

        const uint64_t reqStart = (startKfIdx == 0) ? 0ull : lastKfIdx;
        if (decPts.size() < static_cast<size_t>(pktCount - reqStart)) {
            if (attempt + 1 < candidateKfs.size()) continue;
            setFail("decoded_frame_count_mismatch");
            return false;
        }

        bool allTailPtsMatched = true;
        if (hasAnyPts) {
            int64_t maxDec = decPts[0];
#pragma loop(no_vector)
            for (size_t i = 0; i < decPts.size(); ++i) {
                if (decPts[i] > maxDec) maxDec = decPts[i];
            }
            const long double lhsMax = static_cast<long double>(maxDec) * static_cast<long double>(outTbNum) * static_cast<long double>(tbDen);
            const long double rhsMax = static_cast<long double>(maxAllPts) * static_cast<long double>(tbNum) * static_cast<long double>(outTbDen);
            if (lhsMax != rhsMax) {
                allTailPtsMatched = false;
            } else {
                std::vector<long double> decScaled;
                decScaled.reserve(decPts.size());
                const long double decScale = static_cast<long double>(outTbNum) * static_cast<long double>(tbDen);
                for (int64_t v : decPts) decScaled.push_back(static_cast<long double>(v) * decScale);
                std::sort(decScaled.begin(), decScaled.end());

                std::vector<long double> reqScaled;
                reqScaled.reserve(static_cast<size_t>(pktCount - reqStart));
                const long double reqScale = static_cast<long double>(tbNum) * static_cast<long double>(outTbDen);
                for (uint64_t i = reqStart; i < pktCount; ++i) {
                    const PktMeta& pm = windowPkts[static_cast<size_t>(i - windowBaseIdx)];
                    if (pm.hasPts) reqScaled.push_back(static_cast<long double>(pm.pts) * reqScale);
                }
                std::sort(reqScaled.begin(), reqScaled.end());

                size_t di = 0;
                for (long double rv : reqScaled) {
                    while (di < decScaled.size() && decScaled[di] < rv) ++di;
                    if (di >= decScaled.size() || decScaled[di] != rv) {
                        allTailPtsMatched = false;
                        break;
                    }
                    ++di;
                }
            }
        }
        if (allTailPtsMatched) {
            return true;
        }
        if (attempt + 1 >= candidateKfs.size()) {
            setFail("decoded_frame_count_mismatch");
            return false;
        }
    }
    setFail("decoded_frame_count_mismatch");
    return false;
}

DecodedVideoInfo EncoderPipe::ProbeDecodedVideo(const std::wstring& ffmpeg, const std::wstring& path,
                                               const std::atomic<bool>* cancel) {
    if (ffmpeg.empty()) return {};
    const std::wstring probe = (std::filesystem::path(ffmpeg).parent_path() / L"ffprobe.exe").wstring();
    const DWORD probeThreads = ResolveShortProbeThreads();

    auto runProbe = [&](bool useThreads, std::string& outText, DWORD& outCode) -> bool {
        outText.clear();
        outCode = 1;
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE read = nullptr, write = nullptr;
        if (!CreatePipe(&read, &write, &sa, 4096)) return false;
        SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
        PROCESS_INFORMATION child{};
        std::wstring args = QuoteArgW(probe) + L" -v error -select_streams v:0 ";
        if (useThreads && probeThreads > 1u) {
            args += L"-threads " + std::to_wstring(probeThreads) + L" ";
        }
        args += L"-count_frames "
                L"-show_entries stream=nb_read_frames,color_space,color_transfer,color_primaries,duration "
                L"-of default=nw=1 " + QuoteArgW(path);
        bool ok = SpawnPipeChildExplicitHandles(probe, args, nullptr, write, 0, child) != FALSE;
        CloseHandle(write);
        if (!ok) {
            CloseHandle(read);
            return false;
        }
        CloseHandle(child.hThread);
        const auto deadline = GetTickCount64() + 900000;
        for (;;) {
            const DWORD state = WaitForSingleObject(child.hProcess, 20);
            DWORD available = 0, count = 0;
            char buf[512];
            while (PeekNamedPipe(read, nullptr, 0, nullptr, &available, nullptr) && available &&
                   ReadFile(read, buf, std::min<DWORD>(available, sizeof(buf)), &count, nullptr) && count) {
                if (outText.size() < 4096) outText.append(buf, count);
            }
            if (state == WAIT_OBJECT_0) break;
            if (state != WAIT_TIMEOUT || (cancel && cancel->load()) || GetTickCount64() >= deadline) {
                TerminateProcess(child.hProcess, 1);
                ok = false;
                break;
            }
        }
        GetExitCodeProcess(child.hProcess, &outCode);
        CloseHandle(child.hProcess);
        CloseHandle(read);
        return ok;
    };

    std::string output;
    DWORD code = 1;
    bool ok = runProbe(probeThreads > 1u, output, code);
    if (ok && code != 0 && probeThreads > 1u && !(cancel && cancel->load()) && IsUnsupportedThreadsOptionError(output)) {
        ok = runProbe(false, output, code);
    }
    if (!ok || code != 0) return {};
    DecodedVideoInfo info;
    std::istringstream fields(output);
    for (std::string line; std::getline(fields, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.starts_with("nb_read_frames=")) {
            const char* end = line.data() + line.size();
            auto parsed = std::from_chars(line.data() + 15, end, info.frames);
            if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
        } else if (line.starts_with("color_space=")) info.colorSpace = line.substr(12);
        else if (line.starts_with("color_transfer=")) info.colorTrc = line.substr(15);
        else if (line.starts_with("color_primaries=")) info.colorPrim = line.substr(16);
        else if (line.starts_with("duration=")) info.duration = std::atof(line.c_str() + 9);
        else if (!line.empty()) return {}; // ffprobe decoder diagnostics share the bounded output pipe.
    }
    return info;
}

EncoderPipe::~EncoderPipe() {
    Stop(3000);
    if (m_writeOvEvt) {
        CloseHandle(m_writeOvEvt);
        m_writeOvEvt = nullptr;
    }
}

std::wstring EncoderPipe::ResolveTrustedFfmpegExecutable(const std::wstring& hintPath, const std::wstring& modRoot) {
    // 1. Always resolve host-trusted install paths FIRST (`Practical-Note`: RPC cannot redirect away from a configured trusted binary!)
    wchar_t envBuf[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"UECAP_FFMPEG_PATH", envBuf, MAX_PATH) > 0) {
        std::wstring c = CanonicalizeLocalFfmpegPath(envBuf);
        if (!c.empty()) return c;
    }

    if (!modRoot.empty()) {
        std::wstring c1 = CanonicalizeLocalFfmpegPath(modRoot + L"\\bin\\ffmpeg.exe");
        if (!c1.empty()) return c1;
        std::wstring c2 = CanonicalizeLocalFfmpegPath(modRoot + L"\\..\\..\\bin\\ffmpeg.exe");
        if (!c2.empty()) return c2;
    }

    wchar_t foundPath[MAX_PATH]{};
    if (SearchPathW(nullptr, L"ffmpeg.exe", nullptr, MAX_PATH, foundPath, nullptr) > 0) {
        std::wstring c = CanonicalizeLocalFfmpegPath(foundPath);
        if (!c.empty()) return c;
    }

    wchar_t progFiles[MAX_PATH]{};
    const DWORD pfLen = GetEnvironmentVariableW(L"ProgramFiles", progFiles, MAX_PATH);
    if (pfLen > 0 && pfLen < MAX_PATH) {
        std::wstring c = CanonicalizeLocalFfmpegPath(std::wstring(progFiles) + L"\\ffmpeg\\bin\\ffmpeg.exe");
        if (!c.empty()) return c;
    }

    const wchar_t* commonLocations[] = {
        L"C:\\Program Files\\ffmpeg\\bin\\ffmpeg.exe",
        L"C:\\ffmpeg\\bin\\ffmpeg.exe",
        L"C:\\ProgramData\\chocolatey\\bin\\ffmpeg.exe",
    };
    for (const wchar_t* loc : commonLocations) {
        std::wstring c = CanonicalizeLocalFfmpegPath(loc);
        if (!c.empty()) return c;
    }

    wchar_t localAppData[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) > 0) {
        std::wstring c = CanonicalizeLocalFfmpegPath(std::wstring(localAppData) + L"\\Microsoft\\WinGet\\Links\\ffmpeg.exe");
        if (!c.empty()) return c;
    }
    wchar_t userProfile[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"USERPROFILE", userProfile, MAX_PATH) > 0) {
        std::wstring c = CanonicalizeLocalFfmpegPath(std::wstring(userProfile) + L"\\scoop\\shims\\ffmpeg.exe");
        if (!c.empty()) return c;
    }

    // Only consult `hintPath` if no standard host installation was found, and still enforce canonical local `ffmpeg.exe`
    return CanonicalizeLocalFfmpegPath(hintPath);
}

int EncoderPipe::FindVendorAdapterOrdinal(LUID targetLuid, uint32_t vendorId) {
    if ((targetLuid.HighPart == 0 && targetLuid.LowPart == 0) && vendorId == 0) return 0;
    HMODULE hDxgi = hook::LoadSystem32Module(L"dxgi.dll");
    if (!hDxgi) return -1;
    using PFN_CreateFac1 = HRESULT(WINAPI*)(REFIID, void**);
    auto fnCreate = reinterpret_cast<PFN_CreateFac1>(GetProcAddress(hDxgi, "CreateDXGIFactory1"));
    if (!fnCreate) return -1;

    IDXGIFactory1* fac = nullptr;
    if (FAILED(fnCreate(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac))) || !fac) return -1;

    const bool hasTargetLuid = (targetLuid.HighPart != 0 || targetLuid.LowPart != 0);
    int firstVendorDxgiIdx = -1;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* adp = nullptr;
        if (FAILED(fac->EnumAdapters1(i, &adp)) || !adp) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adp->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
            const bool vendorMatches = (vendorId == 0 || desc.VendorId == vendorId);
            if (vendorMatches && firstVendorDxgiIdx < 0) {
                firstVendorDxgiIdx = static_cast<int>(i);
            }
            if (hasTargetLuid &&
                desc.AdapterLuid.HighPart == targetLuid.HighPart &&
                desc.AdapterLuid.LowPart == targetLuid.LowPart &&
                vendorMatches)
            {
                adp->Release();
                fac->Release();
                return static_cast<int>(i);
            }
        }
        adp->Release();
    }
    fac->Release();
    return firstVendorDxgiIdx;
}

std::vector<EncoderCandidate> EncoderPipe::BuildCascade(const EncoderConfig& cfg) {
    std::vector<EncoderCandidate> list;
    const std::string qpStr  = std::to_string(std::clamp(cfg.qp, 0, 51));
    const int         gop    = std::max(15, static_cast<int>(cfg.fps + 0.5));
    const std::string gopStr = std::to_string(gop);
    const bool is10BitInput  = (cfg.pixFmt == simd::OutputPixFmt::X2BGR10LE || cfg.pixFmt == simd::OutputPixFmt::P010LE);
    const bool isSemiPlanar  = (cfg.pixFmt == simd::OutputPixFmt::NV12 || cfg.pixFmt == simd::OutputPixFmt::P010LE);
    const std::string outMatrix = cfg.isHdr10Pq ? "bt2020" : "bt709";

    const bool isAutoCodec = (cfg.codec == "auto" || cfg.codec.empty());
    std::string resolvedCodec = cfg.codec;
    if (isAutoCodec) {
        // Allow AMD (`av1_amf`), Intel (`av1_qsv`), and NVIDIA (`av1_nvenc`) to probe AV1 first in `auto` mode (`Perf #2`)!
        resolvedCodec = (cfg.preferAv1Auto || cfg.adapterVendorId == 0x1002 || cfg.adapterVendorId == 0x8086) ? "av1" : "hevc";
    }
    if (resolvedCodec != "h264" && resolvedCodec != "av1" && resolvedCodec != "hevc") {
        resolvedCodec = "hevc";
    }

    const int nvGpuOrd = FindVendorAdapterOrdinal(cfg.adapterLuid, 0x10DE);
    const int d11Ord   = FindVendorAdapterOrdinal(cfg.adapterLuid, 0);

    const double pxPerSec = static_cast<double>(std::max<uint32_t>(64u, cfg.width)) *
                            static_cast<double>(std::max<uint32_t>(64u, cfg.height)) *
                            std::clamp(cfg.fps, 1.0, 240.0);
    const int autoMaxKbps = static_cast<int>(std::clamp<long long>(
        std::llround(std::pow(pxPerSec / (1920.0 * 1080.0 * 60.0), 0.72) * 60000.0),
        20000LL, 400000LL));

    auto appendNvencRateControl = [&](std::vector<std::string>& outArgs, const std::string& rcMode) {
        const std::string normRc = (rcMode == "cqp") ? "constqp" : rcMode;
        outArgs.insert(outArgs.end(), { "-rc", normRc });
        if (normRc == "constqp") {
            outArgs.insert(outArgs.end(), { "-qp", qpStr });
        } else if (normRc == "cbr") {
            const int cbrKbps = (cfg.bitrateKbps > 0) ? cfg.bitrateKbps : std::max(10000, autoMaxKbps / 2);
            const std::string br = std::to_string(cbrKbps) + "k";
            const std::string buf = std::to_string(cbrKbps * 2) + "k";
            outArgs.insert(outArgs.end(), { "-b:v", br, "-maxrate", br, "-bufsize", buf });
        } else {
            // `UC-5`: Unified continuous pixel-rate VBR ceiling & 2s VBV buffer across BOTH standard and low-VRAM NVENC candidates!
            const int effMaxKbps = (cfg.maxrateKbps > 0) ? cfg.maxrateKbps : std::max(autoMaxKbps, cfg.bitrateKbps);
            const std::string br = (cfg.bitrateKbps > 0) ? (std::to_string(cfg.bitrateKbps) + "k") : "0";
            outArgs.insert(outArgs.end(), {
                "-cq", qpStr,
                "-b:v", br,
                "-maxrate", std::to_string(effMaxKbps) + "k",
                "-bufsize", std::to_string(effMaxKbps * 2) + "k"
            });
        }
    };

    auto makeNvenc = [&](const std::string& encName, bool lowMem) {
        EncoderCandidate c;
        c.name = encName;
        c.vendorTag = "nvidia";
        c.supports10BitDirect = (encName != "h264_nvenc");
        if (cfg.chroma == "444" && encName != "av1_nvenc" && !isSemiPlanar) {
            c.args.insert(c.args.end(), { "-vf", "scale=out_color_matrix=" + outMatrix + ":out_range=tv,format=yuv444p" });
        }
        c.args.insert(c.args.end(), { "-c:v", encName, "-gpu", std::to_string(nvGpuOrd) });
        if (lowMem || cfg.lowVram || cfg.qualityMode == "turbo_ull") {
            const std::string effRc = cfg.rcOverride.empty() ? "constqp" : cfg.rcOverride;
            c.args.insert(c.args.end(), { "-preset", cfg.presetOverride.empty() ? "p2" : cfg.presetOverride, "-tune", "ll" });
            appendNvencRateControl(c.args, effRc);
            c.args.insert(c.args.end(), { "-bf", "0", "-g", gopStr });
        } else if (cfg.qp == 0 && encName != "av1_nvenc" && cfg.rcOverride.empty()) {
            c.args.insert(c.args.end(), { "-preset", cfg.presetOverride.empty() ? "p5" : cfg.presetOverride, "-tune", "lossless", "-g", gopStr });
        } else {
            const std::string nvPreset = !cfg.presetOverride.empty() ? cfg.presetOverride : ((cfg.qualityMode == "master_uhq" && encName != "h264_nvenc") ? "p6" : "p5");
            const std::string nvTune   = (cfg.qualityMode == "master_uhq" && encName != "h264_nvenc") ? "uhq" : "hq";
            const std::string nvRc     = !cfg.rcOverride.empty() ? cfg.rcOverride : "vbr";
            c.args.insert(c.args.end(), { "-preset", nvPreset, "-tune", nvTune });
            appendNvencRateControl(c.args, nvRc);
            if (!cfg.multipassOverride.empty()) {
                c.args.insert(c.args.end(), { "-multipass", cfg.multipassOverride });
            }
            if (cfg.bframesOverride >= 0) {
                c.args.insert(c.args.end(), { "-bf", std::to_string(std::min(cfg.bframesOverride, 4)) });
            }
            c.args.insert(c.args.end(), { "-spatial-aq", (cfg.spatialAq == 0) ? "0" : "1" });
            if (cfg.temporalAq == 0 || cfg.temporalAq == 1) {
                c.args.insert(c.args.end(), { "-temporal-aq", std::to_string(cfg.temporalAq) });
            }
            c.args.insert(c.args.end(), { "-g", gopStr });
        }
        return c;
    };

    auto makeAmf = [&](const std::string& encName, bool universalCompat) {
        EncoderCandidate c;
        c.name = encName;
        c.vendorTag = "amd";
        c.supports10BitDirect = (encName != "h264_amf");
        if (universalCompat || cfg.lowVram || cfg.qualityMode == "turbo_ull") {
            c.args = { "-c:v", encName, "-usage", "transcoding", "-quality", "quality", "-rc", "cqp", "-qp_i", qpStr, "-qp_p", qpStr, "-preanalysis", "0", "-g", gopStr };
        } else {
            c.args = { "-c:v", encName, "-usage", "high_quality", "-quality", "high_quality", "-rc", "qvbr", "-qvbr_quality_level", qpStr, "-vbaq", "1", "-g", gopStr };
        }
        if (is10BitInput && c.supports10BitDirect) {
            c.args.push_back("-bitdepth");
            c.args.push_back("10");
        }
        return c;
    };

    auto makeQsv = [&](const std::string& encName) {
        EncoderCandidate c;
        c.name = encName;
        c.vendorTag = "intel";
        c.supports10BitDirect = (encName != "h264_qsv");
        if (!isSemiPlanar) {
            std::string vf = "scale=out_color_matrix=" + outMatrix + ":out_range=tv,format=" +
                             ((is10BitInput && c.supports10BitDirect) ? "p010le" : "nv12");
            c.args.insert(c.args.end(), { "-vf", vf });
        }
        const char* preset = (cfg.lowVram || cfg.qualityMode == "turbo_ull") ? "faster" : (cfg.qualityMode == "master_uhq" ? "veryslow" : "medium");
        c.args.insert(c.args.end(), { "-c:v", encName, "-preset", preset, "-global_quality", qpStr, "-g", gopStr });
        if (cfg.realtimeTimeline) c.args.insert(c.args.end(), {"-bf", "0"});
        return c;
    };

    auto addQsv = [&](const std::string& name) {
        auto candidate = makeQsv(name);
        list.push_back(candidate);
        candidate.qsvChildDevice = true;
        list.push_back(candidate);
    };

    auto makeMf = [&](const std::string& encName) {
        EncoderCandidate c;
        c.name = encName;
        c.vendorTag = "mf";
        c.supports10BitDirect = false;
        if (cfg.pixFmt != simd::OutputPixFmt::NV12) {
            c.args.insert(c.args.end(), { "-vf", "scale=out_color_matrix=" + outMatrix + ":out_range=tv,format=nv12" });
        }
        c.args.insert(c.args.end(), { "-c:v", encName, "-hw_encoding", "true", "-rate_control", "quality", "-quality", "85", "-g", gopStr });
        return c;
    };

    const bool over4kEdge = (cfg.width > 4096u || cfg.height > 4096u);
    auto makeCpu = [&]() {
        EncoderCandidate c;
        const bool useLibx265 = (cfg.encoder == "libx265") || (over4kEdge && resolvedCodec != "h264" && cfg.encoder != "libx264");
        c.name = useLibx265 ? "libx265" : "libx264";
        c.vendorTag = "cpu";
        c.supports10BitDirect = true;
        std::string vf = isSemiPlanar
            ? (is10BitInput ? "format=yuv420p10le" : "format=yuv420p")
            : ("scale=out_color_matrix=" + outMatrix + ":out_range=tv,format=" + (is10BitInput ? "yuv420p10le" : "yuv420p"));
        c.args = { "-vf", vf, "-c:v", c.name, "-preset", useLibx265 ? "ultrafast" : "superfast", "-crf", qpStr, "-g", gopStr };
        return c;
    };
    (void)d11Ord;

    const std::string nvName  = (resolvedCodec == "h264") ? "h264_nvenc" : (resolvedCodec == "av1" ? "av1_nvenc" : "hevc_nvenc");
    const std::string amfName = (resolvedCodec == "h264") ? "h264_amf"   : (resolvedCodec == "av1" ? "av1_amf"   : "hevc_amf");
    const std::string qsvName = (resolvedCodec == "h264") ? "h264_qsv"   : (resolvedCodec == "av1" ? "av1_qsv"   : "hevc_qsv");
    const std::string mfName  = (resolvedCodec == "h264") ? "h264_mf"    : (resolvedCodec == "av1" ? "av1_mf"    : "hevc_mf");

    if (cfg.encoder == "nvenc" || cfg.encoder == "zerocopy" || cfg.encoder == "h264_nvenc" || cfg.encoder == "hevc_nvenc" || cfg.encoder == "av1_nvenc") {
        std::string exact = (cfg.encoder == "nvenc" || cfg.encoder == "zerocopy") ? nvName : cfg.encoder;
        if (over4kEdge && exact == "h264_nvenc") {
            return list; // Fail explicitly instead of silently falling back to libx264 on explicit >4096 H.264 NVENC request.
        }
        list.push_back(makeNvenc(exact, false));
        if (!cfg.lowVram) list.push_back(makeNvenc(exact, true));
        if (exact == "av1_nvenc") list.push_back(makeNvenc("hevc_nvenc", true));
        if (!over4kEdge || resolvedCodec != "h264") list.push_back(makeCpu());
        return list;
    }
    if (cfg.encoder == "amf" || cfg.encoder == "h264_amf" || cfg.encoder == "hevc_amf" || cfg.encoder == "av1_amf") {
        std::string exact = (cfg.encoder == "amf") ? amfName : cfg.encoder;
        if (!cfg.lowVram) list.push_back(makeAmf(exact, false));
        list.push_back(makeAmf(exact, true));
        if (exact == "av1_amf") list.push_back(makeAmf("hevc_amf", true));
        list.push_back(makeCpu());
        return list;
    }
    if (cfg.encoder == "qsv" || cfg.encoder == "h264_qsv" || cfg.encoder == "hevc_qsv" || cfg.encoder == "av1_qsv") {
        std::string exact = (cfg.encoder == "qsv") ? qsvName : cfg.encoder;
        addQsv(exact);
        if (exact == "av1_qsv") addQsv("hevc_qsv");
        list.push_back(makeCpu());
        return list;
    }
    if (cfg.encoder == "mf" || cfg.encoder == "h264_mf" || cfg.encoder == "hevc_mf" || cfg.encoder == "av1_mf") {
        std::string exact = (cfg.encoder == "mf") ? mfName : cfg.encoder;
        list.push_back(makeMf(exact));
        if (exact == "av1_mf") list.push_back(makeMf("hevc_mf"));
        // F-P2-12: On 10-bit input, do NOT silently skip explicit MF straight into 10-bit CPU!
        // Let the 10-bit attempt fail cleanly so CaptureManager repacks to 8-bit NV12 and actually tries hardware MF first.
        if (!is10BitInput) {
            list.push_back(makeCpu());
        }
        return list;
    }
    if (cfg.encoder == "software" || cfg.encoder == "cpu" || cfg.encoder == "libx264" || cfg.encoder == "libx265") {
        list.push_back(makeCpu());
        return list;
    }
    if (!cfg.encoder.empty() && cfg.encoder != "auto") {
        return list; // Reject unknown explicit encoder names instead of silently falling into auto cascade.
    }

    auto pushNvidiaAll = [&]() {
        if (over4kEdge && nvName == "h264_nvenc") return;
        list.push_back(makeNvenc(nvName, false));
        if (!cfg.lowVram) list.push_back(makeNvenc(nvName, true));
        if (resolvedCodec == "av1") {
            list.push_back(makeNvenc("hevc_nvenc", false));
            list.push_back(makeNvenc("hevc_nvenc", true));
        }
    };
    auto pushAmdAll = [&]() {
        if (!cfg.lowVram) list.push_back(makeAmf(amfName, false));
        list.push_back(makeAmf(amfName, true));
        if (resolvedCodec == "av1") {
            if (!cfg.lowVram) list.push_back(makeAmf("hevc_amf", false));
            list.push_back(makeAmf("hevc_amf", true));
        }
    };
    auto pushIntelAll = [&]() {
        addQsv(qsvName);
        if (resolvedCodec == "av1") addQsv("hevc_qsv");
    };

    if (cfg.adapterVendorId == 0x1002) {
        pushAmdAll();
        pushNvidiaAll();
        pushIntelAll();
    } else if (cfg.adapterVendorId == 0x8086) {
        pushIntelAll();
        pushNvidiaAll();
        pushAmdAll();
    } else {
        pushNvidiaAll();
        pushAmdAll();
        pushIntelAll();
    }

    if (!(over4kEdge && resolvedCodec == "h264" && cfg.adapterVendorId == 0x10DE)) {
        list.push_back(makeMf(mfName));
    }
    if (resolvedCodec == "av1") list.push_back(makeMf("hevc_mf"));
    if (!(over4kEdge && resolvedCodec == "h264" && cfg.adapterVendorId == 0x10DE)) {
        list.push_back(makeCpu());
    }
    return list;
}

bool EncoderPipe::IsKnownEncoderName(const std::string& encoderName) {
    if (encoderName.empty() || encoderName == "auto" || encoderName == "zerocopy") return true;
    static const char* kKnown[] = {
        "nvenc", "h264_nvenc", "hevc_nvenc", "av1_nvenc",
        "amf", "h264_amf", "hevc_amf", "av1_amf",
        "qsv", "h264_qsv", "hevc_qsv", "av1_qsv",
        "mf", "h264_mf", "hevc_mf", "av1_mf",
        "software", "cpu", "libx264", "libx265",
    };
    for (const char* k : kKnown) {
        if (encoderName == k) return true;
    }
    return false;
}

bool EncoderPipe::MicroProbeCandidate(
    const std::wstring&     ffmpegExe,
    const EncoderCandidate& cand,
    simd::OutputPixFmt      pixFmt,
    uint32_t                width,
    uint32_t                height,
    LUID                    adapterLuid,
    std::string&            outProbeErr, const std::atomic<bool>* cancelled, ULONGLONG handshakeDeadline)
{
    struct ProbeCacheEntry {
        std::string key;
        bool        ok = false;
        ULONGLONG   expireAtMs = 0; // UINT64_MAX = permanent
    };
    static SRWLOCK s_cacheLock = SRWLOCK_INIT;
    static std::vector<ProbeCacheEntry> s_probeCache;

    // Probe at actual target dimensions (clamped to >=256x256 if smaller) or exact `(width, height)` key (`Perf #2`)!
    const uint32_t pw = width & ~1u;
    const uint32_t ph = height & ~1u;
    const uint32_t reqVendor = (cand.vendorTag == "intel") ? 0x8086u : ((cand.vendorTag == "amd") ? 0x1002u : ((cand.vendorTag == "nvidia") ? 0x10DEu : 0u));
    const int d11Ord = FindVendorAdapterOrdinal(adapterLuid, reqVendor);
    if ((cand.vendorTag == "intel" || cand.vendorTag == "amd") && d11Ord < 0) {
        outProbeErr = "No matching hardware DXGI adapter available for " + cand.vendorTag;
        return false;
    }

    std::string cacheKey = WideToUtf8Short(ffmpegExe) + "|ord=" + std::to_string(d11Ord) + "|" +
                           std::to_string(adapterLuid.HighPart) + ":" + std::to_string(adapterLuid.LowPart) + "|" +
                           std::to_string(pw) + "x" + std::to_string(ph) + "|" +
                           cand.name + "|" + simd::PixFmtToFfmpegName(pixFmt);
    if (cand.qsvChildDevice) cacheKey += "|qsv_child";
    for (const auto& a : cand.args) cacheKey += "|" + a;

    const ULONGLONG nowLookup = GetTickCount64();
    AcquireSRWLockShared(&s_cacheLock);
    for (const auto& entry : s_probeCache) {
        if (entry.key == cacheKey) {
            if (entry.expireAtMs == UINT64_MAX || nowLookup < entry.expireAtMs) {
                const bool cachedOk = entry.ok;
                ReleaseSRWLockShared(&s_cacheLock);
                return cachedOk;
            }
            break;
        }
    }
    ReleaseSRWLockShared(&s_cacheLock);
    std::wstring cmd = QuoteArgW(ffmpegExe) + L" -hide_banner -loglevel error" +
        HardwareDeviceArgs(cand, d11Ord) + L" -f lavfi -i color=size=" +
        std::to_wstring(pw) + L"x" + std::to_wstring(ph) + L":rate=60,format=" +
        Utf8ToWide(simd::PixFmtToFfmpegName(pixFmt)) + L" ";
    for (const std::string& a : cand.args) {
        cmd += QuoteArgW(Utf8ToWide(a)) + L" ";
    }
    cmd += L"-frames:v 1 -f null -";

    SECURITY_ATTRIBUTES sa{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    HANDLE inRd = nullptr, inWr = nullptr;
    HANDLE errRd = nullptr, errWr = nullptr;
    if (!CreatePipe(&inRd, &inWr, &sa, 2 * 1024 * 1024)) return false;
    if (!CreatePipe(&errRd, &errWr, &sa, 16 * 1024)) {
        CloseHandle(inRd); CloseHandle(inWr);
        return false;
    }
    SetHandleInformation(inWr, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errRd, HANDLE_FLAG_INHERIT, 0);

    PROCESS_INFORMATION pi{};
    BOOL ok = SpawnPipeChildExplicitHandles(ffmpegExe, cmd, inRd, errWr, 0, pi);
    CloseHandle(inRd);
    CloseHandle(errWr);

    if (!ok) {
        CloseHandle(inWr);
        CloseHandle(errRd);
        outProbeErr = "CreateProcessW failed";
        return false;
    }

    CloseHandle(inWr);
    const auto deadline = std::min(GetTickCount64() + 5000, handshakeDeadline ? handshakeDeadline : UINT64_MAX);
    DWORD waitRes = WAIT_TIMEOUT;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const DWORD stepMs = (now < deadline) ? static_cast<DWORD>(std::min<ULONGLONG>(25u, deadline - now)) : 0u;
        waitRes = WaitForSingleObject(pi.hProcess, stepMs);
        if (waitRes != WAIT_TIMEOUT || GetTickCount64() >= deadline || (cancelled && cancelled->load())) break;
    }
    if (waitRes != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 1);
        DWORD termWait = 1000u;
        if (handshakeDeadline) {
            const ULONGLONG now = GetTickCount64();
            termWait = (now < handshakeDeadline)
                ? static_cast<DWORD>(std::min<ULONGLONG>(1000u, handshakeDeadline - now))
                : 0u;
        }
        WaitForSingleObject(pi.hProcess, termWait);
    }
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);

    outProbeErr.clear();
    char errBuf[4096];
    constexpr size_t kMaxProbeErrBytes = 8192u;
    while (outProbeErr.size() < kMaxProbeErrBytes) {
        DWORD avail = 0;
        if (!PeekNamedPipe(errRd, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) break;
        const DWORD toRead = static_cast<DWORD>(std::min<size_t>(
            std::min<size_t>(avail, sizeof(errBuf)),
            kMaxProbeErrBytes - outProbeErr.size()));
        DWORD got = 0;
        if (!ReadFile(errRd, errBuf, toRead, &got, nullptr) || got == 0) break;
        outProbeErr.append(errBuf, got);
    }

    CloseHandle(errRd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    const bool probeOk = (waitRes == WAIT_OBJECT_0 && exitCode == 0);
    auto toLowerAscii = [](const std::string& raw) -> std::string {
        std::string lo = raw;
        for (char& c : lo) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        }
        return lo;
    };
    auto isTransientProbeErr = [&](const std::string& lo) -> bool {
        if (lo.empty()) return true;
        static const char* kTransient[] = {
            "out of memory", "out_of_memory", "e_outofmemory", "enomem",
            "cannot allocate", "memory allocation", "out of video memory",
            "commit", "too many", "concurrent", "maximum number of",
            "busy", "temporarily", "try again", "device lost", "device removed",
            "insufficient", "incompatible_client_key"
        };
        for (const char* pat : kTransient) {
            if (lo.find(pat) != std::string::npos) return true;
        }
        return false;
    };
    auto isPermanentUnsupportedErr = [&](const std::string& lo) -> bool {
        static const char* kPermanent[] = {
            "unknown encoder", "not found", "no capable devices",
            "no nvenc capable devices", "does not support", "not supported",
            "unsupported", "invalid pix_fmt", "incompatible pixel format",
            "cannot load nvcuda", "nvenc_old", "function not implemented",
            "option not found", "unrecognized option"
        };
        for (const char* pat : kPermanent) {
            if (lo.find(pat) != std::string::npos) return true;
        }
        return false;
    };

    const bool cancelledNow = (cancelled && cancelled->load());
    ULONGLONG cacheExpireAt = 0;
    if (waitRes == WAIT_OBJECT_0 && !cancelledNow) {
        if (probeOk) {
            cacheExpireAt = UINT64_MAX;
        } else {
            const std::string errLower = toLowerAscii(outProbeErr);
            if (!isTransientProbeErr(errLower)) {
                cacheExpireAt = isPermanentUnsupportedErr(errLower)
                    ? UINT64_MAX
                    : (GetTickCount64() + 15000u); // Short 15s TTL for unclassified negative probes
            }
        }
    }
    if (cacheExpireAt != 0) {
        AcquireSRWLockExclusive(&s_cacheLock);
        bool found = false;
        for (auto& entry : s_probeCache) {
            if (entry.key == cacheKey) {
                entry.ok = probeOk;
                entry.expireAtMs = cacheExpireAt;
                found = true;
                break;
            }
        }
        if (!found) s_probeCache.push_back(ProbeCacheEntry{ cacheKey, probeOk, cacheExpireAt });
        ReleaseSRWLockExclusive(&s_cacheLock);
    }
    return probeOk;
}

std::vector<std::string> EncoderPipe::ProbeAvailableEncoders(
    const std::wstring& ffmpegExe,
    uint32_t            preferredVendorId,
    LUID                adapterLuid)
{
    std::vector<std::string> working;
    if (ffmpegExe.empty()) return working;

    EncoderConfig cfg;
    cfg.adapterVendorId = preferredVendorId;
    cfg.adapterLuid     = adapterLuid;
    cfg.codec           = "auto";
    cfg.preferAv1Auto   = true;
    cfg.pixFmt          = simd::OutputPixFmt::NV12;
    auto cands = BuildCascade(cfg);
    std::vector<std::string> seen;
    for (const auto& c : cands) {
        if (std::find(seen.begin(), seen.end(), c.name) != seen.end()) continue;
        seen.push_back(c.name);
        std::string err;
        if (MicroProbeCandidate(ffmpegExe, c, simd::OutputPixFmt::NV12, 1920, 1080, adapterLuid, err)) {
            working.push_back(c.name);
        }
    }
    return working;
}

DWORD WINAPI EncoderPipe::StderrReaderProc(LPVOID param) {
    auto* self = static_cast<EncoderPipe*>(param);
    char buf[1024];
    DWORD n = 0;
    while (self->m_stderrRead && ReadFile(self->m_stderrRead, buf, sizeof(buf), &n, nullptr) && n > 0) {
        AcquireSRWLockExclusive(&self->m_stderrLock);
        self->m_stderrBuf.append(buf, n);
        if (self->m_stderrBuf.size() > 8192) {
            self->m_stderrBuf.erase(0, self->m_stderrBuf.size() - 4096);
        }
        ReleaseSRWLockExclusive(&self->m_stderrLock);
    }
    return 0;
}

bool EncoderPipe::WritePipeAll(const void* data, size_t len, std::string& outError, ULONGLONG deadline) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    if (!m_writeOvEvt) {
        m_writeOvEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!m_writeOvEvt) { outError = "Encoder pipe event allocation failed"; return false; }
    }
    size_t offset = 0;
    while (offset < len && !m_cancelled.load()) {
        if (GetTickCount64() >= deadline) { TerminateCurrentChild(); break; }
        DWORD written = 0;
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - offset, 4u << 20));
        ResetEvent(m_writeOvEvt);
        OVERLAPPED io{};
        io.hEvent = m_writeOvEvt;
        bool ok = WriteFile(m_stdinWrite, bytes + offset, chunk, &written, &io) != FALSE;
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            const auto now = GetTickCount64();
            if (now >= deadline || WaitForSingleObject(io.hEvent, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0) {
                CancelIoEx(m_stdinWrite, &io);
                TerminateCurrentChild();
                GetOverlappedResult(m_stdinWrite, &io, &written, TRUE);
                break;
            }
            ok = GetOverlappedResult(m_stdinWrite, &io, &written, TRUE) != FALSE;
        }
        if (!ok || written == 0) break;
        offset += written;
    }
    if (offset == len && !m_cancelled.load()) return true;
    outError = "Encoder stdin write failed or timed out: " + GetLastStderrTail();
    m_running.store(false);
    return false;
}

bool EncoderPipe::TrySpawnCandidate(
    const std::wstring&     ffExe,
    const EncoderConfig&    cfg,
    const EncoderCandidate& cand,
    ULONGLONG               handshakeDeadline,
    std::string&            outError)
{
    if (m_stderrThread) {
        if (WaitForSingleObject(m_stderrThread, 0) == WAIT_OBJECT_0) {
            CloseHandle(m_stderrThread);
            m_stderrThread = nullptr;
            if (m_stderrRead) { CloseHandle(m_stderrRead); m_stderrRead = nullptr; }
        } else {
            outError = "previous_encoder_stderr_thread_still_running";
            return false;
        }
    }
    if (m_cancelled.load()) {
        outError = "Session cancelled";
        return false;
    }
    if (handshakeDeadline && GetTickCount64() >= handshakeDeadline) {
        outError = "Frame 0 handshake deadline expired";
        return false;
    }

    uint32_t fpsNum = cfg.fpsNum;
    uint32_t fpsDen = cfg.fpsDen;
    if (fpsNum == 0u || fpsDen == 0u) {
        NormalizeFpsToRational(cfg.fps > 0.1 ? cfg.fps : 60.0, fpsNum, fpsDen);
    }
    char fpsBuf[64]{};
    if (fpsDen == 1u) {
        std::snprintf(fpsBuf, sizeof(fpsBuf), "%u", fpsNum);
    } else {
        std::snprintf(fpsBuf, sizeof(fpsBuf), "%u/%u", fpsNum, fpsDen);
    }

    const uint32_t evenW = cfg.width & ~1u;
    const uint32_t evenH = cfg.height & ~1u;
    const bool isSemiPlanar = (cfg.pixFmt == simd::OutputPixFmt::NV12 || cfg.pixFmt == simd::OutputPixFmt::P010LE);

    m_timestampedInput = cfg.realtimeTimeline;
    m_inputFormat = cfg.pixFmt;
    m_framePixels = static_cast<size_t>(evenW) * evenH;
    const uint32_t reqVendor = (cand.vendorTag == "intel") ? 0x8086u : ((cand.vendorTag == "amd") ? 0x1002u : ((cand.vendorTag == "nvidia") ? 0x10DEu : 0u));
    const std::wstring hwInit = HardwareDeviceArgs(cand, FindVendorAdapterOrdinal(cfg.adapterLuid, reqVendor));

    const std::wstring semiPlanarColorIn = cfg.isHdr10Pq
        ? L" -color_range tv -colorspace bt2020nc -color_primaries bt2020 -color_trc smpte2084"
        : L" -color_range tv -colorspace bt709 -color_primaries bt709 -color_trc bt709";

    std::wstring cmd = QuoteArgW(ffExe) + L" -y -hide_banner -loglevel warning" + hwInit;
    if (m_timestampedInput) {
        cmd += L" -probesize 32 -analyzeduration 0 -fpsprobesize 0 -f matroska -c:v rawvideo" +
               (isSemiPlanar ? semiPlanarColorIn : L"") +
               L" -i - -copytb 1 -fps_mode vfr -enc_time_base demux -video_track_timescale 1000000 ";
    } else {
        cmd += L" -f rawvideo" +
               (isSemiPlanar ? semiPlanarColorIn : L"") +
               L" -pix_fmt " + Utf8ToWide(simd::PixFmtToFfmpegName(cfg.pixFmt)) +
               L" -s " + std::to_wstring(evenW) + L"x" + std::to_wstring(evenH) +
               L" -r " + Utf8ToWide(fpsBuf) +
               L" -i - ";
    }

    for (const std::string& a : cand.args) {
        cmd += QuoteArgW(Utf8ToWide(a)) + L" ";
    }

    if (cfg.isHdr10Pq) {
        cmd += L"-color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc -color_range tv ";
    } else {
        cmd += L"-color_primaries bt709 -color_trc bt709 -colorspace bt709 -color_range tv ";
    }

    m_outputPath = cfg.outputPath;
    const bool isMp4 = (cfg.outputPath.size() >= 4 &&
                        _wcsicmp(cfg.outputPath.c_str() + cfg.outputPath.size() - 4, L".mp4") == 0);
    if (isMp4 && cfg.crashSafeMp4 && !cfg.faststartMp4) {
        cmd += L"-avoid_negative_ts disabled -movie_timescale 1000000 -movflags +frag_keyframe+delay_moov+default_base_moof ";
    } else if (isMp4 && cfg.faststartMp4) {
        cmd += L"-movflags +faststart ";
    }
    cmd += QuoteArgW(cfg.outputPath);

    SECURITY_ATTRIBUTES sa{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    HANDLE inRd = nullptr, inWr = nullptr;
    HANDLE errRd = nullptr, errWr = nullptr;
    if (!CreateEncoderInput(inRd, inWr, sa)) {
        outError = "CreatePipe(stdin) failed";
        return false;
    }
    if (!CreatePipe(&errRd, &errWr, &sa, 64 * 1024)) {
        CloseHandle(inRd); CloseHandle(inWr);
        outError = "CreatePipe(stderr) failed";
        return false;
    }
    SetHandleInformation(inWr, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errRd, HANDLE_FLAG_INHERIT, 0);

    if (m_cancelled.load() || (handshakeDeadline && GetTickCount64() >= handshakeDeadline)) {
        CloseHandle(inRd); CloseHandle(inWr);
        CloseHandle(errRd); CloseHandle(errWr);
        outError = m_cancelled.load() ? "Session cancelled" : "Frame 0 handshake deadline expired";
        return false;
    }
    PROCESS_INFORMATION pi{};
    BOOL ok = SpawnPipeChildExplicitHandles(ffExe, cmd, inRd, errWr, ABOVE_NORMAL_PRIORITY_CLASS, pi);
    CloseHandle(inRd);
    CloseHandle(errWr);

    if (!ok) {
        CloseHandle(inWr);
        CloseHandle(errRd);
        outError = "CreateProcessW failed";
        return false;
    }

    CloseHandle(pi.hThread);
    AcquireSRWLockExclusive(&m_procLock);
    if (m_cancelled.load()) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        CloseHandle(inWr);
        CloseHandle(errRd);
        ReleaseSRWLockExclusive(&m_procLock);
        outError = "Session cancelled";
        return false;
    }
    m_stdinWrite = inWr;
    m_stderrRead = errRd;
    m_procHandle = pi.hProcess;
    ReleaseSRWLockExclusive(&m_procLock);

    AcquireSRWLockExclusive(&m_stderrLock);
    m_activeEncoder = cand.name;
    m_stderrBuf.clear();
    ReleaseSRWLockExclusive(&m_stderrLock);
    m_framesWritten.store(0, std::memory_order_relaxed);
    m_bytesWritten.store(0, std::memory_order_relaxed);
    m_lastExitCode.store(0, std::memory_order_release);
    m_running.store(true, std::memory_order_release);
    m_stderrThread = CreateThread(nullptr, 0, StderrReaderProc, this, 0, nullptr);

    if (m_timestampedInput) {
        const auto header = MatroskaHeader(cfg);
        m_clusterPrefix.reserve(64);
        if (!WritePipeAll(header.data(), header.size(), outError, std::min(handshakeDeadline, GetTickCount64() + 5000))) {
            const ULONGLONG now = GetTickCount64();
            const uint32_t rem = (now < handshakeDeadline)
                ? static_cast<uint32_t>(std::min<ULONGLONG>(500u, handshakeDeadline - now))
                : 0u;
            Stop(rem, handshakeDeadline);
            return false;
        }
    }
    return true;
}

bool EncoderPipe::StartAndWriteFirstFrame(
    const EncoderConfig& cfg,
    const std::wstring&  modRoot,
    const uint8_t*       firstFrameBytes,
    size_t               firstFrameSize,
    int64_t              firstPtsUs,
    std::string&         outSelectedEncoder,
    std::string&         outError,
    uint32_t             handshakeBudgetMs)
{
    const uint32_t totalBudgetMs = (handshakeBudgetMs > 0 ? handshakeBudgetMs : 12000u);
    const ULONGLONG handshakeDeadline = GetTickCount64() + totalBudgetMs;
    auto remainingMs = [&](uint32_t capMs) -> uint32_t {
        const ULONGLONG now = GetTickCount64();
        if (now >= handshakeDeadline) return 0u;
        const ULONGLONG rem = handshakeDeadline - now;
        return static_cast<uint32_t>(rem < capMs ? rem : capMs);
    };
    Stop(remainingMs(2000u), handshakeDeadline);
    if (m_stderrThread) {
        if (WaitForSingleObject(m_stderrThread, 0) == WAIT_OBJECT_0) {
            CloseHandle(m_stderrThread);
            m_stderrThread = nullptr;
            if (m_stderrRead) { CloseHandle(m_stderrRead); m_stderrRead = nullptr; }
        } else {
            outError = "previous_encoder_stderr_thread_still_running";
            return false;
        }
    }
    if (m_cancelled.load()) { outError = "Session cancelled"; return false; }
    if (GetTickCount64() >= handshakeDeadline) { outError = "Frame 0 handshake deadline expired"; return false; }
    if (cfg.width < 16 || cfg.height < 16 || cfg.width > 8192 || cfg.height > 8192) {
        outError = "Output dimensions out of supported [16..8192] bounds";
        return false;
    }

    std::wstring ffExe = ResolveTrustedFfmpegExecutable(cfg.ffmpegPath, modRoot);
    if (ffExe.empty()) {
        outError = "Trusted ffmpeg.exe not found.";
        return false;
    }
    EnsureParentDirs(cfg.outputPath);

    auto cascade = BuildCascade(cfg);
    if (cascade.empty()) {
        outError = (cfg.codec == "h264" && (cfg.width > 4096u || cfg.height > 4096u))
            ? "nvenc_codec_resolution_exceeded: explicit h264 exceeds NVENC 4096x4096 limit"
            : "No compatible encoder candidate available";
        return false;
    }
    std::string lastErr;
    const bool is10BitDirectFmt = (cfg.pixFmt == simd::OutputPixFmt::X2BGR10LE || cfg.pixFmt == simd::OutputPixFmt::P010LE);

    for (const auto& cand : cascade) {
        if (GetTickCount64() >= handshakeDeadline) { lastErr = "Frame 0 handshake deadline expired"; break; }
        if (m_cancelled.load()) { lastErr = "session cancelled"; break; }
        if (is10BitDirectFmt && !cand.supports10BitDirect) continue;
        if (!MicroProbeCandidate(ffExe, cand, cfg.pixFmt, cfg.width, cfg.height, cfg.adapterLuid, lastErr, &m_cancelled, handshakeDeadline)) {
            continue;
        }
        if (m_cancelled.load()) { lastErr = "session cancelled"; break; }
        if (GetTickCount64() >= handshakeDeadline) { lastErr = "Frame 0 handshake deadline expired"; break; }
        WIN32_FILE_ATTRIBUTE_DATA before{};
        const bool existed = GetFileAttributesExW(cfg.outputPath.c_str(), GetFileExInfoStandard, &before) != FALSE;
        if (!TrySpawnCandidate(ffExe, cfg, cand, handshakeDeadline, lastErr)) {
            continue;
        }

        // Real target-size/format/adapter Frame-0 handshake (`Perf #2`):
        // Feed Frame 0 and confirm FFmpeg hardware encoder opened cleanly without exiting!
        if (firstFrameBytes && firstFrameSize > 0) {
            if (!WriteFrame(firstFrameBytes, firstFrameSize, firstPtsUs, lastErr, handshakeDeadline)) {
                Stop(remainingMs(500u), handshakeDeadline);
                continue;
            }
            // Buffered encoders can require more inputs before producing a packet. In that case
            // require the exact-size probe plus a healthy running child and a clean diagnostic stream.
            const auto deadline = std::min(handshakeDeadline, GetTickCount64() + 200);
            bool healthy = true;
            for (;;) {
                const ULONGLONG now = GetTickCount64();
                const DWORD stepMs = (now < deadline) ? static_cast<DWORD>(std::min<ULONGLONG>(10u, deadline - now)) : 0u;
                if (m_cancelled.load() || WaitForSingleObject(m_procHandle, stepMs) != WAIT_TIMEOUT) { healthy = false; break; }
                WIN32_FILE_ATTRIBUTE_DATA attr{};
                if (GetFileAttributesExW(cfg.outputPath.c_str(), GetFileExInfoStandard, &attr) &&
                    (attr.nFileSizeHigh || attr.nFileSizeLow) &&
                    (!existed || attr.nFileSizeLow != before.nFileSizeLow || attr.nFileSizeHigh != before.nFileSizeHigh ||
                     CompareFileTime(&attr.ftLastWriteTime, &before.ftLastWriteTime) != 0)) break;
                if (GetTickCount64() >= deadline) break;
            }
            const auto diag = GetLastStderrTail();
            if (!healthy || m_cancelled.load() || GetTickCount64() >= handshakeDeadline ||
                diag.find("Error") != std::string::npos || diag.find("failed") != std::string::npos)
            {
                lastErr = (GetTickCount64() >= handshakeDeadline && healthy)
                    ? "Frame 0 handshake deadline expired"
                    : ("Encoder exited on Frame 0 (" + cand.name + "): " + GetLastStderrTail());
                Stop(remainingMs(500u), handshakeDeadline);
                if (m_stderrThread) break;
                continue;
            }
        }
        if (m_cancelled.load() || GetTickCount64() >= handshakeDeadline) {
            lastErr = m_cancelled.load() ? "session cancelled" : "Frame 0 handshake deadline expired";
            Stop(remainingMs(500u), handshakeDeadline);
            break;
        }

        outSelectedEncoder = cand.name;
        return true;
    }

    outError = "All encoder candidates failed. Last error: " + lastErr;
    return false;
}

bool EncoderPipe::Start(const EncoderConfig& cfg, const std::wstring& modRoot, std::string& outSelectedEncoder, std::string& outError) {
    return StartAndWriteFirstFrame(cfg, modRoot, nullptr, 0, 0, outSelectedEncoder, outError);
}

bool EncoderPipe::WriteFrame(const uint8_t* bytes, size_t byteCount, int64_t ptsUs, std::string& outError, ULONGLONG deadline) {
    if (!m_running.load(std::memory_order_acquire) || !m_stdinWrite) {
        outError = "Encoder pipe is not running";
        return false;
    }

    deadline = std::min(deadline ? deadline : UINT64_MAX, GetTickCount64() + 5000);
    if (m_timestampedInput) {
        if (m_inputFormat == simd::OutputPixFmt::P010LE) {
            if (byteCount != m_framePixels * 3) { outError = "Invalid P010 plane size"; return false; }
            const auto* src = reinterpret_cast<const uint16_t*>(bytes);
            try {
                m_planarInput.resize(byteCount / 2);
            } catch (const std::bad_alloc&) {
                outError = "Planar encoder scratch buffer allocation failed (out of system memory)";
                return false;
            }
            auto* y = m_planarInput.data();
            auto* u = y + m_framePixels;
            auto* v = u + m_framePixels / 4;
            for (size_t i = 0; i < m_framePixels; ++i) y[i] = src[i] >> 6;
            for (size_t i = 0; i < m_framePixels / 4; ++i) {
                u[i] = src[m_framePixels + 2*i] >> 6;
                v[i] = src[m_framePixels + 2*i+1] >> 6;
            }
            bytes = reinterpret_cast<const uint8_t*>(y);
        } else if (m_inputFormat == simd::OutputPixFmt::X2BGR10LE) {
            if (byteCount != m_framePixels * 4) { outError = "Invalid RGB10 plane size"; return false; }
            const auto* src = reinterpret_cast<const uint32_t*>(bytes);
            try {
                m_planarInput.resize(m_framePixels * 3);
            } catch (const std::bad_alloc&) {
                outError = "Planar encoder scratch buffer allocation failed (out of system memory)";
                return false;
            }
            for (size_t i = 0; i < m_framePixels; ++i) {
                m_planarInput[i] = (src[i] >> 10) & 1023;
                m_planarInput[m_framePixels+i] = (src[i] >> 20) & 1023;
                m_planarInput[2*m_framePixels+i] = src[i] & 1023;
            }
            bytes = reinterpret_cast<const uint8_t*>(m_planarInput.data());
            byteCount = m_planarInput.size() * 2;
        }
        m_clusterPrefix.clear();
        AppendBigEndian(m_clusterPrefix, 0x1f43b675, 4);
        AppendBigEndian(m_clusterPrefix, 0x01ffffffffffffffULL, 8); // Each next Cluster ends its predecessor.
        AppendInt(m_clusterPrefix, 0xe7, static_cast<uint64_t>(std::max<int64_t>(0, ptsUs)));
        AppendElementHeader(m_clusterPrefix, 0xa3, 4 + byteCount);
        AppendBigEndian(m_clusterPrefix, 0x81000080, 4); // Track 1, relative time 0, keyframe.
        if (!WritePipeAll(m_clusterPrefix.data(), m_clusterPrefix.size(), outError, deadline)) return false;
    }

    if (!WritePipeAll(bytes, byteCount, outError, deadline)) {
        return false;
    }

    m_framesWritten.fetch_add(1, std::memory_order_relaxed);
    m_bytesWritten.fetch_add(byteCount, std::memory_order_relaxed);
    return true;
}

void EncoderPipe::ForceTerminateChild() {
    m_cancelled.store(true);
    TerminateCurrentChild();
}

void EncoderPipe::TerminateCurrentChild() {
    AcquireSRWLockShared(&m_procLock);
    if (m_procHandle) TerminateProcess(m_procHandle, 1);
    if (m_stdinWrite) CancelIoEx(m_stdinWrite, nullptr);
    ReleaseSRWLockShared(&m_procLock);
}

void EncoderPipe::WarmupProbeCache(
    const EncoderConfig&     cfg,
    const std::wstring&      modRoot,
    uint32_t                 budgetMs,
    const std::atomic<bool>* cancelled)
{
    if (cfg.width < 16 || cfg.height < 16 || cfg.width > 8192 || cfg.height > 8192) return;
    const std::wstring ffExe = ResolveTrustedFfmpegExecutable(cfg.ffmpegPath, modRoot);
    if (ffExe.empty()) return;
    EncoderConfig effCfg = cfg;
    const bool explicitMf = (effCfg.encoder == "mf" || effCfg.encoder == "h264_mf" || effCfg.encoder == "hevc_mf" || effCfg.encoder == "av1_mf");
    if (explicitMf && (effCfg.pixFmt == simd::OutputPixFmt::X2BGR10LE || effCfg.pixFmt == simd::OutputPixFmt::P010LE)) {
        effCfg.pixFmt    = simd::OutputPixFmt::NV12;
        effCfg.isHdr10Pq = false;
    }
    const auto cascade = BuildCascade(effCfg);
    if (cascade.empty()) return;
    const ULONGLONG deadline = GetTickCount64() + (budgetMs > 0 ? budgetMs : 4000u);
    const bool is10BitDirectFmt = (effCfg.pixFmt == simd::OutputPixFmt::X2BGR10LE || effCfg.pixFmt == simd::OutputPixFmt::P010LE);
    std::string probeErr;
    for (const auto& cand : cascade) {
        if (GetTickCount64() >= deadline) break;
        if (cancelled && cancelled->load(std::memory_order_acquire)) break;
        if (is10BitDirectFmt && !cand.supports10BitDirect) continue;
        if (MicroProbeCandidate(ffExe, cand, effCfg.pixFmt, effCfg.width, effCfg.height, effCfg.adapterLuid, probeErr, cancelled, deadline)) {
            break; // First passing candidate is now cached in `s_probeCache`.
        }
    }
}

bool EncoderPipe::Stop(uint32_t timeoutMs, ULONGLONG hardDeadlineMs) {
    auto boundedWait = [&](uint32_t capMs) -> DWORD {
        if (!hardDeadlineMs) return capMs;
        const ULONGLONG now = GetTickCount64();
        if (now >= hardDeadlineMs) return 0u;
        const ULONGLONG rem = hardDeadlineMs - now;
        return static_cast<DWORD>(rem < capMs ? rem : capMs);
    };
    AcquireSRWLockExclusive(&m_procLock);
    HANDLE stdinToClose = m_stdinWrite;
    m_stdinWrite = nullptr;
    HANDLE procToWait = m_procHandle;
    ReleaseSRWLockExclusive(&m_procLock);

    if (stdinToClose) {
        CloseHandle(stdinToClose);
    }

    bool cleanExit = true;
    if (procToWait) {
        DWORD w = WaitForSingleObject(procToWait, boundedWait(timeoutMs));
        if (w == WAIT_TIMEOUT) {
            TerminateProcess(procToWait, 1);
            WaitForSingleObject(procToWait, boundedWait(1000u));
            m_lastExitCode.store(-1, std::memory_order_release);
            cleanExit = false;
        } else {
            DWORD code = 0;
            if (GetExitCodeProcess(procToWait, &code)) {
                m_lastExitCode.store(static_cast<int>(code), std::memory_order_release);
                if (code != 0) cleanExit = false;
            }
        }
        AcquireSRWLockExclusive(&m_procLock);
        m_procHandle = nullptr;
        CloseHandle(procToWait);
        ReleaseSRWLockExclusive(&m_procLock);
    }

    if (m_stderrThread) {
        DWORD wt = WaitForSingleObject(m_stderrThread, boundedWait(1000u));
        if (wt == WAIT_TIMEOUT && m_stderrRead) {
            CancelSynchronousIo(m_stderrThread);
            wt = WaitForSingleObject(m_stderrThread, boundedWait(hardDeadlineMs ? 250u : 1500u));
        }
        if (wt == WAIT_OBJECT_0) {
            CloseHandle(m_stderrThread);
            m_stderrThread = nullptr;
            if (m_stderrRead) {
                CloseHandle(m_stderrRead);
                m_stderrRead = nullptr;
            }
        } else {
            // Never close `m_stderrRead` while `StderrReaderProc` is still alive (`Safety #7`)!
            cleanExit = false;
        }
    } else if (m_stderrRead) {
        CloseHandle(m_stderrRead);
        m_stderrRead = nullptr;
    }

    // Output File Flush & Exclusive-Write-Release Barrier:
    if (procToWait && cleanExit && !m_outputPath.empty() && m_framesWritten.load(std::memory_order_acquire) > 0) {
        bool fileReady = false;
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (hardDeadlineMs && GetTickCount64() >= hardDeadlineMs) break;
            HANDLE hf = CreateFileW(m_outputPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER fsz{};
                BOOL okSz = GetFileSizeEx(hf, &fsz);
                CloseHandle(hf);
                if (okSz && fsz.QuadPart > 0) {
                    fileReady = true;
                    break;
                }
            }
            const DWORD nap = boundedWait(20u);
            if (nap == 0u) break;
            Sleep(nap);
        }
        if (!fileReady) cleanExit = false;
    }

    if (m_planarInput.capacity() * sizeof(uint16_t) > (8u << 20)) {
        std::vector<uint16_t>().swap(m_planarInput);
    } else {
        m_planarInput.clear();
    }
    m_running.store(false, std::memory_order_release);
    return cleanExit;
}

std::string EncoderPipe::GetActiveEncoder() const {
    AcquireSRWLockShared(&m_stderrLock);
    std::string copy = m_activeEncoder;
    ReleaseSRWLockShared(&m_stderrLock);
    return copy;
}

std::string EncoderPipe::GetLastStderrTail() const {
    AcquireSRWLockShared(&m_stderrLock);
    std::string copy = m_stderrBuf;
    ReleaseSRWLockShared(&m_stderrLock);
    return copy;
}

} // namespace uecap

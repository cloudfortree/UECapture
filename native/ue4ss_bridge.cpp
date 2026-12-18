#include "qpc_clock.h"
#include "ue4ss_bridge.h"
#include "capture_manager.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uecap {

namespace {

using Syms = abi::Ue4ssSymbolsV3;

// Thread-local reentry guard so reflected calls made from inside `ProcessEventPre` fallback
// (e.g. `GetFrameCount`, `ExecuteConsoleCommand`, `GetWorldDeltaSeconds`) NEVER recursively re-enter!
thread_local bool tl_inReflectionCall = false;

struct ScopedReflectionGuard {
    bool prev = false;
    ScopedReflectionGuard() : prev(tl_inReflectionCall) { tl_inReflectionCall = true; }
    ~ScopedReflectionGuard() { tl_inReflectionCall = prev; }
};

double NowClockSeconds() {
    return static_cast<double>(QpcMicroseconds()) / 1000000.0;
}

std::wstring ResolveSelfModRootDir() {
    HMODULE selfMod = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&ResolveSelfModRootDir),
        &selfMod);
    wchar_t dllPath[MAX_PATH]{};
    GetModuleFileNameW(selfMod, dllPath, MAX_PATH);
    std::wstring p(dllPath);
    size_t s1 = p.find_last_of(L"\\/");
    if (s1 != std::wstring::npos) p.erase(s1);
    size_t s2 = p.find_last_of(L"\\/");
    if (s2 != std::wstring::npos) p.erase(s2);
    return p;
}

std::wstring ResolveCaptureDirFromModRoot(const std::wstring& modRoot) {
    std::wstring root = modRoot;
    size_t ms = root.find(L"\\Mods\\");
    if (ms != std::wstring::npos) root = root.substr(0, ms);
    return root + L"\\capture";
}

void AppendBootLog(const std::wstring& modRoot, const std::string& line) {
    if (modRoot.empty()) return;
    std::wstring capDir = ResolveCaptureDirFromModRoot(modRoot);
    CreateDirectoryW(capDir.c_str(), nullptr);
    std::wstring logPath = capDir + L"\\uecapture_boot.log";
    HANDLE hf = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char prefix[64]{};
    const int prefixLen = std::snprintf(
        prefix, sizeof(prefix), "[%04u-%02u-%02u %02u:%02u:%02u.%03u][pid=%lu] ",
        static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth), static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour), static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond),
        static_cast<unsigned>(st.wMilliseconds), static_cast<unsigned long>(GetCurrentProcessId()));
    std::string msg;
    if (prefixLen > 0) {
        msg.append(prefix, static_cast<size_t>(std::min<int>(prefixLen, static_cast<int>(sizeof(prefix) - 1))));
    }
    msg += line;
    msg += "\r\n";
    DWORD written = 0;
    WriteFile(hf, msg.data(), static_cast<DWORD>(msg.size()), &written, nullptr);
    CloseHandle(hf);
}

// --- PE Import & Machine-Code Contract Verifiers (Shared by Live `start_mod` and Offline File Checker) ---

bool ASCIIEqualsIgnoreCase(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a - 'A' + 'a') : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b - 'A' + 'a') : *b;
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool FindBytesPattern(const uint8_t* haystack, size_t hayLen, const uint8_t* needle, size_t needleLen, size_t& outOffset) {
    if (!haystack || !needle || needleLen == 0 || hayLen < needleLen) return false;
    for (size_t i = 0; i + needleLen <= hayLen; ++i) {
        if (std::memcmp(haystack + i, needle, needleLen) == 0) {
            outOffset = i;
            return true;
        }
    }
    return false;
}

// --- Unified PE Section / Export / Machine-Code Contract Verifier (Shared by Live `start_mod` & Offline Checker; ZERO Mock Exemptions!) ---

bool VerifyCppUserModBaseCtorBytes(
    const uint8_t* ctorCode,
    size_t         codeLen,
    uint64_t       ctorRva,
    uint64_t       imgSize,
    uint32_t&      outVtableRva,
    std::string&   outErr)
{
    // Verified Release /MD std::wstring SSO `_Myres == 7` pattern at `+0x38` (ModName) and `+0x58` (ModVersion)
    // across Official v3.0.1, #201ceabf, #560411f1, Official v4.0.0, and #235d248e:
    //   Form A (immediate QWORD store): `mov qword ptr [base + 0x38/0x58], 7` (`48/49 C7 40+rm 38/58 07 00 00 00`).
    //   Form B (MSVC v14.4x constant-hoisted GPR, e.g. #235d248e): `mov reg32, 7` (`B8+r 07 00 00 00` or
    //           `41 B8+r 07 00 00 00`) followed by `mov [base + 0x38], reg64` and `mov [base + 0x58], reg64`.
    bool ssoMatched = false;
    uint16_t imm38Mask = 0;
    uint16_t imm58Mask = 0;
    for (size_t i = 0; i + 8 <= codeLen; ++i) {
        const uint8_t rex = ctorCode[i];
        if ((rex & 0xFAu) == 0x48u && ctorCode[i + 1] == 0xC7u) {
            const uint8_t modrm = ctorCode[i + 2];
            if ((modrm & 0xF8u) == 0x40u && (modrm & 0x07u) != 4u &&
                ctorCode[i + 4] == 0x07u && ctorCode[i + 5] == 0x00u &&
                ctorCode[i + 6] == 0x00u && ctorCode[i + 7] == 0x00u)
            {
                const uint8_t baseReg = static_cast<uint8_t>(((rex & 0x01u) << 3) | (modrm & 0x07u));
                const uint8_t disp8   = ctorCode[i + 3];
                if (disp8 == 0x38u) imm38Mask = static_cast<uint16_t>(imm38Mask | (1u << baseReg));
                if (disp8 == 0x58u) imm58Mask = static_cast<uint16_t>(imm58Mask | (1u << baseReg));
            }
        }
    }
    if ((imm38Mask & imm58Mask) != 0u) {
        ssoMatched = true;
    }

    for (size_t p = 0; !ssoMatched && p + 5 <= codeLen; ++p) {
        int    hoistedReg = -1;
        size_t afterImm   = 0;
        if (ctorCode[p] >= 0xB8u && ctorCode[p] <= 0xBFu &&
            ctorCode[p + 1] == 0x07u && ctorCode[p + 2] == 0x00u &&
            ctorCode[p + 3] == 0x00u && ctorCode[p + 4] == 0x00u)
        {
            hoistedReg = static_cast<int>(ctorCode[p] - 0xB8u);
            afterImm   = p + 5;
        } else if (p + 6 <= codeLen && ctorCode[p] == 0x41u &&
                   ctorCode[p + 1] >= 0xB8u && ctorCode[p + 1] <= 0xBFu &&
                   ctorCode[p + 2] == 0x07u && ctorCode[p + 3] == 0x00u &&
                   ctorCode[p + 4] == 0x00u && ctorCode[p + 5] == 0x00u)
        {
            hoistedReg = 8 + static_cast<int>(ctorCode[p + 1] - 0xB8u);
            afterImm   = p + 6;
        }
        if (hoistedReg < 0) continue;

        const uint8_t wantRexR = static_cast<uint8_t>(((hoistedReg >> 3) & 1) << 2);
        const uint8_t wantRegF = static_cast<uint8_t>((hoistedReg & 7) << 3);
        uint16_t reg38Mask = 0;
        uint16_t reg58Mask = 0;
        for (size_t s = afterImm; s + 4 <= codeLen; ++s) {
            const uint8_t rex = ctorCode[s];
            if ((rex & 0xFEu) == (0x48u | wantRexR) && ctorCode[s + 1] == 0x89u) {
                const uint8_t modrm = ctorCode[s + 2];
                if ((modrm & 0xC0u) == 0x40u && (modrm & 0x38u) == wantRegF && (modrm & 0x07u) != 4u) {
                    const uint8_t baseReg = static_cast<uint8_t>(((rex & 0x01u) << 3) | (modrm & 0x07u));
                    const uint8_t disp8   = ctorCode[s + 3];
                    if (disp8 == 0x38u) reg38Mask = static_cast<uint16_t>(reg38Mask | (1u << baseReg));
                    if (disp8 == 0x58u) reg58Mask = static_cast<uint16_t>(reg58Mask | (1u << baseReg));
                }
            }
        }
        if ((reg38Mask & reg58Mask) != 0u) {
            ssoMatched = true;
        }
    }

    if (!ssoMatched) {
        outErr = "cppusermodbase_ctor_sso_layout_mismatch";
        return false;
    }

    // Match `lea rax, [rip + disp32]` (48 8D 05 <disp32>) or `lea rdx, [rip + disp32]` (48 8D 15 <disp32>)
    // followed within a 25-byte scheduling window by `mov [rcx|rbx|rdi], rax/rdx` (48 89 01/03/07 or 11/13/17).
    bool foundVt = false;
    for (size_t idx = 0; idx + 10 <= codeLen; ++idx) {
        bool isLeaRax = (ctorCode[idx] == 0x48 && ctorCode[idx + 1] == 0x8D && ctorCode[idx + 2] == 0x05);
        bool isLeaRdx = (ctorCode[idx] == 0x48 && ctorCode[idx + 1] == 0x8D && ctorCode[idx + 2] == 0x15);
        if (!isLeaRax && !isLeaRdx) continue;

        bool storeMatch = false;
        const size_t scanEnd = std::min<size_t>(codeLen - 3, idx + 32);
        for (size_t s = idx + 7; s <= scanEnd; ++s) {
            if (isLeaRax && ((ctorCode[s] == 0x33 && ctorCode[s + 1] == 0xC0) ||
                             (ctorCode[s] == 0x48 && ctorCode[s + 1] == 0x8D && ctorCode[s + 2] == 0x05)))
            {
                break; // rax clobbered before store
            }
            if (isLeaRdx && ((ctorCode[s] == 0x33 && ctorCode[s + 1] == 0xD2) ||
                             (ctorCode[s] == 0x48 && ctorCode[s + 1] == 0x8D && ctorCode[s + 2] == 0x15)))
            {
                break; // rdx clobbered before store
            }
            if (ctorCode[s] == 0x48 && ctorCode[s + 1] == 0x89) {
                uint8_t modrm = ctorCode[s + 2];
                if (isLeaRax && (modrm == 0x01 || modrm == 0x03 || modrm == 0x07)) { storeMatch = true; break; }
                if (isLeaRdx && (modrm == 0x11 || modrm == 0x13 || modrm == 0x17)) { storeMatch = true; break; }
            }
        }
        if (!storeMatch) continue;

        int32_t disp = 0;
        std::memcpy(&disp, ctorCode + idx + 3, 4);
        int64_t vtRvaSigned = static_cast<int64_t>(ctorRva + idx + 7) + disp;
        if (vtRvaSigned > 0 && static_cast<uint64_t>(vtRvaSigned) + abi::kMinModVtableSlots * 8ULL <= imgSize) {
            outVtableRva = static_cast<uint32_t>(vtRvaSigned);
            foundVt = true;
            break;
        }
    }
    if (!foundVt) {
        outErr = "cppusermodbase_ctor_vtable_lea_mismatch";
        return false;
    }
    return true;
}

bool VerifyFCallbackOptionsCtorBytes(const uint8_t* ctorCode, size_t codeLen, std::string& outErr) {
    // Verified instruction fingerprint of ??0FCallbackOptions@Hook@Unreal@RC@@QEAA@XZ (size 0x48):
    //   Clears 2 bool flags at +0x00..+0x01 (`66 C7 01 00 00` or `C6 01 00` + `C6 41 01 00` or `66 89 ...`),
    //   and initializes two Release /MD std::wstring SSO `_Myres == 7` at `+0x20` and `+0x40`!
    const uint8_t kHeadWord[]   = { 0x66, 0xC7, 0x01, 0x00, 0x00 };
    const uint8_t kHeadWordRbx[]= { 0x66, 0xC7, 0x03, 0x00, 0x00 };
    const uint8_t kHeadAxRcx[]  = { 0x66, 0x89, 0x01 };
    const uint8_t kHeadDxRcx[]  = { 0x66, 0x89, 0x11 };
    const uint8_t kHeadAxRbx[]  = { 0x66, 0x89, 0x03 };
    const uint8_t kHeadDxRbx[]  = { 0x66, 0x89, 0x13 };
    const uint8_t kHeadAxRdi[]  = { 0x66, 0x89, 0x07 };
    const uint8_t kHeadDxRdi[]  = { 0x66, 0x89, 0x17 };
    const uint8_t kHeadB0[]     = { 0xC6, 0x01, 0x00 };
    const uint8_t kHeadB1[]     = { 0xC6, 0x41, 0x01, 0x00 };
    const uint8_t kHeadAl0Rcx[] = { 0x88, 0x01 };
    const uint8_t kHeadAl1Rcx[] = { 0x88, 0x41, 0x01 };
    const uint8_t kHeadAl0Rbx[] = { 0x88, 0x03 };
    const uint8_t kHeadAl1Rbx[] = { 0x88, 0x43, 0x01 };
    const uint8_t kSso1Rcx[]    = { 0x48, 0xC7, 0x41, 0x20, 0x07, 0x00, 0x00, 0x00 };
    const uint8_t kSso2Rcx[]    = { 0x48, 0xC7, 0x41, 0x40, 0x07, 0x00, 0x00, 0x00 };
    const uint8_t kSso1Rbx[]    = { 0x48, 0xC7, 0x43, 0x20, 0x07, 0x00, 0x00, 0x00 };
    const uint8_t kSso2Rbx[]    = { 0x48, 0xC7, 0x43, 0x40, 0x07, 0x00, 0x00, 0x00 };
    const uint8_t kSso1Rdi[]    = { 0x48, 0xC7, 0x47, 0x20, 0x07, 0x00, 0x00, 0x00 };
    const uint8_t kSso2Rdi[]    = { 0x48, 0xC7, 0x47, 0x40, 0x07, 0x00, 0x00, 0x00 };

    size_t d = 0;
    const size_t headWin = std::min<size_t>(codeLen, 40);
    const bool hasHead =
        FindBytesPattern(ctorCode, headWin, kHeadWord, sizeof(kHeadWord), d) ||
        FindBytesPattern(ctorCode, headWin, kHeadWordRbx, sizeof(kHeadWordRbx), d) ||
        FindBytesPattern(ctorCode, headWin, kHeadAxRcx, sizeof(kHeadAxRcx), d) ||
        FindBytesPattern(ctorCode, headWin, kHeadDxRcx, sizeof(kHeadDxRcx), d) ||
        FindBytesPattern(ctorCode, headWin, kHeadAxRbx, sizeof(kHeadAxRbx), d) ||
        FindBytesPattern(ctorCode, headWin, kHeadDxRbx, sizeof(kHeadDxRbx), d) ||
        FindBytesPattern(ctorCode, headWin, kHeadAxRdi, sizeof(kHeadAxRdi), d) ||
        FindBytesPattern(ctorCode, headWin, kHeadDxRdi, sizeof(kHeadDxRdi), d) ||
        (FindBytesPattern(ctorCode, headWin, kHeadB0, sizeof(kHeadB0), d) &&
         FindBytesPattern(ctorCode, headWin, kHeadB1, sizeof(kHeadB1), d)) ||
        (FindBytesPattern(ctorCode, headWin, kHeadAl0Rcx, sizeof(kHeadAl0Rcx), d) &&
         FindBytesPattern(ctorCode, headWin, kHeadAl1Rcx, sizeof(kHeadAl1Rcx), d)) ||
        (FindBytesPattern(ctorCode, headWin, kHeadAl0Rbx, sizeof(kHeadAl0Rbx), d) &&
         FindBytesPattern(ctorCode, headWin, kHeadAl1Rbx, sizeof(kHeadAl1Rbx), d));
    const bool hasSso1 =
        FindBytesPattern(ctorCode, codeLen, kSso1Rcx, sizeof(kSso1Rcx), d) ||
        FindBytesPattern(ctorCode, codeLen, kSso1Rbx, sizeof(kSso1Rbx), d) ||
        FindBytesPattern(ctorCode, codeLen, kSso1Rdi, sizeof(kSso1Rdi), d);
    const bool hasSso2 =
        FindBytesPattern(ctorCode, codeLen, kSso2Rcx, sizeof(kSso2Rcx), d) ||
        FindBytesPattern(ctorCode, codeLen, kSso2Rbx, sizeof(kSso2Rbx), d) ||
        FindBytesPattern(ctorCode, codeLen, kSso2Rdi, sizeof(kSso2Rdi), d);

    if (!hasHead || !hasSso1 || !hasSso2) {
        outErr = "fcallbackoptions_ctor_layout_mismatch";
        return false;
    }
    return true;
}

// Required Level 2 reflection, weak-ptr, thread-identity & callback symbol list.
const char* const kRequiredLevel2Symbols[] = {
    Syms::kIsInGameThreadRaw,
    Syms::kIsGameThreadInitialized,
    Syms::kFCallbackOptionsCtor,
    Syms::kFCallbackOptionsDtor,
    Syms::kRegEngineTickPreId,
    Syms::kRegViewportTickPreId,
    Syms::kRegProcessEventPreId,
    Syms::kUnregisterCallback,
    Syms::kStaticFindObjectSlow,
    Syms::kFindFirstOfW,
    Syms::kFindAllOfW,
    Syms::kObjArrayGetNumElements,
    Syms::kObjArrayIndexToObject,
    Syms::kObjItemGetUObject,
    Syms::kObjItemIsUnreachable,
    Syms::kFWeakObjPtrCtor,
    Syms::kFWeakObjPtrGet,
    Syms::kUObjectProcessEvent,
    Syms::kUObjectGetWorld,
    Syms::kUObjectIsUnreachable,
    Syms::kUObjectGetFullName,
    Syms::kUObjectGetName,
    Syms::kUObjectGetPropByName,
    Syms::kUObjectGetFuncByName,
    Syms::kUObjectGetValPtrByName,
    Syms::kUObjectGetClassPrivate,
    Syms::kUObjectGetOuterPrivate,
    Syms::kUStructGetSuperStruct,
    Syms::kUStructGetFirstProperty,
    Syms::kUFunctionGetParmsSize,
    Syms::kFFieldGetNext,
    Syms::kFFieldGetName,
    Syms::kFFieldGetClass,
    Syms::kFFieldClassVariantGetName,
    Syms::kFPropGetOffsetInternal,
    Syms::kFPropGetArrayDim,
    Syms::kFPropGetPropertyFlags,
    Syms::kFPropGetSize,
    Syms::kFBoolGetInContainer,
    Syms::kFBoolSetInContainer,
    Syms::kFObjGetPropVal,
    Syms::kFObjSetPropVal,
    Syms::kFArrayGetInner,
    Syms::kFStringCtorW,
    Syms::kFStringCtorEmpty,
    Syms::kFStringDtor,
};

// Exact gate-verified RVAs produced by `AnalyzeHostPeImage` so runtime binding NEVER re-resolves via
// `GetProcAddress` (which would follow forwarded or unverified optional exports!).
struct VerifiedHostExports {
    uint32_t                                  baseCtorRva          = 0;
    uint32_t                                  baseDtorRva          = 0;
    uint32_t                                  regOnUnrealInitRva   = 0;
    uint32_t                                  isUe4ssInitRva       = 0;
    uint32_t                                  isEngineTickAvailRva = 0;
    uint32_t                                  baseVtableRva        = 0;
    std::unordered_map<std::string, uint32_t> level2Rvas;
    std::unordered_map<std::string, uint32_t> optionalRvas;
};

// --- Dynamically Resolved UE4SS Function Pointers & Reflection Adapter ---

struct Ue4ssApiTable {
    // Lifecycle
    using PFN_BaseCtor             = void(__fastcall*)(void* self);
    using PFN_BaseDtor             = void(__fastcall*)(void* self);
    using PFN_RegisterOnUnrealInit = void(__fastcall*)(void* self, void(*cb)(void*));
    using PFN_IsUe4ssInitialized   = bool(__cdecl*)();
    using PFN_IsEngineTickAvail    = bool(__cdecl*)();
    using PFN_IsInGameThreadRaw    = bool(__cdecl*)();
    using PFN_IsGameThreadInit     = bool(__cdecl*)();

    // Hook registration (ID-returning overloads using EXACT UE4SS TCallbackIterationData<void>& std::function ABI!)
    using EngineTickFn             = abi::EngineTickFn;
    using ViewportTickFn           = abi::ViewportTickFn;
    using ProcessEventFn           = abi::ProcessEventFn;
    using ScriptFunctionHookFn     = abi::ScriptFunctionHookFn;

    using PFN_RegEngineTickPre     = uint64_t(__cdecl*)(EngineTickFn, abi::FCallbackOptionsAbi);
    using PFN_RegViewportTickPre   = uint64_t(__cdecl*)(ViewportTickFn, abi::FCallbackOptionsAbi);
    using PFN_RegProcessEventPre   = uint64_t(__cdecl*)(ProcessEventFn, abi::FCallbackOptionsAbi);
    using PFN_UnregisterCallback   = bool(__cdecl*)(uint64_t);
    using PFN_UObjGlobalsRegHook   = std::pair<int32_t, int32_t>(__cdecl*)(
        void* uFn, ScriptFunctionHookFn pre, ScriptFunctionHookFn post, void* customData);
    using PFN_UObjGlobalsUnregHook = void(__cdecl*)(void* uFn, std::pair<int32_t, int32_t> callbackIds);
    using PFN_FFrameLocals         = uint8_t**(__fastcall*)(void* frame);

    // UObjectGlobals / FUObjectArray / FWeakObjectPtr
    using PFN_StaticFindObjectSlow = void*(__cdecl*)(void* objClass, void* inOuter, const wchar_t* name, bool exactClass);
    using PFN_FindFirstOfW         = void*(__cdecl*)(const wchar_t* className);
    using PFN_FindAllOfW           = void(__cdecl*)(const wchar_t* className, std::vector<void*>& outObjs);
    using PFN_GetNumElements       = int32_t(__cdecl*)();
    using PFN_IndexToObject        = void*(__cdecl*)(int32_t index);
    using PFN_ItemGetUObject       = void*(__fastcall*)(const void* item);
    using PFN_ItemIsUnreachable    = bool(__fastcall*)(const void* item);
    using PFN_UObjGetInternalIndex = int32_t(__fastcall*)(const void* obj);
    using PFN_ItemGetSerialRef     = int32_t*(__fastcall*)(void* item);
    using PFN_FWeakObjPtrCtor      = void*(__fastcall*)(abi::FWeakObjectPtrAbi* self, const void* obj);
    using PFN_FWeakObjPtrGet       = void*(__fastcall*)(const abi::FWeakObjectPtrAbi* self);

    // UObject / UStruct / UFunction / FField / FProperty
    using PFN_ProcessEvent         = void(__fastcall*)(void* obj, void* uFn, void* parms);
    using PFN_GetWorld             = void*(__fastcall*)(const void* obj);
    using PFN_IsUnreachable        = bool(__fastcall*)(void* obj);
    using PFN_GetFullNameSret      = std::wstring*(__fastcall*)(const void* obj, std::wstring* outUninit, void* stopOuter);
    using PFN_GetNameSret          = std::wstring*(__fastcall*)(const void* obj, std::wstring* outUninit);
    using PFN_GetPropByName        = void*(__fastcall*)(void* obj, const wchar_t* propName);
    using PFN_GetFuncByName        = void*(__fastcall*)(void* obj, const wchar_t* funcName);
    using PFN_GetValPtrByName      = void*(__fastcall*)(void* obj, const wchar_t* propName);
    using PFN_GetClassPrivateRef   = void**(__fastcall*)(void* obj);
    using PFN_GetOuterPrivateRef   = void**(__fastcall*)(void* obj);
    using PFN_GetSuperStructRef    = void**(__fastcall*)(void* st);
    using PFN_GetFirstProperty     = void*(__fastcall*)(void* st);
    using PFN_GetParmsSizeRef      = uint16_t*(__fastcall*)(void* uFn);

    using PFN_FFieldGetNextRef     = void**(__fastcall*)(void* field);
    using PFN_FFieldGetNameSret    = std::wstring*(__fastcall*)(const void* field, std::wstring* outUninit);
    using PFN_FFieldGetClassSret   = abi::FFieldClassVariantAbi*(__fastcall*)(void* field, abi::FFieldClassVariantAbi* outUninit);
    using PFN_FcvGetNameSret       = std::wstring*(__fastcall*)(const abi::FFieldClassVariantAbi* fcv, std::wstring* outUninit);
    using PFN_GetOffsetRef         = int32_t*(__fastcall*)(void* prop);
    using PFN_GetArrayDimRef       = int32_t*(__fastcall*)(void* prop);
    using PFN_GetPropFlagsRef      = uint64_t*(__fastcall*)(void* prop);
    using PFN_GetPropSize          = int32_t(__fastcall*)(const void* prop);

    using PFN_FBoolGetInContainer  = bool(__fastcall*)(void* boolProp, const void* containerBase, int32_t arrayIdx);
    using PFN_FBoolSetInContainer  = void(__fastcall*)(void* boolProp, void* containerBase, bool value, int32_t arrayIdx);
    using PFN_FObjGetPropVal       = void*(__fastcall*)(const void* objProp, const void* propValAddr);
    using PFN_FObjSetPropVal       = void(__fastcall*)(const void* objProp, void* propValAddr, void* objVal);
    using PFN_FArrayGetInnerRef    = void**(__fastcall*)(void* arrProp);

    using PFN_FStringCtorW         = void*(__fastcall*)(abi::FStringAbi* self, const wchar_t* str);
    using PFN_FStringCtorEmpty     = void*(__fastcall*)(abi::FStringAbi* self);
    using PFN_FStringDtor          = void(__fastcall*)(abi::FStringAbi* self);
    using PFN_FNameCtorW           = void*(__fastcall*)(void* self, const wchar_t* name, int32_t findType, void* unused);
    using PFN_FNameToStringSret    = std::wstring*(__fastcall*)(const void* self, std::wstring* outUninit);

    HMODULE                  hHost               = nullptr;
    PFN_BaseCtor             baseCtor            = nullptr;
    PFN_BaseDtor             baseDtor            = nullptr;
    PFN_RegisterOnUnrealInit regOnUnrealInit     = nullptr;
    PFN_IsUe4ssInitialized   isUe4ssInitialized  = nullptr;
    PFN_IsEngineTickAvail    isEngineTickAvail   = nullptr;
    PFN_IsInGameThreadRaw    isInGameThreadRaw   = nullptr;
    PFN_IsGameThreadInit     isGameThreadInit    = nullptr;

    PFN_RegEngineTickPre     regEngineTickPre      = nullptr;
    PFN_RegViewportTickPre   regViewportTickPre    = nullptr;
    PFN_RegProcessEventPre   regProcessEventPre    = nullptr;
    PFN_RegProcessEventPre   regProcessEventPostId = nullptr;
    PFN_UnregisterCallback   unregisterCallback    = nullptr;

    PFN_StaticFindObjectSlow staticFindSlow      = nullptr;
    PFN_FindFirstOfW         findFirstOfW        = nullptr;
    PFN_FindAllOfW           findAllOfW          = nullptr;
    PFN_GetNumElements       objArrayGetNum      = nullptr;
    PFN_IndexToObject        objArrayIndexToObj  = nullptr;
    PFN_ItemGetUObject       itemGetUObject      = nullptr;
    PFN_ItemIsUnreachable    itemIsUnreachable   = nullptr;
    PFN_FWeakObjPtrCtor      fweakObjPtrCtor     = nullptr;
    PFN_FWeakObjPtrGet       fweakObjPtrGet      = nullptr;

    PFN_ProcessEvent         processEvent        = nullptr;
    PFN_GetWorld             getWorld            = nullptr;
    PFN_IsUnreachable        isUnreachable       = nullptr;
    PFN_GetFullNameSret      getFullNameSret     = nullptr;
    PFN_GetNameSret          getNameSret         = nullptr;
    PFN_GetPropByName        getPropByName       = nullptr;
    PFN_GetFuncByName        getFuncByName       = nullptr;
    PFN_GetValPtrByName      getValPtrByName     = nullptr;
    PFN_GetClassPrivateRef   getClassPrivateRef  = nullptr;
    PFN_GetOuterPrivateRef   getOuterPrivateRef  = nullptr;
    PFN_GetSuperStructRef    getSuperStructRef   = nullptr;
    PFN_GetFirstProperty     getFirstProperty    = nullptr;
    PFN_GetParmsSizeRef      getParmsSizeRef     = nullptr;

    PFN_FFieldGetNextRef     ffieldGetNextRef    = nullptr;
    PFN_FFieldGetNameSret    ffieldGetNameSret   = nullptr;
    PFN_FFieldGetClassSret   ffieldGetClassSret  = nullptr;
    PFN_FcvGetNameSret       fcvGetNameSret      = nullptr;
    PFN_GetOffsetRef         getOffsetRef        = nullptr;
    PFN_GetArrayDimRef       getArrayDimRef      = nullptr;
    PFN_GetPropFlagsRef      getPropFlagsRef     = nullptr;
    PFN_GetPropSize          getPropSize         = nullptr;

    PFN_FBoolGetInContainer  fboolGetInContainer = nullptr;
    PFN_FBoolSetInContainer  fboolSetInContainer = nullptr;
    PFN_FObjGetPropVal       fobjGetPropVal      = nullptr;
    PFN_FObjSetPropVal       fobjSetPropVal      = nullptr;
    PFN_FArrayGetInnerRef    farrayGetInnerRef   = nullptr;

    PFN_FStringCtorW         fstringCtorW        = nullptr;
    PFN_FStringCtorEmpty     fstringCtorEmpty    = nullptr;
    PFN_FStringDtor          fstringDtor         = nullptr;
    PFN_FNameCtorW           fnameCtorW          = nullptr;
    PFN_FNameToStringSret    fnameToStringSret   = nullptr;
    PFN_UObjGetInternalIndex uobjGetInternalIndex= nullptr;
    PFN_ItemGetSerialRef     itemGetSerialRef    = nullptr;
    PFN_UObjGlobalsRegHook   regScriptHook       = nullptr;
    PFN_UObjGlobalsUnregHook unregScriptHook     = nullptr;
    PFN_FFrameLocals         fframeLocals        = nullptr;

    template <typename Fn>
    static bool BindFromRva(HMODULE h, uint32_t rva, Fn& out) {
        if (!h || rva == 0) {
            out = nullptr;
            return false;
        }
        out = reinterpret_cast<Fn>(reinterpret_cast<uint8_t*>(h) + rva);
        return true;
    }

    template <typename Fn>
    static bool BindLevel2Sym(HMODULE h, const VerifiedHostExports& verified, const char* name, Fn& out) {
        auto it = verified.level2Rvas.find(name);
        if (it == verified.level2Rvas.end() || it->second == 0) {
            out = nullptr;
            return false;
        }
        return BindFromRva(h, it->second, out);
    }

    template <typename Fn>
    static void BindOptionalSym(HMODULE h, const VerifiedHostExports& verified, const char* name, Fn& out) {
        if (!name || !name[0]) {
            out = nullptr;
            return;
        }
        auto it = verified.optionalRvas.find(name);
        if (it == verified.optionalRvas.end() || it->second == 0) {
            out = nullptr;
            return;
        }
        BindFromRva(h, it->second, out);
    }

    bool BindCoreFromVerified(HMODULE h, const VerifiedHostExports& verified) {
        hHost = h;
        bool ok = true;
        ok &= BindFromRva(h, verified.baseCtorRva, baseCtor);
        ok &= BindFromRva(h, verified.baseDtorRva, baseDtor);
        BindFromRva(h, verified.regOnUnrealInitRva, regOnUnrealInit);
        BindFromRva(h, verified.isUe4ssInitRva,     isUe4ssInitialized);
        return ok;
    }

    bool BindLevel2FromVerified(HMODULE h, const VerifiedHostExports& verified) {
        hHost = h;
        bool ok = true;
        ok &= BindLevel2Sym(h, verified, Syms::kIsInGameThreadRaw,         isInGameThreadRaw);
        ok &= BindLevel2Sym(h, verified, Syms::kIsGameThreadInitialized,   isGameThreadInit);
        ok &= BindLevel2Sym(h, verified, Syms::kRegEngineTickPreId,        regEngineTickPre);
        ok &= BindLevel2Sym(h, verified, Syms::kRegViewportTickPreId,      regViewportTickPre);
        ok &= BindLevel2Sym(h, verified, Syms::kRegProcessEventPreId,      regProcessEventPre);
        ok &= BindLevel2Sym(h, verified, Syms::kUnregisterCallback,        unregisterCallback);
        ok &= BindLevel2Sym(h, verified, Syms::kStaticFindObjectSlow,      staticFindSlow);
        ok &= BindLevel2Sym(h, verified, Syms::kFindFirstOfW,              findFirstOfW);
        ok &= BindLevel2Sym(h, verified, Syms::kFindAllOfW,                findAllOfW);
        ok &= BindLevel2Sym(h, verified, Syms::kObjArrayGetNumElements,    objArrayGetNum);
        ok &= BindLevel2Sym(h, verified, Syms::kObjArrayIndexToObject,     objArrayIndexToObj);
        ok &= BindLevel2Sym(h, verified, Syms::kObjItemGetUObject,         itemGetUObject);
        ok &= BindLevel2Sym(h, verified, Syms::kObjItemIsUnreachable,      itemIsUnreachable);
        ok &= BindLevel2Sym(h, verified, Syms::kFWeakObjPtrCtor,           fweakObjPtrCtor);
        ok &= BindLevel2Sym(h, verified, Syms::kFWeakObjPtrGet,            fweakObjPtrGet);
        ok &= BindLevel2Sym(h, verified, Syms::kUObjectProcessEvent,       processEvent);
        ok &= BindLevel2Sym(h, verified, Syms::kUObjectGetWorld,           getWorld);
        ok &= BindLevel2Sym(h, verified, Syms::kUObjectIsUnreachable,      isUnreachable);
        ok &= BindLevel2Sym(h, verified, Syms::kUObjectGetFullName,        getFullNameSret);
        ok &= BindLevel2Sym(h, verified, Syms::kUObjectGetName,            getNameSret);
        ok &= BindLevel2Sym(h, verified, Syms::kUObjectGetPropByName,      getPropByName);
        ok &= BindLevel2Sym(h, verified, Syms::kUObjectGetFuncByName,      getFuncByName);
        ok &= BindLevel2Sym(h, verified, Syms::kUObjectGetValPtrByName,    getValPtrByName);
        ok &= BindLevel2Sym(h, verified, Syms::kUObjectGetClassPrivate,    getClassPrivateRef);
        ok &= BindLevel2Sym(h, verified, Syms::kUObjectGetOuterPrivate,    getOuterPrivateRef);
        ok &= BindLevel2Sym(h, verified, Syms::kUStructGetSuperStruct,     getSuperStructRef);
        ok &= BindLevel2Sym(h, verified, Syms::kUStructGetFirstProperty,   getFirstProperty);
        ok &= BindLevel2Sym(h, verified, Syms::kUFunctionGetParmsSize,     getParmsSizeRef);
        ok &= BindLevel2Sym(h, verified, Syms::kFFieldGetNext,             ffieldGetNextRef);
        ok &= BindLevel2Sym(h, verified, Syms::kFFieldGetName,             ffieldGetNameSret);
        ok &= BindLevel2Sym(h, verified, Syms::kFFieldGetClass,            ffieldGetClassSret);
        ok &= BindLevel2Sym(h, verified, Syms::kFFieldClassVariantGetName, fcvGetNameSret);
        ok &= BindLevel2Sym(h, verified, Syms::kFPropGetOffsetInternal,    getOffsetRef);
        ok &= BindLevel2Sym(h, verified, Syms::kFPropGetArrayDim,          getArrayDimRef);
        ok &= BindLevel2Sym(h, verified, Syms::kFPropGetPropertyFlags,     getPropFlagsRef);
        ok &= BindLevel2Sym(h, verified, Syms::kFPropGetSize,              getPropSize);
        ok &= BindLevel2Sym(h, verified, Syms::kFBoolGetInContainer,       fboolGetInContainer);
        ok &= BindLevel2Sym(h, verified, Syms::kFBoolSetInContainer,       fboolSetInContainer);
        ok &= BindLevel2Sym(h, verified, Syms::kFObjGetPropVal,            fobjGetPropVal);
        ok &= BindLevel2Sym(h, verified, Syms::kFObjSetPropVal,            fobjSetPropVal);
        ok &= BindLevel2Sym(h, verified, Syms::kFArrayGetInner,            farrayGetInnerRef);
        ok &= BindLevel2Sym(h, verified, Syms::kFStringCtorW,              fstringCtorW);
        ok &= BindLevel2Sym(h, verified, Syms::kFStringCtorEmpty,          fstringCtorEmpty);
        ok &= BindLevel2Sym(h, verified, Syms::kFStringDtor,               fstringDtor);
        BindFromRva(h, verified.isEngineTickAvailRva,                      isEngineTickAvail);
        BindOptionalSym(h, verified, Syms::kRegProcessEventPostId,         regProcessEventPostId);
        BindOptionalSym(h, verified, Syms::kFNameCtorW,                    fnameCtorW);
        BindOptionalSym(h, verified, Syms::kFNameToString,                 fnameToStringSret);
        BindOptionalSym(h, verified, Syms::kUObjectGetInternalIndex,       uobjGetInternalIndex);
        BindOptionalSym(h, verified, Syms::kFUObjectItemGetSerial,         itemGetSerialRef);
        BindOptionalSym(h, verified, Syms::kUObjectGlobalsRegHook,         regScriptHook);
        BindOptionalSym(h, verified, Syms::kUObjectGlobalsUnregHook,       unregScriptHook);
        BindOptionalSym(h, verified, Syms::kFFrameLocals,                  fframeLocals);
        return ok;
    }

    std::wstring CallGetName(const void* obj) const {
        if (!obj || !getNameSret) return L"";
        try {
            alignas(std::wstring) unsigned char buf[sizeof(std::wstring)];
            std::wstring* s = getNameSret(obj, reinterpret_cast<std::wstring*>(buf));
            std::wstring out = std::move(*s);
            s->~basic_string();
            return out;
        } catch (...) {
            return L"";
        }
    }

    std::wstring CallFNameToString(const void* fnamePtr) const {
        if (!fnamePtr || !fnameToStringSret) return L"";
        try {
            alignas(std::wstring) unsigned char buf[sizeof(std::wstring)];
            std::wstring* s = fnameToStringSret(fnamePtr, reinterpret_cast<std::wstring*>(buf));
            std::wstring out = std::move(*s);
            s->~basic_string();
            return out;
        } catch (...) {
            return L"";
        }
    }

    std::wstring CallGetFullName(const void* obj) const {
        if (!obj || !getFullNameSret) return L"";
        try {
            alignas(std::wstring) unsigned char buf[sizeof(std::wstring)];
            std::wstring* s = getFullNameSret(obj, reinterpret_cast<std::wstring*>(buf), nullptr);
            std::wstring out = std::move(*s);
            s->~basic_string();
            return out;
        } catch (...) {
            return L"";
        }
    }

    std::wstring CallFieldGetName(const void* field) const {
        if (!field || !ffieldGetNameSret) return L"";
        try {
            alignas(std::wstring) unsigned char buf[sizeof(std::wstring)];
            std::wstring* s = ffieldGetNameSret(field, reinterpret_cast<std::wstring*>(buf));
            std::wstring out = std::move(*s);
            s->~basic_string();
            return out;
        } catch (...) {
            return L"";
        }
    }

    std::wstring CallFieldClassName(void* field) const {
        if (!field || !ffieldGetClassSret || !fcvGetNameSret) return L"";
        try {
            abi::FFieldClassVariantAbi fcv{};
            ffieldGetClassSret(field, &fcv);
            alignas(std::wstring) unsigned char buf[sizeof(std::wstring)];
            std::wstring* s = fcvGetNameSret(&fcv, reinterpret_cast<std::wstring*>(buf));
            std::wstring out = std::move(*s);
            s->~basic_string();
            return out;
        } catch (...) {
            return L"";
        }
    }
};

// --- Safe UE4SS Reflection Implementation (GameThread-only, Zero Manual FUObjectItem/FString/FBool UB) ---

constexpr uint64_t kCpfParm       = 0x0000000000000080ULL;
constexpr uint64_t kCpfReturnParm = 0x0000000000000400ULL;

struct ParamValue {
    enum class Kind : uint8_t { None, Object, WString, Double, Int64, Bool };
    Kind         kind    = Kind::None;
    void*        objVal  = nullptr;
    std::wstring strVal;
    double       dblVal  = 0.0;
    int64_t      i64Val  = 0;
    bool         boolVal = false;

    static ParamValue Obj(void* p)                  { ParamValue v; v.kind = Kind::Object;  v.objVal  = p; return v; }
    static ParamValue Str(const std::wstring& s)    { ParamValue v; v.kind = Kind::WString; v.strVal  = s; return v; }
    static ParamValue F64(double d)                 { ParamValue v; v.kind = Kind::Double;  v.dblVal  = d; return v; }
    static ParamValue I64(int64_t i)                { ParamValue v; v.kind = Kind::Int64;   v.i64Val  = i; return v; }
    static ParamValue Bool(bool b)                  { ParamValue v; v.kind = Kind::Bool;    v.boolVal = b; return v; }
};

class Ue4ssReflectionApi final : public IEngineReflectionApi, public ICamSeqReflectionApi {
public:
    explicit Ue4ssReflectionApi(const Ue4ssApiTable& api) : m_api(api) {}

    bool IsValidObject(void* obj) override {
        if (!obj) return false;
        ScopedReflectionGuard g;
        try {
            if (m_api.isUnreachable && m_api.isUnreachable(obj)) return false;
            return true;
        } catch (...) {
            return false;
        }
    }

    WeakObjectHandle MakeWeak(void* obj) override {
        WeakObjectHandle h{};
        if (!obj || !IsValidObject(obj)) return h;
        ScopedReflectionGuard g;
        try {
            if (m_api.uobjGetInternalIndex && m_api.objArrayIndexToObj && m_api.itemGetSerialRef) {
                const int32_t idx = m_api.uobjGetInternalIndex(obj);
                const int32_t num = m_api.objArrayGetNum ? m_api.objArrayGetNum() : INT32_MAX;
                if (idx >= 0 && idx < num) {
                    if (void* item = m_api.objArrayIndexToObj(idx)) {
                        const bool itemReachable = !m_api.itemIsUnreachable || !m_api.itemIsUnreachable(item);
                        void* itemObj = m_api.itemGetUObject ? m_api.itemGetUObject(item) : nullptr;
                        if (itemReachable && itemObj == obj) {
                            const int32_t* serPtr = m_api.itemGetSerialRef(item);
                            const int32_t  serial = serPtr ? *serPtr : 0;
                            if (serial == 0) {
                                // Zero-serial UObjects (e.g. permanent CDOs / UE5.5 objects prior to serial allocation):
                                // never call host FWeakObjectPtr ctor, which crashes in AllocateSerialNumber on #201ceabf.
                                h.objectIndex        = idx;
                                h.objectSerialNumber = 0;
                                h.zeroSerialRawObj   = obj;
                                h.zeroSerialFullName = m_api.CallGetFullName(obj);
                                return h;
                            }
                        }
                    }
                }
            }
            if (!m_api.fweakObjPtrCtor) return h;
            abi::FWeakObjectPtrAbi raw{};
            m_api.fweakObjPtrCtor(&raw, obj);
            h.objectIndex        = raw.objectIndex;
            h.objectSerialNumber = raw.objectSerialNumber;
        } catch (...) {
            h = WeakObjectHandle{};
        }
        return h;
    }

    void* ResolveWeak(WeakObjectHandle handle) override {
        return ResolveWeakRef(handle);
    }

    void* ResolveWeakRef(const WeakObjectHandle& handle) {
        if (handle.IsNull()) return nullptr;
        ScopedReflectionGuard g;
        try {
            if (handle.objectSerialNumber == 0 && handle.zeroSerialRawObj != nullptr) {
                if (handle.objectIndex < 0 || !m_api.objArrayGetNum || !m_api.objArrayIndexToObj ||
                    !m_api.itemGetUObject)
                {
                    return nullptr;
                }
                if (handle.objectIndex >= m_api.objArrayGetNum()) return nullptr;
                void* item = m_api.objArrayIndexToObj(handle.objectIndex);
                if (!item) return nullptr;
                if (m_api.itemIsUnreachable && m_api.itemIsUnreachable(item)) return nullptr;
                void* obj = m_api.itemGetUObject(item);
                if (obj != handle.zeroSerialRawObj) return nullptr;
                if (m_api.isUnreachable && m_api.isUnreachable(obj)) return nullptr;
                if (!handle.zeroSerialFullName.empty() && m_api.CallGetFullName(obj) != handle.zeroSerialFullName) {
                    return nullptr;
                }
                return obj;
            }
            if (!m_api.fweakObjPtrGet) return nullptr;
            abi::FWeakObjectPtrAbi raw{};
            raw.objectIndex        = handle.objectIndex;
            raw.objectSerialNumber = handle.objectSerialNumber;
            void* obj = m_api.fweakObjPtrGet(&raw);
            return obj;
        } catch (...) {
            return nullptr;
        }
    }

    void* GetWorldOf(void* obj) override {
        if (!IsValidObject(obj) || !m_api.getWorld) return nullptr;
        ScopedReflectionGuard g;
        try {
            void* w = m_api.getWorld(obj);
            return IsValidObject(w) ? w : nullptr;
        } catch (...) {
            return nullptr;
        }
    }

    std::wstring GetFullName(void* obj) override {
        if (!IsValidObject(obj)) return L"";
        ScopedReflectionGuard g;
        return m_api.CallGetFullName(obj);
    }

    void* FindGameEngine() override {
        if (!m_api.findFirstOfW) return nullptr;
        ScopedReflectionGuard g;
        try {
            void* ge = m_api.findFirstOfW(L"GameEngine");
            return IsValidObject(ge) ? ge : nullptr;
        } catch (...) {
            return nullptr;
        }
    }

    std::vector<void*> FindNamedCandidates(const wchar_t* cls, std::vector<std::wstring>& names) override {
        names.clear();
        return FindAllNonDefaultByClass(cls, &names);
    }

    std::vector<void*> FindAllNonDefaultByClass(const wchar_t* className, std::vector<std::wstring>* names = nullptr) {
        std::vector<void*> out;
        if (!m_api.findAllOfW) return out;
        ScopedReflectionGuard g;
        try {
            std::vector<void*> raw;
            m_api.findAllOfW(className, raw);
            out.reserve(raw.size());
            if (names) names->reserve(raw.size());
            for (void* obj : raw) {
                if (!IsValidObject(obj)) continue;
                std::wstring fn = m_api.CallGetFullName(obj);
                if (fn.find(L"Default__") != std::wstring::npos) continue;
                out.push_back(obj);
                if (names) names->push_back(std::move(fn));
            }
        } catch (...) {
            if (names) names->clear();
            out.clear();
        }
        return out;
    }

    std::vector<void*> FindAllGameInstances() override       { return FindAllNonDefaultByClass(L"GameInstance"); }
    std::vector<void*> FindAllPlayerControllers() override   { return FindAllNonDefaultByClass(L"PlayerController"); }
    std::vector<void*> FindAllLevelSequenceActors() override { return FindAllNonDefaultByClass(L"LevelSequenceActor"); }
    std::vector<void*> FindAllMovieSceneSlomoTracks() override { return FindAllNonDefaultByClass(L"MovieSceneSlomoTrack"); }

    void* FindKismetSystemLibraryCdo() override {
        return StaticFind(L"/Script/Engine.Default__KismetSystemLibrary");
    }
    void* FindGameplayStaticsCdo() override {
        return StaticFind(L"/Script/Engine.Default__GameplayStatics");
    }
    void* FindGameUserSettingsCdo() override {
        return StaticFind(L"/Script/Engine.Default__GameUserSettings");
    }

    bool ReadEngineFixedFrameRate(void* ge, bool& outUseFixed, double& outFixedFps) override {
        if (!IsValidObject(ge)) return false;
        ScopedReflectionGuard g;
        bool useFixed = false;
        double fps = 0.0;
        if (!ReadBoolProperty(ge, L"bUseFixedFrameRate", useFixed)) return false;
        if (!ReadNumericProperty(ge, L"FixedFrameRate", fps)) return false;
        outUseFixed = useFixed;
        outFixedFps = fps;
        return true;
    }

    bool WriteEngineFixedFrameRate(void* ge, bool useFixed, double fixedFps) override {
        if (!IsValidObject(ge)) return false;
        ScopedReflectionGuard g;
        bool ok1 = WriteNumericProperty(ge, L"FixedFrameRate", fixedFps);
        bool ok2 = WriteBoolProperty(ge, L"bUseFixedFrameRate", useFixed);
        return ok1 && ok2;
    }

    std::optional<double> ReadCvarFloat(void* ksl, const std::wstring& name) override {
        if (!IsValidObject(ksl)) return std::nullopt;
        ScopedReflectionGuard g;
        double fVal = 0.0;
        if (InvokeScalarReturn(ksl, L"GetConsoleVariableFloatValue", { ParamValue::Str(name) }, fVal) && std::isfinite(fVal)) {
            return fVal;
        }
        double iVal = 0.0;
        if (InvokeScalarReturn(ksl, L"GetConsoleVariableIntValue", { ParamValue::Str(name) }, iVal) && std::isfinite(iVal)) {
            return iVal;
        }
        return std::nullopt;
    }

    bool ReadCvarString(void* ksl, const std::wstring& name, std::string& outVal) override {
        outVal.clear();
        if (!IsValidObject(ksl)) return false;
        ScopedReflectionGuard g;
        std::wstring ws;
        if (!InvokeStringReturn(ksl, L"GetConsoleVariableStringValue", { ParamValue::Str(name) }, ws)) {
            return false;
        }
        outVal.reserve(ws.size());
        for (wchar_t ch : ws) {
            if (ch >= 0 && ch <= 0x7F) outVal.push_back(static_cast<char>(ch));
        }
        return true;
    }

    bool ExecuteConsoleCommand(void* ksl, void* worldCtx, const std::wstring& cmd, void* specificPc) override {
        if (!IsValidObject(ksl) || !IsValidObject(worldCtx)) return false;
        ScopedReflectionGuard g;
        return InvokeVoid(ksl, L"ExecuteConsoleCommand", {
            ParamValue::Obj(worldCtx),
            ParamValue::Str(cmd),
            ParamValue::Obj(specificPc)
        });
    }

    std::optional<int64_t> GetEngineFrameCount(void* ksl) override {
        if (!IsValidObject(ksl)) return std::nullopt;
        ScopedReflectionGuard g;
        double v = 0.0;
        if (InvokeScalarReturn(ksl, L"GetFrameCount", {}, v) && std::isfinite(v)) {
            return static_cast<int64_t>(std::llround(v));
        }
        return std::nullopt;
    }

    void* GetPlayerController0(void* gps, void* worldCtx) override {
        if (!IsValidObject(gps) || !IsValidObject(worldCtx)) return nullptr;
        ScopedReflectionGuard g;
        void* pc = nullptr;
        if (InvokeObjectReturn(gps, L"GetPlayerController", { ParamValue::Obj(worldCtx), ParamValue::I64(0) }, pc)) {
            return IsValidObject(pc) ? pc : nullptr;
        }
        return nullptr;
    }

    void* GetLocalPlayer0Controller(void* gameInstance) override {
        if (!IsValidObject(gameInstance) || !m_api.getPropByName || !m_api.farrayGetInnerRef ||
            !m_api.getPropSize || !m_api.getValPtrByName)
        {
            return nullptr;
        }
        ScopedReflectionGuard g;
        // Read `LocalPlayers` via reflected FArrayProperty + FObjectPropertyBase::GetObjectPropertyValue
        // so both UE4 `UObject*` and UE5 `TObjectPtr<ULocalPlayer>` are handled cleanly without raw casts!
        void* innerProp = nullptr;
        struct RawTArrayHeader {
            uint8_t* data;
            int32_t  num;
            int32_t  max;
        };
        const RawTArrayHeader* arrHdr = nullptr;
        try {
            void* arrProp = m_api.getPropByName(gameInstance, L"LocalPlayers");
            if (!arrProp) return nullptr;
            void** innerPtr = m_api.farrayGetInnerRef(arrProp);
            innerProp = innerPtr ? *innerPtr : nullptr;
            if (!innerProp) return nullptr;
            int32_t elemSize = m_api.getPropSize(innerProp);
            if (elemSize <= 0 || elemSize > 64) return nullptr;
            arrHdr = reinterpret_cast<const RawTArrayHeader*>(m_api.getValPtrByName(gameInstance, L"LocalPlayers"));
        } catch (...) {
            return nullptr;
        }
        if (!arrHdr || !arrHdr->data || arrHdr->num <= 0) return nullptr;

        void* lp0 = nullptr;
        if (!SafeGetObjectPropVal(innerProp, arrHdr->data, lp0) || !IsValidObject(lp0)) return nullptr;
        void* pc = ReadObjectProperty(lp0, L"PlayerController");
        return IsValidObject(pc) ? pc : nullptr;
    }

    bool HasGetWorldDeltaSeconds(void* gps) override {
        if (!IsValidObject(gps) || !m_api.getFuncByName) return false;
        ScopedReflectionGuard g;
        try {
            return m_api.getFuncByName(gps, L"GetWorldDeltaSeconds") != nullptr;
        } catch (...) {
            return false;
        }
    }

    std::optional<double> GetWorldDeltaSeconds(void* gps, void* worldCtx, bool& outMethodUnavailable) override {
        outMethodUnavailable = false;
        if (!IsValidObject(gps) || !IsValidObject(worldCtx)) {
            outMethodUnavailable = true;
            return std::nullopt;
        }
        ScopedReflectionGuard g;
        bool hasFunc = false;
        try {
            hasFunc = m_api.getFuncByName && (m_api.getFuncByName(gps, L"GetWorldDeltaSeconds") != nullptr);
        } catch (...) {
            hasFunc = false;
        }
        if (!hasFunc) {
            outMethodUnavailable = true;
            return std::nullopt;
        }
        double dt = 0.0;
        if (!InvokeScalarReturn(gps, L"GetWorldDeltaSeconds", { ParamValue::Obj(worldCtx) }, dt)) {
            return std::nullopt;
        }
        return dt;
    }

    bool HasGetGlobalTimeDilation(void* gps) override {
        if (!IsValidObject(gps) || !m_api.getFuncByName) return false;
        ScopedReflectionGuard g;
        try {
            return m_api.getFuncByName(gps, L"GetGlobalTimeDilation") != nullptr;
        } catch (...) {
            return false;
        }
    }

    std::optional<double> GetGlobalTimeDilation(void* gps, void* worldCtx) override {
        if (!IsValidObject(gps) || !IsValidObject(worldCtx)) return std::nullopt;
        ScopedReflectionGuard g;
        double d = 0.0;
        if (InvokeScalarReturn(gps, L"GetGlobalTimeDilation", { ParamValue::Obj(worldCtx) }, d) && std::isfinite(d)) {
            return d;
        }
        return std::nullopt;
    }

    bool SetGlobalTimeDilation(void* gps, void* worldCtx, double dilation) override {
        if (!IsValidObject(gps) || !IsValidObject(worldCtx)) return false;
        ScopedReflectionGuard g;
        return InvokeVoid(gps, L"SetGlobalTimeDilation", { ParamValue::Obj(worldCtx), ParamValue::F64(dilation) });
    }

    std::optional<double> GetWorldTimeSeconds(void* gps, void* worldCtx) override {
        if (!IsValidObject(gps) || !IsValidObject(worldCtx)) return std::nullopt;
        ScopedReflectionGuard g;
        for (const wchar_t* fnName : { L"GetRealTimeSeconds", L"GetUnpausedTimeSeconds", L"GetTimeSeconds" }) {
            double t = 0.0;
            if (InvokeScalarReturn(gps, fnName, { ParamValue::Obj(worldCtx) }, t) && std::isfinite(t)) {
                return t;
            }
        }
        return std::nullopt;
    }

    bool ReadOriginalResCmd(void* gusCdo, std::string& outResCmd) override {
        if (!IsValidObject(gusCdo)) return false;
        ScopedReflectionGuard g;
        void* gusInst = nullptr;
        if (!InvokeObjectReturn(gusCdo, L"GetGameUserSettings", {}, gusInst) || !IsValidObject(gusInst)) {
            return false;
        }
        int32_t resX = 0, resY = 0;
        if (!InvokeIntPointReturn(gusInst, L"GetScreenResolution", resX, resY) || resX <= 0 || resY <= 0) {
            return false;
        }
        double modeDbl = -1.0;
        if (!InvokeScalarReturn(gusInst, L"GetFullscreenMode", {}, modeDbl)) {
            return false;
        }
        int mode = static_cast<int>(std::llround(modeDbl));
        const char* suffix = nullptr;
        if (mode == 0) suffix = "f";
        else if (mode == 1) suffix = "wf";
        else if (mode == 2) suffix = "w";
        if (!suffix) return false;
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "r.SetRes %dx%d%s", resX, resY, suffix);
        outResCmd = buf;
        return true;
    }

    bool CaptureGusDisplayFields(void* settings, GusDisplaySnapshot& outSnap) {
        outSnap = GusDisplaySnapshot{};
        int32_t oldX = 0, oldY = 0;
        double oldMode = -1.0;
        if (!InvokeIntPointReturn(settings, L"GetScreenResolution", oldX, oldY) || oldX <= 0 || oldY <= 0 ||
            !InvokeScalarReturn(settings, L"GetFullscreenMode", {}, oldMode) ||
            !(oldMode == 0 || oldMode == 1 || oldMode == 2) ||
            !FindFunctionByName(settings, L"SetScreenResolution") ||
            !FindFunctionByName(settings, L"SetFullscreenMode"))
        {
            return false;
        }
        static constexpr const wchar_t* kFieldNames[GusDisplaySnapshot::kIntFieldCount] = {
            L"ResolutionSizeX", L"ResolutionSizeY", L"FullscreenMode",
            L"PreferredFullscreenMode", L"LastConfirmedFullscreenMode",
            L"LastUserConfirmedResolutionSizeX", L"LastUserConfirmedResolutionSizeY",
            L"DesiredScreenWidth", L"DesiredScreenHeight",
            L"LastUserConfirmedDesiredScreenWidth", L"LastUserConfirmedDesiredScreenHeight",
            L"WindowPosX", L"WindowPosY", L"LastConfirmedAudioQualityLevel",
        };
        for (size_t i = 0; i < GusDisplaySnapshot::kIntFieldCount; ++i) {
            outSnap.fields[i].name  = kFieldNames[i];
            outSnap.fields[i].saved = ReadInt32Property(settings, kFieldNames[i], outSnap.fields[i].value);
        }
        outSnap.haveHdr = ReadBoolProperty(settings, L"bUseHDRDisplayOutput", outSnap.hdr);
        double scale = 0.0, minScale = 0.0, maxScale = 0.0;
        const bool haveScale = InvokeGetResolutionScaleInfo(settings, scale, minScale, maxScale) && std::isfinite(scale);
        if (haveScale && !FindFunctionByName(settings, L"SetResolutionScaleValueEx")) return false;
        outSnap.valid     = true;
        outSnap.resX      = oldX;
        outSnap.resY      = oldY;
        outSnap.mode      = static_cast<int32_t>(oldMode);
        outSnap.haveScale = haveScale;
        outSnap.scale     = scale;
        outSnap.minScale  = minScale;
        outSnap.maxScale  = maxScale;
        return true;
    }

    static bool IsViewportResizedGusField(const wchar_t* name) {
        return name && (
            std::wcscmp(name, L"ResolutionSizeX") == 0 ||
            std::wcscmp(name, L"ResolutionSizeY") == 0 ||
            std::wcscmp(name, L"LastConfirmedFullscreenMode") == 0 ||
            std::wcscmp(name, L"LastUserConfirmedResolutionSizeX") == 0 ||
            std::wcscmp(name, L"LastUserConfirmedResolutionSizeY") == 0 ||
            std::wcscmp(name, L"DesiredScreenWidth") == 0 ||
            std::wcscmp(name, L"DesiredScreenHeight") == 0);
    }

    bool WriteGusDisplayFields(void* settings, const GusDisplaySnapshot& snap, bool forceSetters, bool viewportResizedOnly) {
        if (!IsValidObject(settings) || !snap.valid) return false;
        bool restored = true;
        int32_t curX = 0, curY = 0;
        const bool haveCurRes = !forceSetters && InvokeIntPointReturn(settings, L"GetScreenResolution", curX, curY);
        if (forceSetters || !haveCurRes || curX != snap.resX || curY != snap.resY) {
            restored &= InvokeIntPointVoid(settings, L"SetScreenResolution", snap.resX, snap.resY);
        }
        if (!viewportResizedOnly) {
            double curMode = -1.0;
            const bool haveCurMode = !forceSetters && InvokeScalarReturn(settings, L"GetFullscreenMode", {}, curMode);
            if (forceSetters || !haveCurMode || static_cast<int32_t>(std::llround(curMode)) != snap.mode) {
                restored &= InvokeVoid(settings, L"SetFullscreenMode", { ParamValue::I64(static_cast<int64_t>(snap.mode)) });
            }
        }
        if (!viewportResizedOnly && snap.haveScale) {
            double current = 0.0, curMin = 0.0, curMax = 0.0;
            if (!InvokeGetResolutionScaleInfo(settings, current, curMin, curMax) || current != snap.scale) {
                restored &= InvokeVoid(settings, L"SetResolutionScaleValueEx", { ParamValue::F64(snap.scale) });
                restored &= InvokeGetResolutionScaleInfo(settings, current, curMin, curMax) && current == snap.scale;
            }
        }
        for (const auto& f : snap.fields) {
            if (!f.saved || !f.name) continue;
            if (viewportResizedOnly && !IsViewportResizedGusField(f.name)) continue;
            int32_t curVal = 0;
            if (forceSetters || !ReadInt32Property(settings, f.name, curVal) || curVal != f.value) {
                restored &= WriteInt32Property(settings, f.name, f.value);
            }
        }
        if (!viewportResizedOnly && snap.haveHdr) {
            bool curHdr = false;
            if (forceSetters || !ReadBoolProperty(settings, L"bUseHDRDisplayOutput", curHdr) || curHdr != snap.hdr) {
                restored &= WriteBoolProperty(settings, L"bUseHDRDisplayOutput", snap.hdr);
            }
        }
        int32_t checkX = 0, checkY = 0;
        if (!InvokeIntPointReturn(settings, L"GetScreenResolution", checkX, checkY) ||
            checkX != snap.resX || checkY != snap.resY)
        {
            return false;
        }
        if (!viewportResizedOnly) {
            double checkMode = -1.0;
            if (!InvokeScalarReturn(settings, L"GetFullscreenMode", {}, checkMode) ||
                static_cast<int32_t>(std::llround(checkMode)) != snap.mode)
            {
                return false;
            }
        }
        return restored;
    }

    bool SnapshotGusDisplaySettings(void* gusCdo, GusDisplaySnapshot& outSnap) override {
        outSnap = GusDisplaySnapshot{};
        if (!IsValidObject(gusCdo)) return false;
        ScopedReflectionGuard g;
        void* settings = nullptr;
        if (!InvokeObjectReturn(gusCdo, L"GetGameUserSettings", {}, settings) || !IsValidObject(settings)) return false;
        return CaptureGusDisplayFields(settings, outSnap);
    }

    bool RestoreGusDisplaySettings(void* gusCdo, const GusDisplaySnapshot& snap) override {
        if (!IsValidObject(gusCdo) || !snap.valid) return false;
        ScopedReflectionGuard g;
        void* settings = nullptr;
        if (!InvokeObjectReturn(gusCdo, L"GetGameUserSettings", {}, settings) || !IsValidObject(settings)) return false;
        // Only undo fields mutated by `UGameEngine::OnViewportResized` (`SetScreenResolution` +
        // `ConfirmVideoMode` + `SetResolutionScaleValueEx` side effects); leave `FullscreenMode`,
        // `PreferredFullscreenMode`, HDR, and window position untouched outside `ApplyResolutionViaGus`.
        return WriteGusDisplayFields(settings, snap, false, true);
    }

    bool ApplyResolutionViaGus(void* gusCdo, const std::string& normalizedCmd) override {
        int32_t width = 0, height = 0, mode = -1;
        if (!IsValidObject(gusCdo) || !ParseNormalizedSetResCmd(normalizedCmd, width, height, mode)) return false;
        ScopedReflectionGuard g;
        void* settings = nullptr;
        if (!InvokeObjectReturn(gusCdo, L"GetGameUserSettings", {}, settings) || !IsValidObject(settings)) return false;

        // Live r.SetRes can differ from the user's pending menu selection.
        // Keep the latter intact on both the apply and rollback paths.
        if (!FindFunctionByName(settings, L"ApplyResolutionSettings")) return false;
        GusDisplaySnapshot saved{};
        if (!CaptureGusDisplayFields(settings, saved)) return false;

        const bool applied = SetAndApplyResolution(settings, width, height, mode);
        // Restore the menu cache even after a partial setter failure. A second
        // Apply would undo the live request. Never commit settings to disk.
        const bool restored = WriteGusDisplayFields(settings, saved, true, false);
        return applied && restored;
    }

    bool ReadGameUserSettingCvar(void* gusCdo, const std::string& cvarName, double& outVal) override {
        if (!IsValidObject(gusCdo)) return false;
        if (!EqualsIgnoreCaseAscii(cvarName, "r.VSync")) return false;
        ScopedReflectionGuard g;
        void* gusInst = nullptr;
        if (!InvokeObjectReturn(gusCdo, L"GetGameUserSettings", {}, gusInst) || !IsValidObject(gusInst)) {
            return false;
        }
        bool b = false;
        if (!InvokeBoolReturn(gusInst, L"IsVSyncEnabled", {}, b)) return false;
        outVal = b ? 1.0 : 0.0;
        return true;
    }

    bool WriteGameUserSettingCvar(
        void* ksl, void* worldCtx, void* activePc, void* gusCdo, const std::string& cvarName, double val) override
    {
        if (!IsValidObject(gusCdo) || !std::isfinite(val)) return false;
        if (!EqualsIgnoreCaseAscii(cvarName, "r.VSync")) return false;
        if (std::fabs(val) > 0.001 && std::fabs(val - 1.0) > 0.001) return false;
        ScopedReflectionGuard g;
        void* gusInst = nullptr;
        if (!InvokeObjectReturn(gusCdo, L"GetGameUserSettings", {}, gusInst) || !IsValidObject(gusInst)) {
            return false;
        }

        // Snapshot unrelated runtime & GameUserSettings state touched by UE 5.3 `ApplyNonResolutionSettings()`:
        //   1) `SetFrameRateLimitCVar` -> `t.MaxFPS`
        //   2) `Scalability::SetQualityLevels(ScalabilityQuality)` -> all 11 `sg.*` quality CVars
        //   3) Windows NVIDIA/AMD HDR branch -> `SetPreferredFullscreenMode(0)`, `SetFullscreenMode(0)`,
        //      `ApplyResolutionSettings(false)` (which also moves/re-centers windowed game HWND via `ResizeFrame`).
        double origGusFps = 0.0;
        const bool hasGusFps = InvokeScalarReturn(gusInst, L"GetFrameRateLimit", {}, origGusFps) && std::isfinite(origGusFps);
        const auto liveMaxFps = IsValidObject(ksl) ? ReadCvarFloat(ksl, L"t.MaxFPS") : std::nullopt;

        int32_t origGusResX = 0, origGusResY = 0;
        bool hasOrigGusRes = InvokeIntPointReturn(gusInst, L"GetScreenResolution", origGusResX, origGusResY) &&
                             origGusResX > 0 && origGusResY > 0;
        if (!hasOrigGusRes) {
            int32_t px = 0, py = 0;
            if (ReadInt32Property(gusInst, L"ResolutionSizeX", px) &&
                ReadInt32Property(gusInst, L"ResolutionSizeY", py) && px > 0 && py > 0)
            {
                origGusResX   = px;
                origGusResY   = py;
                hasOrigGusRes = true;
            }
        }
        double origGusFsMode = -1.0;
        const bool hasGusFsMode = InvokeScalarReturn(gusInst, L"GetFullscreenMode", {}, origGusFsMode) && std::isfinite(origGusFsMode);
        int32_t origPrefFsMode = 0;
        const bool hasPrefFsMode = ReadInt32Property(gusInst, L"PreferredFullscreenMode", origPrefFsMode);
        int32_t origLastConfFsMode = 0;
        const bool hasLastConfFsMode = ReadInt32Property(gusInst, L"LastConfirmedFullscreenMode", origLastConfFsMode);
        int32_t origLastConfResX = 0, origLastConfResY = 0;
        const bool hasLastConfResX = ReadInt32Property(gusInst, L"LastUserConfirmedResolutionSizeX", origLastConfResX);
        const bool hasLastConfResY = ReadInt32Property(gusInst, L"LastUserConfirmedResolutionSizeY", origLastConfResY);
        int32_t origLastConfAudioQ = 0;
        const bool hasLastConfAudioQ = ReadInt32Property(gusInst, L"LastConfirmedAudioQualityLevel", origLastConfAudioQ);
        int32_t origDesiredW = 0, origDesiredH = 0, origLastConfDesiredW = 0, origLastConfDesiredH = 0;
        const bool hasDesiredW = ReadInt32Property(gusInst, L"DesiredScreenWidth", origDesiredW);
        const bool hasDesiredH = ReadInt32Property(gusInst, L"DesiredScreenHeight", origDesiredH);
        const bool hasLastConfDesiredW = ReadInt32Property(gusInst, L"LastUserConfirmedDesiredScreenWidth", origLastConfDesiredW);
        const bool hasLastConfDesiredH = ReadInt32Property(gusInst, L"LastUserConfirmedDesiredScreenHeight", origLastConfDesiredH);
        int32_t origWinPosX = 0, origWinPosY = 0;
        const bool hasWinPosX = ReadInt32Property(gusInst, L"WindowPosX", origWinPosX);
        const bool hasWinPosY = ReadInt32Property(gusInst, L"WindowPosY", origWinPosY);
        const auto origLiveFsModeCvar = IsValidObject(ksl) ? ReadCvarFloat(ksl, L"r.FullScreenMode") : std::nullopt;

        std::string rawSetResBefore;
        std::string normSetResBefore;
        const bool hasSetResBefore =
            IsValidObject(ksl) &&
            ReadCvarString(ksl, L"r.SetRes", rawSetResBefore) &&
            NormalizeSetResSpec(rawSetResBefore, normSetResBefore);
        std::string fallbackGusResCmd;
        if (!hasSetResBefore && hasGusFsMode && hasOrigGusRes) {
            const int m = static_cast<int>(std::llround(origGusFsMode));
            const char* sfx = (m == 0) ? "f" : ((m == 1) ? "wf" : ((m == 2) ? "w" : nullptr));
            if (sfx) {
                char rbuf[64]{};
                std::snprintf(rbuf, sizeof(rbuf), "r.SetRes %dx%d%s", origGusResX, origGusResY, sfx);
                fallbackGusResCmd = rbuf;
            }
        }
        const std::string effectiveBeforeResCmd = hasSetResBefore ? normSetResBefore : fallbackGusResCmd;
        int32_t targetW = 0, targetH = 0, targetMode = -1;
        const bool hasTargetRes = ParseNormalizedSetResCmd(effectiveBeforeResCmd, targetW, targetH, targetMode);

        HWND gameHwnd = nullptr;
        RECT origWndRect{};
        bool hasOrigWndRect = false;
        bool wasZoomedWnd   = false;
        if (hasTargetRes) {
            gameHwnd = CaptureManager::Instance().QueryTargetGameWindow();
            if (targetMode == 2 && gameHwnd && IsWindow(gameHwnd) && !IsIconic(gameHwnd)) {
                wasZoomedWnd = (IsZoomed(gameHwnd) != FALSE);
                if (!wasZoomedWnd) {
                    hasOrigWndRect = (GetWindowRect(gameHwnd, &origWndRect) != FALSE);
                }
            }
        }

        // Pre-sync all 11 `Scalability::FQualityLevels` fields on `gusInst` to live `sg.*` CVars so
        // `Scalability::SetQualityLevels(ScalabilityQuality)` sees `GetQualityLevels() == ClampedLevels`
        // and becomes a no-op (preserving both live `sg.*` values and their `ECVF_SetByScalability` priority).
        struct ScalabilityGroupBinding {
            const wchar_t* cvar;
            const wchar_t* getter;
            const wchar_t* setter;
        };
        static constexpr ScalabilityGroupBinding kScalabilityGroups[10] = {
            { L"sg.ViewDistanceQuality",       L"GetViewDistanceQuality",       L"SetViewDistanceQuality" },
            { L"sg.AntiAliasingQuality",       L"GetAntiAliasingQuality",       L"SetAntiAliasingQuality" },
            { L"sg.ShadowQuality",             L"GetShadowQuality",             L"SetShadowQuality" },
            { L"sg.GlobalIlluminationQuality", L"GetGlobalIlluminationQuality", L"SetGlobalIlluminationQuality" },
            { L"sg.ReflectionQuality",         L"GetReflectionQuality",         L"SetReflectionQuality" },
            { L"sg.PostProcessQuality",        L"GetPostProcessingQuality",     L"SetPostProcessingQuality" },
            { L"sg.TextureQuality",            L"GetTextureQuality",            L"SetTextureQuality" },
            { L"sg.EffectsQuality",            L"GetVisualEffectQuality",       L"SetVisualEffectQuality" },
            { L"sg.FoliageQuality",            L"GetFoliageQuality",            L"SetFoliageQuality" },
            { L"sg.ShadingQuality",            L"GetShadingQuality",            L"SetShadingQuality" },
        };
        struct SavedScalabilityInt {
            const wchar_t* setter = nullptr;
            int64_t        orig   = 0;
        };
        std::vector<SavedScalabilityInt> syncedScalabilityInts;
        double origResScaleVal = 0.0;
        bool   syncedResScale  = false;
        if (IsValidObject(ksl)) {
            double minScale = 0.0, maxScale = 100.0;
            if (InvokeGetResolutionScaleInfo(gusInst, origResScaleVal, minScale, maxScale) &&
                std::isfinite(origResScaleVal))
            {
                auto liveResQ = ReadCvarFloat(ksl, L"sg.ResolutionQuality");
                if (liveResQ.has_value() && std::isfinite(*liveResQ) &&
                    *liveResQ >= minScale - 0.001 && *liveResQ <= maxScale + 0.001 &&
                    std::fabs(*liveResQ - origResScaleVal) > 0.001)
                {
                    if (InvokeVoid(gusInst, L"SetResolutionScaleValueEx", { ParamValue::F64(*liveResQ) })) {
                        syncedResScale = true;
                    }
                }
            }
            syncedScalabilityInts.reserve(10);
            for (const auto& grp : kScalabilityGroups) {
                double origQ = 0.0;
                auto liveQ = ReadCvarFloat(ksl, grp.cvar);
                if (liveQ.has_value() && std::isfinite(*liveQ) &&
                    InvokeScalarReturn(gusInst, grp.getter, {}, origQ) && std::isfinite(origQ))
                {
                    const int64_t origInt = static_cast<int64_t>(std::llround(origQ));
                    const int64_t liveInt = static_cast<int64_t>(std::llround(*liveQ));
                    if (liveInt != origInt && InvokeVoid(gusInst, grp.setter, { ParamValue::I64(liveInt) })) {
                        syncedScalabilityInts.push_back({ grp.setter, origInt });
                    }
                }
            }
        }

        // Temporarily align `FrameRateLimit` with live `t.MaxFPS` so `ApplyNonResolutionSettings()` does not clobber
        // a temporary runtime `t.MaxFPS` console cap with the saved menu limit!
        const bool syncedTempFps =
            hasGusFps && liveMaxFps.has_value() && *liveMaxFps >= 0.0 &&
            (std::fabs(origGusFps - *liveMaxFps) > 0.001) &&
            InvokeVoid(gusInst, L"SetFrameRateLimit", { ParamValue::F64(*liveMaxFps) });

        auto restorePreSyncedInMemory = [&]() {
            if (syncedTempFps) {
                InvokeVoid(gusInst, L"SetFrameRateLimit", { ParamValue::F64(origGusFps) });
            }
            for (const auto& s : syncedScalabilityInts) {
                InvokeVoid(gusInst, s.setter, { ParamValue::I64(s.orig) });
            }
            if (syncedResScale) {
                InvokeVoid(gusInst, L"SetResolutionScaleValueEx", { ParamValue::F64(origResScaleVal) });
            }
            if (hasDesiredW)         WriteInt32Property(gusInst, L"DesiredScreenWidth", origDesiredW);
            if (hasDesiredH)         WriteInt32Property(gusInst, L"DesiredScreenHeight", origDesiredH);
            if (hasLastConfDesiredW) WriteInt32Property(gusInst, L"LastUserConfirmedDesiredScreenWidth", origLastConfDesiredW);
            if (hasLastConfDesiredH) WriteInt32Property(gusInst, L"LastUserConfirmedDesiredScreenHeight", origLastConfDesiredH);
            if (hasLastConfAudioQ)   WriteInt32Property(gusInst, L"LastConfirmedAudioQualityLevel", origLastConfAudioQ);
        };

        if (!InvokeVoid(gusInst, L"SetVSyncEnabled", { ParamValue::Bool(std::fabs(val) > 0.5) })) {
            restorePreSyncedInMemory();
            return false;
        }
        const bool ok = InvokeVoid(gusInst, L"ApplyNonResolutionSettings", {});

        // Restore saved menu `FrameRateLimit` & `ScalabilityQuality` in memory (without re-running `ApplyNonResolutionSettings`)
        // and verify `t.MaxFPS` was not altered by any custom `GetEffectiveFrameRateLimit()` override.
        restorePreSyncedInMemory();
        if (liveMaxFps.has_value() && IsValidObject(ksl) && IsValidObject(worldCtx)) {
            auto afterMaxFps = ReadCvarFloat(ksl, L"t.MaxFPS");
            if (afterMaxFps.has_value() && std::fabs(*afterMaxFps - *liveMaxFps) > 0.001) {
                char fbuf[64]{};
                std::snprintf(fbuf, sizeof(fbuf), "t.MaxFPS %.6g", *liveMaxFps);
                ExecuteConsoleCommand(ksl, worldCtx, AsciiToWide(fbuf), activePc);
            }
        }

        // Detect whether UE 5.3's Windows NVIDIA/AMD HDR branch inside `ApplyNonResolutionSettings()`
        // switched the display mode / resolution.
        bool fsModeChanged = false;
        if (hasGusFsMode) {
            double afterFsMode = -1.0;
            if (InvokeScalarReturn(gusInst, L"GetFullscreenMode", {}, afterFsMode) &&
                std::llround(afterFsMode) != std::llround(origGusFsMode))
            {
                fsModeChanged = true;
            }
        }
        bool setResChanged = false;
        if (hasSetResBefore && IsValidObject(ksl)) {
            std::string rawSetResAfter;
            std::string normSetResAfter;
            if (!ReadCvarString(ksl, L"r.SetRes", rawSetResAfter) ||
                !NormalizeSetResSpec(rawSetResAfter, normSetResAfter) ||
                !EqualsIgnoreCaseAscii(normSetResBefore, normSetResAfter))
            {
                setResChanged = true;
            }
        }

        auto restoreGusMenuFieldsInMemory = [&]() {
            if (hasOrigGusRes) {
                InvokeIntPointVoid(gusInst, L"SetScreenResolution", origGusResX, origGusResY);
                WriteInt32Property(gusInst, L"ResolutionSizeX", origGusResX);
                WriteInt32Property(gusInst, L"ResolutionSizeY", origGusResY);
            }
            if (hasGusFsMode) {
                InvokeVoid(gusInst, L"SetFullscreenMode", { ParamValue::I64(static_cast<int64_t>(std::llround(origGusFsMode))) });
            }
            if (hasPrefFsMode)     WriteInt32Property(gusInst, L"PreferredFullscreenMode", origPrefFsMode);
            if (hasLastConfFsMode) WriteInt32Property(gusInst, L"LastConfirmedFullscreenMode", origLastConfFsMode);
            if (hasLastConfResX)   WriteInt32Property(gusInst, L"LastUserConfirmedResolutionSizeX", origLastConfResX);
            if (hasLastConfResY)   WriteInt32Property(gusInst, L"LastUserConfirmedResolutionSizeY", origLastConfResY);
            if (hasWinPosX)        WriteInt32Property(gusInst, L"WindowPosX", origWinPosX);
            if (hasWinPosY)        WriteInt32Property(gusInst, L"WindowPosY", origWinPosY);
        };

        auto emitSyncWmMove = [](HWND hwnd) {
            if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) return;
            POINT clientOrigin{ 0, 0 };
            if (ClientToScreen(hwnd, &clientOrigin)) {
                const LPARAM lp = static_cast<LPARAM>(
                    (static_cast<uint32_t>(static_cast<uint16_t>(static_cast<int16_t>(clientOrigin.x)))) |
                    (static_cast<uint32_t>(static_cast<uint16_t>(static_cast<int16_t>(clientOrigin.y))) << 16));
                SendMessageW(hwnd, WM_MOVE, 0, lp);
            }
        };

        auto applySyncResolutionViaGus = [&](int32_t resW, int32_t resH, int32_t mode) -> bool {
            // Some older hosts expose the dimensions only as writable properties.
            return SetAndApplyResolution(gusInst, resW, resH, mode, true);
        };

        auto ensureLiveSetResMatches = [&](bool appliedSyncRes) {
            bool needConsoleResFallback = !appliedSyncRes;
            if (!needConsoleResFallback && IsValidObject(ksl)) {
                std::string rawCheck, normCheck;
                if (!ReadCvarString(ksl, L"r.SetRes", rawCheck) ||
                    !NormalizeSetResSpec(rawCheck, normCheck) ||
                    !EqualsIgnoreCaseAscii(effectiveBeforeResCmd, normCheck))
                {
                    needConsoleResFallback = true;
                }
            }
            if (needConsoleResFallback && IsValidObject(ksl) && IsValidObject(worldCtx)) {
                ExecuteConsoleCommand(ksl, worldCtx, AsciiToWide(effectiveBeforeResCmd), activePc);
            }
        };

        auto restoreLiveFullScreenModeOneIfNeeded = [&]() {
            if (!IsValidObject(ksl)) return;
            auto afterFsCvar = ReadCvarFloat(ksl, L"r.FullScreenMode");
            if (afterFsCvar.has_value() && std::isfinite(*afterFsCvar) && std::llround(*afterFsCvar) != 1) {
                applySyncResolutionViaGus(targetW, targetH, 1);
            }
        };

        if ((fsModeChanged || setResChanged) && hasTargetRes) {
            const int64_t origFsCvarInt =
                (origLiveFsModeCvar.has_value() && std::isfinite(*origLiveFsModeCvar))
                    ? static_cast<int64_t>(std::llround(*origLiveFsModeCvar))
                    : -1;

            if (targetMode == 1) {
                // Case A (Borderless `wf`):
                // - When `r.FullScreenMode == 0`, calling `ApplyResolutionSettings(false)` with mode `1` would
                //   call `SetPreferredFullscreenMode(1)` and clobber live `r.FullScreenMode` to `1`.
                //   Restore `gusInst` menu fields first, then restore `r.SetRes WxHwf` via `ExecuteConsoleCommand`
                //   (which leaves `r.FullScreenMode` at `0` and uses `SetWithCurrentPriority` in `RequestResolutionChange`).
                // - When `r.FullScreenMode == 1` (or unknown), `ApplyResolutionSettings(false)` with mode `1`
                //   synchronously restores both `WxHwf` and `r.FullScreenMode = 1` at `ECVF_SetByGameSetting`.
                if (origFsCvarInt == 0) {
                    restoreGusMenuFieldsInMemory();
                    if (IsValidObject(ksl) && IsValidObject(worldCtx)) {
                        ExecuteConsoleCommand(ksl, worldCtx, AsciiToWide(effectiveBeforeResCmd), activePc);
                    }
                } else {
                    const bool appliedSync = applySyncResolutionViaGus(targetW, targetH, 1);
                    ensureLiveSetResMatches(appliedSync);
                    restoreGusMenuFieldsInMemory();
                    if (gameHwnd && IsWindow(gameHwnd) && !IsIconic(gameHwnd)) {
                        emitSyncWmMove(gameHwnd);
                        if (hasWinPosX) WriteInt32Property(gusInst, L"WindowPosX", origWinPosX);
                        if (hasWinPosY) WriteInt32Property(gusInst, L"WindowPosY", origWinPosY);
                    }
                }
            } else if (targetMode == 2) {
                // Case B (Windowed `w`):
                // `ApplyResolutionSettings(false)` with mode `2` (`EWindowMode::Windowed`) synchronously executes
                // `ResizeFrame` without touching `SetPreferredFullscreenMode` / `r.FullScreenMode`.
                if (origFsCvarInt == 1) {
                    restoreLiveFullScreenModeOneIfNeeded();
                }
                const bool appliedSync = applySyncResolutionViaGus(targetW, targetH, 2);
                ensureLiveSetResMatches(appliedSync);

                // Restore all cached `UGameUserSettings` menu fields BEFORE moving the window so any
                // `-SAVEWINPOS=1` `OnGameWindowMoved() -> SaveConfig()` persists the original menu settings!
                restoreGusMenuFieldsInMemory();

                if (hasOrigWndRect && gameHwnd && IsWindow(gameHwnd) && !IsIconic(gameHwnd)) {
                    RECT curRect{};
                    const bool alreadyAtOrigPos =
                        (GetWindowRect(gameHwnd, &curRect) != FALSE) &&
                        (curRect.left == origWndRect.left && curRect.top == origWndRect.top);
                    if (!alreadyAtOrigPos) {
                        SetWindowPos(
                            gameHwnd,
                            nullptr,
                            origWndRect.left,
                            origWndRect.top,
                            0,
                            0,
                            SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
                    } else {
                        emitSyncWmMove(gameHwnd);
                    }
                } else if (wasZoomedWnd && gameHwnd && IsWindow(gameHwnd)) {
                    ShowWindow(gameHwnd, SW_SHOWMAXIMIZED);
                    emitSyncWmMove(gameHwnd);
                }
            } else {
                // Case C (Exclusive Fullscreen `f`)
                if (origFsCvarInt == 1) {
                    restoreLiveFullScreenModeOneIfNeeded();
                    restoreGusMenuFieldsInMemory();
                    if (IsValidObject(ksl) && IsValidObject(worldCtx)) {
                        ExecuteConsoleCommand(ksl, worldCtx, AsciiToWide(effectiveBeforeResCmd), activePc);
                    }
                } else {
                    const bool appliedSync = applySyncResolutionViaGus(targetW, targetH, 0);
                    ensureLiveSetResMatches(appliedSync);
                    restoreGusMenuFieldsInMemory();
                }
            }
        } else {
            restoreGusMenuFieldsInMemory();
        }
        return ok;
    }

    void* GetPlayerHud(void* pc) override {
        if (!IsValidObject(pc)) return nullptr;
        ScopedReflectionGuard g;
        void* hud = nullptr;
        if (InvokeObjectReturn(pc, L"GetHUD", {}, hud) && IsValidObject(hud)) return hud;
        hud = ReadObjectProperty(pc, L"MyHUD");
        return IsValidObject(hud) ? hud : nullptr;
    }

    bool ReadHudShowFlag(void* hud, bool& outShowHud) override {
        if (!IsValidObject(hud)) return false;
        ScopedReflectionGuard g;
        return ReadBoolProperty(hud, L"bShowHUD", outShowHud);
    }

    bool WriteHudShowFlag(void* hud, bool showHud) override {
        if (!IsValidObject(hud)) return false;
        ScopedReflectionGuard g;
        return WriteBoolProperty(hud, L"bShowHUD", showHud);
    }

    bool CheckCameraFadeNotActive(void* pc, bool& outCameraMgrPresent, bool& outFadingActive) override {
        outCameraMgrPresent = false;
        outFadingActive     = false;
        if (!IsValidObject(pc)) return false;
        ScopedReflectionGuard g;
        void* cam = ReadObjectProperty(pc, L"PlayerCameraManager");
        if (!IsValidObject(cam)) return false;
        outCameraMgrPresent = true;
        bool fading = false;
        if (ReadBoolProperty(cam, L"bEnableFading", fading)) {
            outFadingActive = fading;
            return true;
        }
        // Fallback when `bEnableFading` lacks UPROPERTY reflection but another numeric fade
        // property is exposed by the build; never fabricate state if none are reflected.
        bool hasNumericFade = false;
        bool numericActive  = false;
        double fadeAmount = 0.0;
        if (ReadNumericProperty(cam, L"FadeAmount", fadeAmount)) {
            hasNumericFade = true;
            if (fadeAmount > 1e-4) numericActive = true;
        }
        double fadeTimeRem = 0.0;
        if (ReadNumericProperty(cam, L"FadeTimeRemaining", fadeTimeRem)) {
            hasNumericFade = true;
            if (fadeTimeRem > 1e-4) numericActive = true;
        }
        if (!hasNumericFade) return false;
        outFadingActive = numericActive;
        return true;
    }

    bool HasStopCameraFadeFunction(void* pc) override {
        if (!IsValidObject(pc)) return false;
        ScopedReflectionGuard g;
        void* cam = ReadObjectProperty(pc, L"PlayerCameraManager");
        if (!IsValidObject(cam) || !m_api.getFuncByName) return false;
        try {
            return m_api.getFuncByName(cam, L"StopCameraFade") != nullptr;
        } catch (...) {
            return false;
        }
    }

    bool ForceClearCameraFade(void* pc, CameraFadeSnapshot& outSnap) override {
        outSnap = CameraFadeSnapshot{};
        if (!IsValidObject(pc)) return false;
        ScopedReflectionGuard g;
        void* cam = ReadObjectProperty(pc, L"PlayerCameraManager");
        if (!IsValidObject(cam)) return false;

        outSnap.cameraManager   = MakeWeak(cam);
        outSnap.hasEnableFading = ReadBoolProperty(cam, L"bEnableFading", outSnap.bEnableFading);
        outSnap.hasFadeAmount   = ReadNumericProperty(cam, L"FadeAmount", outSnap.fadeAmount);
        outSnap.hasFadeTimeRem  = ReadNumericProperty(cam, L"FadeTimeRemaining", outSnap.fadeTimeRemaining);
        outSnap.hasHoldFade     = ReadBoolProperty(cam, L"bHoldFadeWhenFinished", outSnap.bHoldFade);
        outSnap.hadState        = (outSnap.hasEnableFading && outSnap.bEnableFading) ||
            (outSnap.hasFadeAmount && outSnap.fadeAmount > 0.0) ||
            (outSnap.hasFadeTimeRem && outSnap.fadeTimeRemaining > 0.0) ||
            (outSnap.hasHoldFade && outSnap.bHoldFade);

        const bool invokedStop = InvokeVoid(cam, L"StopCameraFade", {});
        outSnap.invokedStopCameraFade = invokedStop;

        auto ensureZeroNum = [&](const wchar_t* propName) -> bool {
            double v = 0.0;
            if (!ReadNumericProperty(cam, propName, v)) return false;
            if (v > 0.0) {
                if (!WriteNumericProperty(cam, propName, 0.0)) return false;
                if (!ReadNumericProperty(cam, propName, v) || v > 0.0) return false;
            }
            return true;
        };
        auto ensureFalseBool = [&](const wchar_t* propName) -> bool {
            bool b = false;
            if (!ReadBoolProperty(cam, propName, b)) return false;
            if (b) {
                if (!WriteBoolProperty(cam, propName, false)) return false;
                if (!ReadBoolProperty(cam, propName, b) || b) return false;
            }
            return true;
        };

        bool propsOk = true;
        if (outSnap.hasEnableFading) {
            bool nowEnable = false;
            if (!ReadBoolProperty(cam, L"bEnableFading", nowEnable)) {
                propsOk = false;
            } else if (!invokedStop || nowEnable) {
                propsOk &= WriteBoolProperty(cam, L"bEnableFading", false);
                if (outSnap.hasHoldFade)    propsOk &= WriteBoolProperty(cam, L"bHoldFadeWhenFinished", false);
                if (outSnap.hasFadeAmount)  propsOk &= WriteNumericProperty(cam, L"FadeAmount", 0.0);
                if (outSnap.hasFadeTimeRem) propsOk &= WriteNumericProperty(cam, L"FadeTimeRemaining", 0.0);
            }
            if (outSnap.hasFadeAmount)  propsOk &= ensureZeroNum(L"FadeAmount");
            if (outSnap.hasFadeTimeRem) propsOk &= ensureZeroNum(L"FadeTimeRemaining");
            if (outSnap.hasHoldFade)    propsOk &= ensureFalseBool(L"bHoldFadeWhenFinished");
            propsOk &= ensureFalseBool(L"bEnableFading");
        } else {
            if (outSnap.hasFadeAmount)  propsOk &= ensureZeroNum(L"FadeAmount");
            if (outSnap.hasFadeTimeRem) propsOk &= ensureZeroNum(L"FadeTimeRemaining");
            if (outSnap.hasHoldFade)    propsOk &= ensureFalseBool(L"bHoldFadeWhenFinished");
            if (!invokedStop) propsOk = false;
        }

        if (!propsOk) {
            if (RestoreCameraFade(outSnap)) {
                outSnap = CameraFadeSnapshot{};
            }
            return false;
        }
        return true;
    }

    bool RestoreCameraFade(const CameraFadeSnapshot& snap) override {
        if (!snap.hadState) return true;
        ScopedReflectionGuard g;
        void* cam = ResolveWeak(snap.cameraManager);
        if (!IsValidObject(cam)) return true;
        bool ok = true;
        if (snap.hasFadeAmount)   ok &= WriteNumericProperty(cam, L"FadeAmount", snap.fadeAmount);
        if (snap.hasFadeTimeRem)  ok &= WriteNumericProperty(cam, L"FadeTimeRemaining", snap.fadeTimeRemaining);
        if (snap.hasHoldFade)     ok &= WriteBoolProperty(cam, L"bHoldFadeWhenFinished", snap.bHoldFade);
        if (snap.hasEnableFading) ok &= WriteBoolProperty(cam, L"bEnableFading", snap.bEnableFading);
        return ok;
    }

    void* GetSequencePlayer(void* levelSeqActor) override {
        if (!IsValidObject(levelSeqActor)) return nullptr;
        ScopedReflectionGuard g;
        void* sp = ReadObjectProperty(levelSeqActor, L"SequencePlayer");
        return IsValidObject(sp) ? sp : nullptr;
    }

    bool ReadCameraCutsDisabled(void* seqPlayer, bool& outDisabled) override {
        if (!IsValidObject(seqPlayer)) return false;
        ScopedReflectionGuard g;
        if (InvokeBoolReturn(seqPlayer, L"GetDisableCameraCuts", {}, outDisabled)) {
            return true;
        }
        return InvokeBoolReturn(seqPlayer, L"IsCameraCutsDisabled", {}, outDisabled);
    }

    bool WriteCameraCutsDisabled(void* seqPlayer, bool disabled) override {
        if (!IsValidObject(seqPlayer)) return false;
        ScopedReflectionGuard g;
        return InvokeVoid(seqPlayer, L"SetDisableCameraCuts", { ParamValue::Bool(disabled) });
    }

    // --- ICamSeqReflectionApi implementation (shared GameThread-only UE4SS reflection) ---

    std::wstring GetObjectName(void* obj) override {
        if (!IsValidObject(obj)) return L"";
        ScopedReflectionGuard g;
        return m_api.CallGetName(obj);
    }

    std::wstring GetObjectFullName(void* obj) override {
        return GetFullName(obj);
    }

    void* GetOuterObject(void* obj) override {
        if (!IsValidObject(obj) || !m_api.getOuterPrivateRef) return nullptr;
        ScopedReflectionGuard g;
        try {
            void** ref = m_api.getOuterPrivateRef(obj);
            return ref ? *ref : nullptr;
        } catch (...) {
            return nullptr;
        }
    }

    void* GetClassPrivate(void* obj) override {
        if (!IsValidObject(obj) || !m_api.getClassPrivateRef) return nullptr;
        ScopedReflectionGuard g;
        try {
            void** ref = m_api.getClassPrivateRef(obj);
            return ref ? *ref : nullptr;
        } catch (...) {
            return nullptr;
        }
    }

    std::vector<std::wstring> GetClassAndSuperNames(void* obj) override {
        std::vector<std::wstring> out;
        if (!IsValidObject(obj) || !m_api.getClassPrivateRef) return out;
        ScopedReflectionGuard g;
        try {
            void** clsRef = m_api.getClassPrivateRef(obj);
            void* cls = clsRef ? *clsRef : nullptr;
            for (int hop = 0; cls && hop < 32; ++hop) {
                std::wstring nm = m_api.CallGetName(cls);
                if (!nm.empty()) out.push_back(std::move(nm));
                if (!m_api.getSuperStructRef) break;
                void** superRef = m_api.getSuperStructRef(cls);
                void* nextCls = superRef ? *superRef : nullptr;
                if (nextCls == cls) break;
                cls = nextCls;
            }
        } catch (...) {
        }
        return out;
    }

    void* StaticFindObject(const wchar_t* fullPath) override {
        return StaticFind(fullPath);
    }

    void* FindFirstByClass(const wchar_t* shortClassName) override {
        if (!shortClassName || !m_api.findFirstOfW) return nullptr;
        ScopedReflectionGuard g;
        try {
            void* obj = m_api.findFirstOfW(shortClassName);
            return IsValidObject(obj) ? obj : nullptr;
        } catch (...) {
            return nullptr;
        }
    }

    std::vector<void*> FindAllByClass(const wchar_t* shortClassName) override {
        return shortClassName ? FindAllNonDefaultByClass(shortClassName) : std::vector<void*>{};
    }

    void* FindPlayerController0(void* world) override {
        if (world) {
            if (void* gps = FindGameplayStaticsCdo()) {
                if (void* pc = GetPlayerController0(gps, world)) return pc;
            }
        }
        for (void* gi : FindAllGameInstances()) {
            if (void* pc = GetLocalPlayer0Controller(gi)) return pc;
        }
        auto pcs = FindAllPlayerControllers();
        return pcs.empty() ? nullptr : pcs.front();
    }

    void* ResolveGameplayStaticsCdo() override {
        return FindGameplayStaticsCdo();
    }

    double ReadWorldDeltaSecondsSec(void* world, double fallbackSec) override {
        void* gps = FindGameplayStaticsCdo();
        bool unavail = false;
        if (gps && world) {
            auto dt = GetWorldDeltaSeconds(gps, world, unavail);
            if (!unavail && dt.has_value() && *dt > 0.0 && std::isfinite(*dt)) {
                return *dt;
            }
        }
        return fallbackSec;
    }

    void* FindFunctionByName(void* objOrClass, const wchar_t* fnName) override {
        if (!objOrClass || !fnName || !m_api.getFuncByName) return nullptr;
        ScopedReflectionGuard g;
        try {
            return m_api.getFuncByName(objOrClass, fnName);
        } catch (...) {
            return nullptr;
        }
    }

    bool InspectStructLayout(const wchar_t* scriptStructPath, RawStructInfo& outInfo) override {
        outInfo = RawStructInfo{};
        if (!scriptStructPath || !m_api.getFirstProperty || !m_api.ffieldGetNextRef) return false;
        void* st = StaticFind(scriptStructPath);
        if (!st) return false;
        ScopedReflectionGuard g;
        try {
            for (void* f = m_api.getFirstProperty(st); f != nullptr; ) {
                int32_t*  offPtr = m_api.getOffsetRef ? m_api.getOffsetRef(f) : nullptr;
                int32_t*  dimPtr = m_api.getArrayDimRef ? m_api.getArrayDimRef(f) : nullptr;
                uint64_t* flgPtr = m_api.getPropFlagsRef ? m_api.getPropFlagsRef(f) : nullptr;
                int32_t   sz     = m_api.getPropSize ? m_api.getPropSize(f) : 0;
                if (offPtr && *offPtr >= 0 && sz > 0) {
                    ReflFieldDesc desc{};
                    desc.name      = m_api.CallFieldGetName(f);
                    desc.className = m_api.CallFieldClassName(f);
                    desc.offset    = *offPtr;
                    desc.size      = sz;
                    desc.dim       = (dimPtr && *dimPtr > 0) ? *dimPtr : 1;
                    desc.flags     = flgPtr ? *flgPtr : 0;
                    desc.prop      = f;
                    outInfo.structSize = std::max(outInfo.structSize, desc.offset + desc.size);
                    outInfo.fields.push_back(std::move(desc));
                }
                void** nextPtr = m_api.ffieldGetNextRef(f);
                f = nextPtr ? *nextPtr : nullptr;
            }
            return !outInfo.fields.empty();
        } catch (...) {
            outInfo = RawStructInfo{};
            return false;
        }
    }

    bool InspectFunctionParams(void* uFn, uint16_t& outParmsSize, std::vector<ReflFieldDesc>& outParams) override {
        outParmsSize = 0;
        outParams.clear();
        if (!uFn || !m_api.getParmsSizeRef || !m_api.getFirstProperty || !m_api.ffieldGetNextRef) return false;
        ScopedReflectionGuard g;
        try {
            uint16_t* psz = m_api.getParmsSizeRef(uFn);
            if (!psz) return false;
            outParmsSize = *psz;
            for (void* f = m_api.getFirstProperty(uFn); f != nullptr; ) {
                uint64_t* flgPtr = m_api.getPropFlagsRef ? m_api.getPropFlagsRef(f) : nullptr;
                int32_t*  offPtr = m_api.getOffsetRef ? m_api.getOffsetRef(f) : nullptr;
                int32_t*  dimPtr = m_api.getArrayDimRef ? m_api.getArrayDimRef(f) : nullptr;
                int32_t   sz     = m_api.getPropSize ? m_api.getPropSize(f) : 0;
                if (flgPtr && (*flgPtr & kCpfParm) && offPtr && *offPtr >= 0 && sz > 0) {
                    ReflFieldDesc desc{};
                    desc.name      = m_api.CallFieldGetName(f);
                    desc.className = m_api.CallFieldClassName(f);
                    desc.offset    = *offPtr;
                    desc.size      = sz;
                    desc.dim       = (dimPtr && *dimPtr > 0) ? *dimPtr : 1;
                    desc.flags     = *flgPtr;
                    desc.prop      = f;
                    outParams.push_back(std::move(desc));
                }
                void** nextPtr = m_api.ffieldGetNextRef(f);
                f = nextPtr ? *nextPtr : nullptr;
            }
            return true;
        } catch (...) {
            outParmsSize = 0;
            outParams.clear();
            return false;
        }
    }

    bool FindPropertyDesc(void* obj, const wchar_t* propName, ReflFieldDesc& outDesc) override {
        outDesc = ReflFieldDesc{};
        if (!obj || !propName || !m_api.getPropByName) return false;
        ScopedReflectionGuard g;
        try {
            void* prop = m_api.getPropByName(obj, propName);
            if (!prop) return false;
            int32_t* offPtr = m_api.getOffsetRef ? m_api.getOffsetRef(prop) : nullptr;
            int32_t* dimPtr = m_api.getArrayDimRef ? m_api.getArrayDimRef(prop) : nullptr;
            uint64_t* flgPtr = m_api.getPropFlagsRef ? m_api.getPropFlagsRef(prop) : nullptr;
            int32_t sz = m_api.getPropSize ? m_api.getPropSize(prop) : 0;
            if (!offPtr || *offPtr < 0 || sz <= 0) return false;
            outDesc.name      = propName;
            outDesc.className = m_api.CallFieldClassName(prop);
            outDesc.offset    = *offPtr;
            outDesc.size      = sz;
            outDesc.dim       = (dimPtr && *dimPtr > 0) ? *dimPtr : 1;
            outDesc.flags     = flgPtr ? *flgPtr : 0;
            outDesc.prop      = prop;
            return true;
        } catch (...) {
            outDesc = ReflFieldDesc{};
            return false;
        }
    }

    bool ReadBoolFromContainer(void* boolProp, const void* containerBase, bool& outVal) override {
        if (!boolProp || !containerBase) return false;
        ScopedReflectionGuard g;
        return SafeReadBoolInContainer(boolProp, containerBase, outVal);
    }

    bool WriteBoolInContainer(void* boolProp, void* containerBase, bool val) override {
        if (!boolProp || !containerBase) return false;
        ScopedReflectionGuard g;
        return SafeWriteBoolInContainer(boolProp, containerBase, val);
    }

    void* ReadObjectFromAddr(void* objProp, const void* propAddr) override {
        if (!objProp || !propAddr) return nullptr;
        ScopedReflectionGuard g;
        void* outObj = nullptr;
        return SafeGetObjectPropVal(objProp, propAddr, outObj) ? outObj : nullptr;
    }

    bool WriteObjectAtAddr(void* objProp, void* propAddr, void* objVal) override {
        if (!objProp || !propAddr) return false;
        ScopedReflectionGuard g;
        return SafeSetObjectPropVal(objProp, propAddr, objVal, nullptr);
    }

    void* ReadObjectPropByName(void* obj, const wchar_t* propName) override {
        if (!IsValidObject(obj) || !propName) return nullptr;
        ScopedReflectionGuard g;
        return ReadObjectProperty(obj, propName);
    }

    bool WriteObjectPropByName(void* obj, const wchar_t* propName, void* val) override {
        if (!IsValidObject(obj) || !propName || !m_api.getPropByName) return false;
        ScopedReflectionGuard g;
        void* prop = nullptr;
        int32_t* offPtr = nullptr;
        try {
            prop = m_api.getPropByName(obj, propName);
            if (!prop) return false;
            offPtr = m_api.getOffsetRef ? m_api.getOffsetRef(prop) : nullptr;
        } catch (...) {
            return false;
        }
        if (!offPtr || *offPtr < 0) return false;
        return SafeSetObjectPropVal(prop, reinterpret_cast<uint8_t*>(obj) + *offPtr, val, obj);
    }

    bool ReadBoolPropByName(void* obj, const wchar_t* propName, bool& outVal) override {
        if (!IsValidObject(obj) || !propName) return false;
        ScopedReflectionGuard g;
        return ReadBoolProperty(obj, propName, outVal);
    }

    bool WriteBoolPropByName(void* obj, const wchar_t* propName, bool val) override {
        if (!IsValidObject(obj) || !propName) return false;
        ScopedReflectionGuard g;
        return WriteBoolProperty(obj, propName, val);
    }

    bool ReadFloatOrDoublePropByName(void* obj, const wchar_t* propName, double& outVal) override {
        if (!IsValidObject(obj) || !propName) return false;
        ScopedReflectionGuard g;
        return ReadNumericProperty(obj, propName, outVal);
    }

    bool WriteFloatOrDoublePropByName(void* obj, const wchar_t* propName, double val) override {
        if (!IsValidObject(obj) || !propName) return false;
        ScopedReflectionGuard g;
        return WriteNumericProperty(obj, propName, val);
    }

    bool ReadInt32PropByName(void* obj, const wchar_t* propName, int32_t& outVal) override {
        if (!IsValidObject(obj) || !propName || !m_api.getPropByName) return false;
        ScopedReflectionGuard g;
        try {
            void* prop = m_api.getPropByName(obj, propName);
            if (!prop) return false;
            int32_t* offPtr = m_api.getOffsetRef ? m_api.getOffsetRef(prop) : nullptr;
            int32_t sz = m_api.getPropSize ? m_api.getPropSize(prop) : 0;
            if (!offPtr || *offPtr < 0 || sz < 4) return false;
            std::memcpy(&outVal, reinterpret_cast<const uint8_t*>(obj) + *offPtr, sizeof(int32_t));
            return true;
        } catch (...) {
            return false;
        }
    }

    bool WriteInt32PropByName(void* obj, const wchar_t* propName, int32_t val) override {
        if (!IsValidObject(obj) || !propName || !m_api.getPropByName) return false;
        ScopedReflectionGuard g;
        try {
            void* prop = m_api.getPropByName(obj, propName);
            if (!prop) return false;
            int32_t* offPtr = m_api.getOffsetRef ? m_api.getOffsetRef(prop) : nullptr;
            int32_t sz = m_api.getPropSize ? m_api.getPropSize(prop) : 0;
            if (!offPtr || *offPtr < 0 || sz < 4) return false;
            std::memcpy(reinterpret_cast<uint8_t*>(obj) + *offPtr, &val, sizeof(int32_t));
            return true;
        } catch (...) {
            return false;
        }
    }

    bool WriteNameToBuffer(const wchar_t* name, void* dst, int32_t propSize) override {
        if (!name || !dst || propSize <= 0) return false;
        ScopedReflectionGuard g;
        void* kstr = StaticFind(L"/Script/Engine.Default__KismetStringLibrary");
        if (kstr) {
            std::vector<uint8_t> buf;
            BuiltParm ret{};
            bool hasRet = false;
            if (PrepareAndInvoke(kstr, L"Conv_StringToName", { ParamValue::Str(name) }, buf, ret, hasRet) &&
                hasRet && ret.size > 0 && static_cast<size_t>(ret.offset + ret.size) <= buf.size())
            {
                std::memset(dst, 0, static_cast<size_t>(propSize));
                std::memcpy(dst, buf.data() + ret.offset, static_cast<size_t>(std::min(propSize, ret.size)));
                return true;
            }
        }
        if (m_api.fnameCtorW) {
            try {
                alignas(8) uint8_t fnBuf[32]{};
                m_api.fnameCtorW(fnBuf, name, 1 /*FNAME_Add*/, nullptr);
                std::memset(dst, 0, static_cast<size_t>(propSize));
                std::memcpy(dst, fnBuf, static_cast<size_t>(std::min<int32_t>(propSize, 32)));
                return true;
            } catch (...) {
                return false;
            }
        }
        return false;
    }

    bool ReadNameFromBuffer(const void* src, int32_t propSize, std::wstring& outName) override {
        outName.clear();
        if (!src || propSize <= 0 || !m_api.fnameToStringSret) return false;
        ScopedReflectionGuard g;
        alignas(8) uint8_t fnBuf[32]{};
        std::memcpy(fnBuf, src, static_cast<size_t>(std::min<int32_t>(propSize, 32)));
        outName = m_api.CallFNameToString(fnBuf);
        return !outName.empty();
    }

    bool CallProcessEvent(void* obj, void* uFn, void* parms) override {
        if (!obj || !uFn || !m_api.processEvent) return false;
        ScopedReflectionGuard g;
        try {
            m_api.processEvent(obj, uFn, parms);
            return true;
        } catch (...) {
            return false;
        }
    }

    bool HasProcessEventPostHookSupport() const override {
        return m_api.regProcessEventPostId != nullptr;
    }

    // Version-abstracted GUObjectArray probe (`GetNumElements -> IndexToObject -> FUObjectItem::GetUObject`)
    // used for diagnostics/verification without ever assuming `sizeof(FUObjectItem)` or `Chunks` layout!
    int32_t CountLiveObjectsSafely(int32_t maxCheck = 64) {
        if (!m_api.objArrayGetNum || !m_api.objArrayIndexToObj || !m_api.itemGetUObject) return 0;
        ScopedReflectionGuard g;
        try {
            int32_t total = m_api.objArrayGetNum();
            int32_t lim = std::min(total, maxCheck);
            int32_t live = 0;
            for (int32_t i = 0; i < lim; ++i) {
                void* item = m_api.objArrayIndexToObj(i);
                if (!item) continue;
                if (m_api.itemIsUnreachable && m_api.itemIsUnreachable(item)) continue;
                if (m_api.itemGetUObject(item)) ++live;
            }
            return live;
        } catch (...) {
            return 0;
        }
    }

private:
    void* StaticFind(const wchar_t* fullPath) {
        if (!fullPath || !*fullPath || !m_api.staticFindSlow) return nullptr;
        const std::wstring_view key(fullPath);
        std::shared_ptr<const WeakObjectHandle> cached;
        {
            std::lock_guard lock(m_cacheMu);
            auto it = m_staticFindCache.find(key);
            if (it != m_staticFindCache.end()) cached = it->second;
        }
        // Pin the entry, including its zero-serial name, across reentrant host calls.
        if (cached) {
            void* resolved = ResolveWeakRef(*cached);
            if (resolved && IsValidObject(resolved)) return resolved;
        }
        ScopedReflectionGuard g;
        void* obj = nullptr;
        try {
            void* raw = m_api.staticFindSlow(nullptr, nullptr, fullPath, false);
            if (IsValidObject(raw)) {
                obj = raw;
            }
        } catch (...) {
            obj = nullptr;
        }
        if (obj) {
            WeakObjectHandle wh = MakeWeak(obj);
            if (!wh.IsNull() && ResolveWeakRef(wh) == obj) {
                auto entry = std::make_shared<const WeakObjectHandle>(std::move(wh));
                std::lock_guard lock(m_cacheMu);
                constexpr size_t kMaxStaticFindCacheEntries = 256;
                if (m_staticFindCache.size() >= kMaxStaticFindCacheEntries && !m_staticFindCache.contains(key)) {
                    m_staticFindCache.clear();
                }
                m_staticFindCache.insert_or_assign(std::wstring(key), std::move(entry));
                return obj;
            }
        }
        if (cached) {
            std::lock_guard lock(m_cacheMu);
            auto it = m_staticFindCache.find(key);
            if (it != m_staticFindCache.end() && it->second == cached) m_staticFindCache.erase(it);
        }
        return obj;
    }

    bool SafeReadBoolInContainer(void* boolProp, const void* containerBase, bool& outVal) const {
        if (!boolProp || !containerBase || !m_api.fboolGetInContainer) return false;
        try {
            outVal = m_api.fboolGetInContainer(boolProp, containerBase, 0);
            return true;
        } catch (...) {
            return false;
        }
    }

    bool SafeWriteBoolInContainer(void* boolProp, void* containerBase, bool val) const {
        if (!boolProp || !containerBase || !m_api.fboolSetInContainer) return false;
        try {
            m_api.fboolSetInContainer(boolProp, containerBase, val, 0);
            return true;
        } catch (...) {
            return false;
        }
    }

    bool SafeGetObjectPropVal(const void* objProp, const void* propAddr, void*& outObj) const {
        if (!objProp || !propAddr || !m_api.fobjGetPropVal) return false;
        try {
            outObj = m_api.fobjGetPropVal(objProp, propAddr);
            return true;
        } catch (...) {
            outObj = nullptr;
            return false;
        }
    }

    void* ResolveLiveProbeObjectFallback() {
        if (m_api.findFirstOfW) {
            for (const wchar_t* clsName : { L"GameEngine", L"PlayerController", L"World", L"Object" }) {
                try {
                    void* obj = m_api.findFirstOfW(clsName);
                    if (IsValidObject(obj)) return obj;
                } catch (...) {
                }
            }
        }
        if (m_api.objArrayGetNum && m_api.objArrayIndexToObj && m_api.itemGetUObject) {
            try {
                const int32_t total = m_api.objArrayGetNum();
                const int32_t lim   = std::min<int32_t>(total, 128);
                for (int32_t i = 0; i < lim; ++i) {
                    void* item = m_api.objArrayIndexToObj(i);
                    if (!item) continue;
                    if (m_api.itemIsUnreachable && m_api.itemIsUnreachable(item)) continue;
                    void* obj = m_api.itemGetUObject(item);
                    if (IsValidObject(obj)) return obj;
                }
            } catch (...) {
            }
        }
        return nullptr;
    }

    bool SafeSetObjectPropVal(void* objProp, void* propAddr, void* objVal, void* validProbeObj) {
        if (!objProp || !propAddr || !m_api.fobjSetPropVal) return false;
        try {
            m_api.fobjSetPropVal(objProp, propAddr, objVal);
            return true;
        } catch (...) {
        }

        // Strict self-verifying fallback for engines where UE4SS `FObjectPropertyBase::SetObjectPropertyValue` throws
        // (e.g. UE 5.5 + #201ceabf): probe BOTH `nullptr` and a genuine live `UObject*` on stack slots through
        // `GetObjectPropertyValue` before touching `propAddr`. Non-pointer layouts, encoded `TObjectPtr` handles,
        // or throwing getters fail closed cleanly with `propAddr` untouched.
        if (!m_api.fobjGetPropVal || !m_api.getPropSize) return false;
        const std::wstring clsName = m_api.CallFieldClassName(objProp);
        if (clsName != L"ObjectProperty" && clsName != L"ClassProperty" && clsName != L"ObjectPtrProperty") {
            return false;
        }
        int32_t propSz = 0;
        try {
            propSz = m_api.getPropSize(objProp);
        } catch (...) {
            return false;
        }
        if (propSz != static_cast<int32_t>(sizeof(void*))) return false;
        if (objVal && !IsValidObject(objVal)) return false;

        void* liveProbe = nullptr;
        if (objVal && IsValidObject(objVal)) {
            liveProbe = objVal;
        } else if (validProbeObj && IsValidObject(validProbeObj)) {
            liveProbe = validProbeObj;
        } else {
            liveProbe = ResolveLiveProbeObjectFallback();
        }
        if (!liveProbe) return false;

        void* probeNullSlot = nullptr;
        void* probeObjSlot  = liveProbe;
        void* readNull      = &probeObjSlot;
        void* readObj       = nullptr;
        if (!SafeGetObjectPropVal(objProp, &probeNullSlot, readNull)) return false;
        if (!SafeGetObjectPropVal(objProp, &probeObjSlot, readObj)) return false;
        if (readNull != nullptr || readObj != liveProbe) return false;

        std::memcpy(propAddr, &objVal, sizeof(void*));
        return true;
    }

    // Container-base FBoolProperty access (`P0-5`: ALWAYS passes container `obj`, never `GetValuePtr`!)
    bool ReadBoolProperty(void* obj, const wchar_t* propName, bool& outVal) {
        if (!obj || !propName || !m_api.getPropByName) return false;
        void* prop = nullptr;
        try {
            prop = m_api.getPropByName(obj, propName);
        } catch (...) {
            return false;
        }
        return SafeReadBoolInContainer(prop, obj, outVal);
    }

    bool WriteBoolProperty(void* obj, const wchar_t* propName, bool val) {
        if (!obj || !propName || !m_api.getPropByName) return false;
        void* prop = nullptr;
        try {
            prop = m_api.getPropByName(obj, propName);
        } catch (...) {
            return false;
        }
        return SafeWriteBoolInContainer(prop, obj, val);
    }

    void* ReadObjectProperty(void* obj, const wchar_t* propName) {
        if (!obj || !propName || !m_api.getPropByName || !m_api.getOffsetRef) return nullptr;
        void* prop = nullptr;
        int32_t* offPtr = nullptr;
        try {
            prop = m_api.getPropByName(obj, propName);
            if (!prop) return nullptr;
            offPtr = m_api.getOffsetRef(prop);
        } catch (...) {
            return nullptr;
        }
        if (!offPtr || *offPtr < 0) return nullptr;
        const uint8_t* fieldAddr = reinterpret_cast<const uint8_t*>(obj) + *offPtr;
        void* outObj = nullptr;
        return SafeGetObjectPropVal(prop, fieldAddr, outObj) ? outObj : nullptr;
    }

    bool ReadNumericProperty(void* obj, const wchar_t* propName, double& outVal) {
        if (!obj || !propName || !m_api.getPropByName || !m_api.getOffsetRef || !m_api.getPropSize) return false;
        void* prop = nullptr;
        int32_t* offPtr = nullptr;
        int32_t sz = 0;
        try {
            prop = m_api.getPropByName(obj, propName);
            if (!prop) return false;
            offPtr = m_api.getOffsetRef(prop);
            sz = m_api.getPropSize(prop);
        } catch (...) {
            return false;
        }
        if (!offPtr || *offPtr < 0) return false;
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(obj) + *offPtr;
        std::wstring cls = m_api.CallFieldClassName(prop);
        if (cls == L"DoubleProperty" || (cls == L"FloatProperty" && sz == 8)) {
            double d = 0.0;
            std::memcpy(&d, ptr, sizeof(double));
            outVal = d;
            return true;
        }
        if (cls == L"FloatProperty" || sz == 4) {
            float f = 0.0f;
            std::memcpy(&f, ptr, sizeof(float));
            outVal = static_cast<double>(f);
            return true;
        }
        return false;
    }

    bool WriteNumericProperty(void* obj, const wchar_t* propName, double val) {
        if (!obj || !propName || !m_api.getPropByName || !m_api.getOffsetRef || !m_api.getPropSize) return false;
        void* prop = nullptr;
        int32_t* offPtr = nullptr;
        int32_t sz = 0;
        try {
            prop = m_api.getPropByName(obj, propName);
            if (!prop) return false;
            offPtr = m_api.getOffsetRef(prop);
            sz = m_api.getPropSize(prop);
        } catch (...) {
            return false;
        }
        if (!offPtr || *offPtr < 0) return false;
        uint8_t* ptr = reinterpret_cast<uint8_t*>(obj) + *offPtr;
        std::wstring cls = m_api.CallFieldClassName(prop);
        if (cls == L"DoubleProperty" || (cls == L"FloatProperty" && sz == 8)) {
            std::memcpy(ptr, &val, sizeof(double));
            return true;
        }
        if (cls == L"FloatProperty" || sz == 4) {
            float f = static_cast<float>(val);
            std::memcpy(ptr, &f, sizeof(float));
            return true;
        }
        return false;
    }

    bool ReadInt32Property(void* obj, const wchar_t* propName, int32_t& outVal) {
        if (!obj || !propName || !m_api.getPropByName || !m_api.getOffsetRef || !m_api.getPropSize) return false;
        void* prop = nullptr;
        int32_t* offPtr = nullptr;
        int32_t sz = 0;
        try {
            prop = m_api.getPropByName(obj, propName);
            if (!prop) return false;
            offPtr = m_api.getOffsetRef(prop);
            sz = m_api.getPropSize(prop);
        } catch (...) {
            return false;
        }
        if (!offPtr || *offPtr < 0 || sz != 4) return false;
        const std::wstring cls = m_api.CallFieldClassName(prop);
        if (cls != L"IntProperty" && cls != L"UInt32Property") return false;
        std::memcpy(&outVal, reinterpret_cast<const uint8_t*>(obj) + *offPtr, sizeof(int32_t));
        return true;
    }

    bool WriteInt32Property(void* obj, const wchar_t* propName, int32_t val) {
        if (!obj || !propName || !m_api.getPropByName || !m_api.getOffsetRef || !m_api.getPropSize) return false;
        void* prop = nullptr;
        int32_t* offPtr = nullptr;
        int32_t sz = 0;
        try {
            prop = m_api.getPropByName(obj, propName);
            if (!prop) return false;
            offPtr = m_api.getOffsetRef(prop);
            sz = m_api.getPropSize(prop);
        } catch (...) {
            return false;
        }
        if (!offPtr || *offPtr < 0 || sz != 4) return false;
        const std::wstring cls = m_api.CallFieldClassName(prop);
        if (cls != L"IntProperty" && cls != L"UInt32Property") return false;
        std::memcpy(reinterpret_cast<uint8_t*>(obj) + *offPtr, &val, sizeof(int32_t));
        return true;
    }

    static std::wstring AsciiToWide(const std::string& s) {
        std::wstring out;
        out.reserve(s.size());
        for (unsigned char c : s) out.push_back(static_cast<wchar_t>(c));
        return out;
    }

    struct BuiltParm {
        void*        prop   = nullptr;
        std::wstring clsName;
        int32_t      offset = 0;
        int32_t      size   = 0;
        int32_t      dim    = 1;
        uint64_t     flags  = 0;
    };

    static bool EqualsIgnoreCaseAscii(const std::string& a, const std::string& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    }

    bool SetAndApplyResolution(void* settings, int32_t width, int32_t height, int32_t mode,
                               bool allowPropertyFallback = false) {
        if (!InvokeIntPointVoid(settings, L"SetScreenResolution", width, height)) {
            if (!allowPropertyFallback || !WriteInt32Property(settings, L"ResolutionSizeX", width) ||
                !WriteInt32Property(settings, L"ResolutionSizeY", height)) return false;
        }
        if (!InvokeVoid(settings, L"SetFullscreenMode", { ParamValue::I64(mode) })) return false;
        return InvokeVoid(settings, L"ApplyResolutionSettings", { ParamValue::Bool(false) });
    }

    static bool ParseNormalizedSetResCmd(const std::string& normCmd, int32_t& outW, int32_t& outH, int32_t& outMode) {
        if (normCmd.size() < 12 || !EqualsIgnoreCaseAscii(normCmd.substr(0, 9), "r.setres ")) return false;
        size_t i = 9;
        int w = 0, h = 0;
        while (i < normCmd.size() && normCmd[i] >= '0' && normCmd[i] <= '9') { w = w * 10 + (normCmd[i++] - '0'); if (w > 65536) return false; }
        if (w <= 0 || i >= normCmd.size() || (normCmd[i] != 'x' && normCmd[i] != 'X')) return false;
        ++i;
        while (i < normCmd.size() && normCmd[i] >= '0' && normCmd[i] <= '9') { h = h * 10 + (normCmd[i++] - '0'); if (h > 65536) return false; }
        if (h <= 0 || i >= normCmd.size()) return false;
        std::string suf = normCmd.substr(i);
        for (char& c : suf) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        int32_t mode = -1;
        if (suf == "f") mode = 0;
        else if (suf == "wf") mode = 1;
        else if (suf == "w") mode = 2;
        else return false;
        outW    = w;
        outH    = h;
        outMode = mode;
        return true;
    }

    static bool NormalizeSetResSpec(const std::string& raw, std::string& outCmd) {
        size_t s = 0;
        while (s < raw.size() && (raw[s] == ' ' || raw[s] == '\t' || raw[s] == '\r' || raw[s] == '\n')) ++s;
        size_t e = raw.size();
        while (e > s && (raw[e - 1] == ' ' || raw[e - 1] == '\t' || raw[e - 1] == '\r' || raw[e - 1] == '\n')) --e;
        if (e <= s) return false;
        std::string tok = raw.substr(s, e - s);
        if (tok.size() >= 9 && EqualsIgnoreCaseAscii(tok.substr(0, 8), "r.setres") && (tok[8] == ' ' || tok[8] == '\t')) {
            size_t t2 = 8;
            while (t2 < tok.size() && (tok[t2] == ' ' || tok[t2] == '\t')) ++t2;
            tok = tok.substr(t2);
        }
        size_t i = 0;
        int w = 0, h = 0;
        while (i < tok.size() && tok[i] >= '0' && tok[i] <= '9') { w = w * 10 + (tok[i++] - '0'); if (w > 65536) return false; }
        if (w <= 0 || i >= tok.size() || (tok[i] != 'x' && tok[i] != 'X')) return false;
        ++i;
        while (i < tok.size() && tok[i] >= '0' && tok[i] <= '9') { h = h * 10 + (tok[i++] - '0'); if (h > 65536) return false; }
        if (h <= 0 || i >= tok.size()) return false;
        std::string suf = tok.substr(i);
        for (char& c : suf) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (suf != "f" && suf != "wf" && suf != "w") return false;
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "r.SetRes %dx%d%s", w, h, suf.c_str());
        outCmd = buf;
        return true;
    }

    bool PrepareAndInvoke(
        void*                          targetObj,
        const wchar_t*                 funcName,
        const std::vector<ParamValue>& inputs,
        std::vector<uint8_t>&          outBuf,
        BuiltParm&                     outReturnParm,
        bool&                          outHasReturnParm,
        std::wstring*                  outReturnStr = nullptr)
    {
        outHasReturnParm = false;
        if (!targetObj || !m_api.getFuncByName || !m_api.processEvent ||
            !m_api.getParmsSizeRef || !m_api.getFirstProperty || !m_api.ffieldGetNextRef ||
            !m_api.getPropFlagsRef || !m_api.getOffsetRef || !m_api.getArrayDimRef || !m_api.getPropSize)
        {
            return false;
        }
        void* uFn = nullptr;
        size_t bufSize = 64;
        std::vector<BuiltParm> parms;
        try {
            uFn = m_api.getFuncByName(targetObj, funcName);
            if (!uFn) return false;

            uint16_t* parmsSzPtr = m_api.getParmsSizeRef(uFn);
            if (!parmsSzPtr) return false;
            const size_t parmsSize = static_cast<size_t>(*parmsSzPtr);
            bufSize = std::max<size_t>(64, (parmsSize + 15u) & ~size_t(15u));
            outBuf.assign(bufSize, 0);

            for (void* f = m_api.getFirstProperty(uFn); f != nullptr; ) {
                uint64_t* flagsPtr = m_api.getPropFlagsRef(f);
                int32_t*  offPtr   = m_api.getOffsetRef(f);
                int32_t*  dimPtr   = m_api.getArrayDimRef(f);
                int32_t   sz       = m_api.getPropSize(f);
                if (flagsPtr && (*flagsPtr & kCpfParm) && offPtr && dimPtr && sz > 0) {
                    BuiltParm bp{};
                    bp.prop    = f;
                    bp.clsName = m_api.CallFieldClassName(f);
                    bp.offset  = *offPtr;
                    bp.size    = sz; // NOTE: In RE-UE4SS, `FProperty::GetSize()` ALREADY equals `ElementSize * ArrayDim`!
                    bp.dim     = std::max<int32_t>(1, *dimPtr);
                    bp.flags   = *flagsPtr;
                    if (bp.offset < 0 || static_cast<size_t>(bp.offset) + static_cast<size_t>(bp.size) > bufSize) {
                        return false;
                    }
                    parms.push_back(std::move(bp));
                }
                void** nextPtr = m_api.ffieldGetNextRef(f);
                f = nextPtr ? *nextPtr : nullptr;
            }
        } catch (...) {
            return false;
        }

        // RAII guard ensures every constructed FString is destroyed in reverse order even if ProcessEvent throws!
        struct ScopedFStringCleanup {
            Ue4ssApiTable::PFN_FStringDtor dtor = nullptr;
            std::vector<abi::FStringAbi*>  list;
            ~ScopedFStringCleanup() {
                if (!dtor) return;
                for (auto it = list.rbegin(); it != list.rend(); ++it) {
                    try {
                        dtor(*it);
                    } catch (...) {
                    }
                }
            }
        } fstringGuard{ m_api.fstringDtor, {} };

        size_t inIdx = 0;
        for (const auto& p : parms) {
            uint8_t* fieldAddr = outBuf.data() + p.offset;
            if ((p.flags & kCpfReturnParm) != 0) {
                outReturnParm    = p;
                outHasReturnParm = true;
                if (p.clsName == L"StrProperty") {
                    if (p.dim != 1 || p.size < static_cast<int32_t>(abi::kFStringSize) || !m_api.fstringCtorEmpty) return false;
                    auto* fs = reinterpret_cast<abi::FStringAbi*>(fieldAddr);
                    try {
                        m_api.fstringCtorEmpty(fs);
                    } catch (...) {
                        return false;
                    }
                    fstringGuard.list.push_back(fs);
                }
                continue;
            }
            if (inIdx >= inputs.size()) {
                if (p.clsName == L"StrProperty") {
                    if (p.dim != 1 || p.size < static_cast<int32_t>(abi::kFStringSize) || !m_api.fstringCtorEmpty) return false;
                    auto* fs = reinterpret_cast<abi::FStringAbi*>(fieldAddr);
                    try {
                        m_api.fstringCtorEmpty(fs);
                    } catch (...) {
                        return false;
                    }
                    fstringGuard.list.push_back(fs);
                }
                continue;
            }
            if (p.dim != 1) {
                return false; // Refuse passing scalar argument into fixed-size array parameter!
            }
            const ParamValue& iv = inputs[inIdx++];
            if (p.clsName == L"StrProperty") {
                if (p.size < static_cast<int32_t>(abi::kFStringSize)) return false;
                auto* fs = reinterpret_cast<abi::FStringAbi*>(fieldAddr);
                if (iv.kind == ParamValue::Kind::WString) {
                    if (!m_api.fstringCtorW) return false;
                    try {
                        m_api.fstringCtorW(fs, iv.strVal.c_str());
                    } catch (...) {
                        return false;
                    }
                } else {
                    if (!m_api.fstringCtorEmpty) return false;
                    try {
                        m_api.fstringCtorEmpty(fs);
                    } catch (...) {
                        return false;
                    }
                }
                fstringGuard.list.push_back(fs);
            } else if (p.clsName == L"BoolProperty") {
                if (!SafeWriteBoolInContainer(p.prop, outBuf.data(), iv.boolVal)) return false;
            } else if (p.clsName == L"ObjectProperty" || p.clsName == L"ClassProperty" || p.clsName == L"ObjectPtrProperty") {
                if (p.size < static_cast<int32_t>(sizeof(void*))) return false;
                if (!SafeSetObjectPropVal(p.prop, fieldAddr, iv.objVal, targetObj)) return false;
            } else if (p.clsName == L"FloatProperty" || (p.clsName == L"DoubleProperty" && p.size == 4)) {
                if (p.size < 4) return false;
                float fv = (iv.kind == ParamValue::Kind::Double) ? static_cast<float>(iv.dblVal) : static_cast<float>(iv.i64Val);
                std::memcpy(fieldAddr, &fv, sizeof(float));
            } else if (p.clsName == L"DoubleProperty") {
                if (p.size < 8) return false;
                double dv = (iv.kind == ParamValue::Kind::Double) ? iv.dblVal : static_cast<double>(iv.i64Val);
                std::memcpy(fieldAddr, &dv, sizeof(double));
            } else if (p.clsName == L"IntProperty" || p.size == 4) {
                if (p.size < 4) return false;
                int32_t i32 = (iv.kind == ParamValue::Kind::Int64) ? static_cast<int32_t>(iv.i64Val) : static_cast<int32_t>(std::llround(iv.dblVal));
                std::memcpy(fieldAddr, &i32, sizeof(int32_t));
            } else if (p.clsName == L"Int64Property" || p.size == 8) {
                if (p.size < 8) return false;
                int64_t i64 = (iv.kind == ParamValue::Kind::Int64) ? iv.i64Val : static_cast<int64_t>(std::llround(iv.dblVal));
                std::memcpy(fieldAddr, &i64, sizeof(int64_t));
            } else if (p.size == 1) {
                uint8_t b = static_cast<uint8_t>(iv.kind == ParamValue::Kind::Int64 ? iv.i64Val : (iv.boolVal ? 1 : 0));
                *fieldAddr = b;
            }
        }

        try {
            m_api.processEvent(targetObj, uFn, outBuf.data());
        } catch (...) {
            return false;
        }
        if (outReturnStr && outHasReturnParm && outReturnParm.clsName == L"StrProperty") {
            const auto* rfs = reinterpret_cast<const abi::FStringAbi*>(outBuf.data() + outReturnParm.offset);
            *outReturnStr = (rfs && rfs->data) ? std::wstring(rfs->data) : L"";
        }
        return true;
    }

    bool InvokeStringReturn(void* obj, const wchar_t* fnName, const std::vector<ParamValue>& inputs, std::wstring& outVal) {
        std::vector<uint8_t> buf;
        BuiltParm ret{};
        bool hasRet = false;
        outVal.clear();
        if (!PrepareAndInvoke(obj, fnName, inputs, buf, ret, hasRet, &outVal) || !hasRet || ret.clsName != L"StrProperty") {
            return false;
        }
        return true;
    }

    bool InvokeVoid(void* obj, const wchar_t* fnName, const std::vector<ParamValue>& inputs) {
        std::vector<uint8_t> buf;
        BuiltParm ret{};
        bool hasRet = false;
        return PrepareAndInvoke(obj, fnName, inputs, buf, ret, hasRet);
    }

    bool InvokeScalarReturn(void* obj, const wchar_t* fnName, const std::vector<ParamValue>& inputs, double& outVal) {
        std::vector<uint8_t> buf;
        BuiltParm ret{};
        bool hasRet = false;
        if (!PrepareAndInvoke(obj, fnName, inputs, buf, ret, hasRet) || !hasRet) return false;
        const uint8_t* ptr = buf.data() + ret.offset;
        if (ret.clsName == L"FloatProperty") {
            float f = 0.0f;
            std::memcpy(&f, ptr, sizeof(float));
            outVal = static_cast<double>(f);
            return true;
        }
        if (ret.clsName == L"DoubleProperty") {
            double d = 0.0;
            std::memcpy(&d, ptr, sizeof(double));
            outVal = d;
            return true;
        }
        if (ret.clsName == L"IntProperty") {
            int32_t v = 0;
            std::memcpy(&v, ptr, sizeof(int32_t));
            outVal = static_cast<double>(v);
            return true;
        }
        if (ret.clsName == L"Int64Property") {
            int64_t v = 0;
            std::memcpy(&v, ptr, sizeof(int64_t));
            outVal = static_cast<double>(v);
            return true;
        }
        if (ret.clsName == L"ByteProperty" || ret.clsName == L"EnumProperty") {
            if (ret.size == 1) {
                outVal = static_cast<double>(*ptr);
                return true;
            }
            if (ret.size == 4) {
                int32_t v = 0;
                std::memcpy(&v, ptr, sizeof(int32_t));
                outVal = static_cast<double>(v);
                return true;
            }
        }
        return false;
    }

    bool InvokeBoolReturn(void* obj, const wchar_t* fnName, const std::vector<ParamValue>& inputs, bool& outVal) {
        std::vector<uint8_t> buf;
        BuiltParm ret{};
        bool hasRet = false;
        if (!PrepareAndInvoke(obj, fnName, inputs, buf, ret, hasRet) || !hasRet || ret.clsName != L"BoolProperty") {
            return false;
        }
        return SafeReadBoolInContainer(ret.prop, buf.data(), outVal);
    }

    bool InvokeObjectReturn(void* obj, const wchar_t* fnName, const std::vector<ParamValue>& inputs, void*& outObj) {
        outObj = nullptr;
        std::vector<uint8_t> buf;
        BuiltParm ret{};
        bool hasRet = false;
        if (!PrepareAndInvoke(obj, fnName, inputs, buf, ret, hasRet) || !hasRet) return false;
        return SafeGetObjectPropVal(ret.prop, buf.data() + ret.offset, outObj);
    }

    bool InvokeIntPointReturn(void* obj, const wchar_t* fnName, int32_t& outX, int32_t& outY) {
        std::vector<uint8_t> buf;
        BuiltParm ret{};
        bool hasRet = false;
        if (!PrepareAndInvoke(obj, fnName, {}, buf, ret, hasRet) || !hasRet ||
            ret.clsName != L"StructProperty" || ret.dim != 1 || ret.size < 8)
        {
            return false;
        }
        int32_t offX = 0, offY = 4;
        // Resolve UScriptStruct `/Script/CoreUObject.IntPoint` via UObjectGlobals (zero raw TObjectPtr memory access!)
        void* intPointStruct = StaticFind(L"/Script/CoreUObject.IntPoint");
        if (intPointStruct && m_api.getFirstProperty && m_api.getOffsetRef && m_api.getPropSize && m_api.ffieldGetNextRef) {
            bool foundX = false, foundY = false;
            try {
                for (void* f = m_api.getFirstProperty(intPointStruct); f != nullptr; ) {
                    std::wstring fn = m_api.CallFieldGetName(f);
                    int32_t* fpOff = m_api.getOffsetRef(f);
                    int32_t  fpSz  = m_api.getPropSize(f);
                    if (fpOff && fpSz == 4) {
                        if (fn == L"X") { offX = *fpOff; foundX = true; }
                        else if (fn == L"Y") { offY = *fpOff; foundY = true; }
                    }
                    void** nextPtr = m_api.ffieldGetNextRef(f);
                    f = nextPtr ? *nextPtr : nullptr;
                }
            } catch (...) {
                return false;
            }
            if ((foundX || foundY) && (offX < 0 || offY < 0 || offX + 4 > ret.size || offY + 4 > ret.size)) {
                return false;
            }
        }
        std::memcpy(&outX, buf.data() + ret.offset + offX, sizeof(int32_t));
        std::memcpy(&outY, buf.data() + ret.offset + offY, sizeof(int32_t));
        return true;
    }

    bool InvokeIntPointVoid(void* obj, const wchar_t* fnName, int32_t x, int32_t y) {
        if (!obj || !m_api.getFuncByName || !m_api.processEvent ||
            !m_api.getParmsSizeRef || !m_api.getFirstProperty || !m_api.ffieldGetNextRef ||
            !m_api.getPropFlagsRef || !m_api.getOffsetRef || !m_api.getArrayDimRef || !m_api.getPropSize)
        {
            return false;
        }
        void* uFn = nullptr;
        size_t bufSize = 64;
        std::vector<uint8_t> buf;
        int32_t structOff = -1;
        int32_t structSz  = 0;
        try {
            uFn = m_api.getFuncByName(obj, fnName);
            if (!uFn) return false;
            uint16_t* parmsSzPtr = m_api.getParmsSizeRef(uFn);
            if (!parmsSzPtr) return false;
            const size_t parmsSize = static_cast<size_t>(*parmsSzPtr);
            bufSize = std::max<size_t>(64, (parmsSize + 15u) & ~size_t(15u));
            buf.assign(bufSize, 0);

            for (void* f = m_api.getFirstProperty(uFn); f != nullptr; ) {
                uint64_t* flagsPtr = m_api.getPropFlagsRef(f);
                int32_t*  offPtr   = m_api.getOffsetRef(f);
                int32_t*  dimPtr   = m_api.getArrayDimRef(f);
                int32_t   sz       = m_api.getPropSize(f);
                if (flagsPtr && (*flagsPtr & kCpfParm) && !(*flagsPtr & kCpfReturnParm) && offPtr && dimPtr && *dimPtr == 1 && sz >= 8) {
                    if (m_api.CallFieldClassName(f) == L"StructProperty" && *offPtr >= 0 &&
                        static_cast<size_t>(*offPtr) + static_cast<size_t>(sz) <= bufSize)
                    {
                        structOff = *offPtr;
                        structSz  = sz;
                        break;
                    }
                }
                void** nextPtr = m_api.ffieldGetNextRef(f);
                f = nextPtr ? *nextPtr : nullptr;
            }
        } catch (...) {
            return false;
        }
        if (structOff < 0) return false;

        int32_t offX = 0, offY = 4;
        void* intPointStruct = StaticFind(L"/Script/CoreUObject.IntPoint");
        if (intPointStruct && m_api.getFirstProperty) {
            bool foundX = false, foundY = false;
            try {
                for (void* f = m_api.getFirstProperty(intPointStruct); f != nullptr; ) {
                    std::wstring fn = m_api.CallFieldGetName(f);
                    int32_t* fpOff = m_api.getOffsetRef(f);
                    int32_t  fpSz  = m_api.getPropSize(f);
                    if (fpOff && fpSz == 4) {
                        if (fn == L"X") { offX = *fpOff; foundX = true; }
                        else if (fn == L"Y") { offY = *fpOff; foundY = true; }
                    }
                    void** nextPtr = m_api.ffieldGetNextRef(f);
                    f = nextPtr ? *nextPtr : nullptr;
                }
            } catch (...) {
                return false;
            }
            if ((foundX || foundY) && (offX < 0 || offY < 0 || offX + 4 > structSz || offY + 4 > structSz)) {
                return false;
            }
        }
        std::memcpy(buf.data() + structOff + offX, &x, sizeof(int32_t));
        std::memcpy(buf.data() + structOff + offY, &y, sizeof(int32_t));
        try {
            m_api.processEvent(obj, uFn, buf.data());
        } catch (...) {
            return false;
        }
        return true;
    }

    bool InvokeGetResolutionScaleInfo(void* obj, double& outCurVal, double& outMinVal, double& outMaxVal) {
        if (!obj || !m_api.getFuncByName) return false;
        void* uFn = m_api.getFuncByName(obj, L"GetResolutionScaleInformationEx");
        if (!uFn) return false;
        std::vector<uint8_t> buf;
        BuiltParm ret{};
        bool hasRet = false;
        if (!PrepareAndInvoke(obj, L"GetResolutionScaleInformationEx", {}, buf, ret, hasRet)) {
            return false;
        }
        double vals[4]{};
        int count = 0;
        for (void* f = m_api.getFirstProperty(uFn); f != nullptr && count < 4; ) {
            uint64_t* flagsPtr = m_api.getPropFlagsRef(f);
            int32_t*  offPtr   = m_api.getOffsetRef(f);
            int32_t   sz       = m_api.getPropSize(f);
            if (flagsPtr && (*flagsPtr & kCpfParm) && !(*flagsPtr & kCpfReturnParm) && offPtr && *offPtr >= 0 &&
                static_cast<size_t>(*offPtr) + static_cast<size_t>(sz) <= buf.size())
            {
                const std::wstring cls = m_api.CallFieldClassName(f);
                const uint8_t* ptr = buf.data() + *offPtr;
                if (cls == L"DoubleProperty" || (cls == L"FloatProperty" && sz == 8)) {
                    double d = 0.0;
                    std::memcpy(&d, ptr, sizeof(double));
                    vals[count++] = d;
                } else if (cls == L"FloatProperty" && sz == 4) {
                    float fv = 0.0f;
                    std::memcpy(&fv, ptr, sizeof(float));
                    vals[count++] = static_cast<double>(fv);
                } else {
                    return false;
                }
            }
            void** nextPtr = m_api.ffieldGetNextRef(f);
            f = nextPtr ? *nextPtr : nullptr;
        }
        if (count < 4) return false;
        outCurVal = vals[1];
        outMinVal = vals[2];
        outMaxVal = vals[3];
        return true;
    }

    Ue4ssApiTable m_api{};
    mutable std::mutex m_cacheMu;
    struct PathHash {
        using is_transparent = void;
        size_t operator()(std::wstring_view path) const noexcept {
            return std::hash<std::wstring_view>{}(path);
        }
    };
    std::unordered_map<std::wstring, std::shared_ptr<const WeakObjectHandle>, PathHash, std::equal_to<>> m_staticFindCache;
};

// Reentry depth counter tracking active execution inside ANY UE4SS hook callback on the current thread.
// Prevents synchronous self-deadlock inside UE4SS `UnregisterCallback -> WaitForExecutorsToFinish`!
thread_local uint32_t tl_inUe4ssCallbackDepth = 0;

struct ModBridgeRuntime;

// Refcounted gate captured by UE4SS `std::function` callbacks (16B SBO, zero UAF even if host defers free).
struct ModCallbackGate {
    std::atomic<bool>              accepting{ false };
    std::atomic<uint32_t>          inFlight{ 0 };
    std::atomic<DWORD>             authoritativeGtTid{ 0 };
    std::atomic<uint64_t>          engineTicksSeen{ 0 };
    std::atomic<uint64_t>          viewportTicksSeen{ 0 };
    Ue4ssApiTable::PFN_IsInGameThreadRaw isInGameThreadRaw = nullptr;
    Ue4ssApiTable::PFN_IsGameThreadInit  isGameThreadInit  = nullptr;
    Ue4ssApiTable::PFN_FFrameLocals      fframeLocals      = nullptr;
    std::weak_ptr<ModBridgeRuntime>      ownerRuntime;
};

struct ScriptHookRegEntry {
    void*                       uFn = nullptr;
    std::wstring                fullPath;
    std::pair<int32_t, int32_t> hookIds{ 0, 0 };
};

// Refcounted runtime holding reflection adapter & callback IDs.
// Quarantined (never freed) if host `UnregisterCallback` fails or in-flight callbacks fail to drain!
struct ModBridgeRuntime {
    Ue4ssApiTable                    api{};
    std::wstring                     modRoot;
    std::mutex                       unregMu;
    std::timed_mutex                 initSealMu;
    std::atomic<bool>                directShutdownSealed{ false };
    std::atomic<bool>                wedgedInFlight{ false };
    std::atomic<bool>                quarantinedPushed{ false };
    std::unique_ptr<Ue4ssReflectionApi> reflection;
    std::shared_ptr<ModCallbackGate> gate = std::make_shared<ModCallbackGate>();
    std::atomic<uint64_t>            engineTickCbId{ 0 };
    std::atomic<uint64_t>            viewportTickCbId{ 0 };
    std::atomic<uint64_t>            processEventCbId{ 0 };
    std::mutex                       camSeqHookMu;
    std::atomic<uint64_t>            camSeqPePreId{ 0 };
    std::atomic<uint64_t>            camSeqPePostId{ 0 };
    bool                             camSeqScriptHooksArmed = false;
    std::atomic<bool>                camSeqScriptHooksDesired{ false };
    std::atomic<bool>                camSeqScriptHooksNeedSync{ false };
    std::atomic<bool>                camSeqHasLiveScriptHooks{ false };
    std::mutex                       camSeqSyncWaitMu;
    std::condition_variable          camSeqSyncWaitCv;
    std::vector<ScriptHookRegEntry>  camSeqScriptHooks;
};

void DispatchModCamSeqScriptPre(
    const std::shared_ptr<ModCallbackGate>& gate, void* uFn, RC::Unreal::UnrealScriptFunctionCallableContext& ctx);
void DispatchModCamSeqScriptPost(
    const std::shared_ptr<ModCallbackGate>& gate, void* uFn, RC::Unreal::UnrealScriptFunctionCallableContext& ctx);

bool IsRuntimeOnGameThread(const ModBridgeRuntime& rt) {
    if (rt.api.isInGameThreadRaw && rt.api.isGameThreadInit) {
        if (rt.api.isGameThreadInit()) return rt.api.isInGameThreadRaw();
        return false;
    }
    if (rt.api.isInGameThreadRaw && rt.api.isInGameThreadRaw()) return true;
    const DWORD gtTid = rt.gate ? rt.gate->authoritativeGtTid.load(std::memory_order_acquire) : 0;
    return (gtTid != 0) && (gtTid == GetCurrentThreadId());
}

void RegisterCamSeqScriptHooksOnGtLocked(ModBridgeRuntime& rt, const std::shared_ptr<ModCallbackGate>& gate) {
    if (!gate || !IsRuntimeOnGameThread(rt) ||
        !rt.api.regScriptHook || !rt.api.unregScriptHook ||
        !rt.api.fframeLocals || !rt.reflection)
    {
        return;
    }
    static constexpr const wchar_t* kScriptHookPaths[] = {
        L"/Script/LevelSequence.LevelSequencePlayer:CreateLevelSequencePlayer",
        L"/Script/MovieScene.MovieSceneSequencePlayer:Play",
        L"/Script/MovieScene.MovieSceneSequencePlayer:PlayLooping",
        L"/Script/MovieScene.MovieSceneSequencePlayer:PlayTo",
        L"/Script/MovieScene.MovieSceneSequencePlayer:SetDisableCameraCuts",
        L"/Script/Engine.PlayerController:SetViewTargetWithBlend",
    };
    for (const wchar_t* path : kScriptHookPaths) {
        bool alreadyRegistered = false;
        for (const auto& ex : rt.camSeqScriptHooks) {
            if (ex.fullPath == path && (ex.hookIds.first != 0 || ex.hookIds.second != 0)) {
                alreadyRegistered = true;
                break;
            }
        }
        if (alreadyRegistered) continue;
        void* uFn = nullptr;
        try {
            uFn = rt.reflection->StaticFindObject(path);
        } catch (...) {
            uFn = nullptr;
        }
        if (!uFn || (rt.api.isUnreachable && rt.api.isUnreachable(uFn))) {
            continue;
        }
        try {
            const auto ids = rt.api.regScriptHook(
                uFn,
                [gate, uFn](RC::Unreal::UnrealScriptFunctionCallableContext& ctx, void*) {
                    DispatchModCamSeqScriptPre(gate, uFn, ctx);
                },
                [gate, uFn](RC::Unreal::UnrealScriptFunctionCallableContext& ctx, void*) {
                    DispatchModCamSeqScriptPost(gate, uFn, ctx);
                },
                nullptr);
            if (ids.first != 0 || ids.second != 0) {
                rt.camSeqScriptHooks.push_back({ uFn, path, ids });
            }
        } catch (...) {
        }
    }
    rt.camSeqScriptHooksArmed = !rt.camSeqScriptHooks.empty();
    rt.camSeqHasLiveScriptHooks.store(!rt.camSeqScriptHooks.empty(), std::memory_order_release);
}

void UnregisterCamSeqScriptHooksOnGtLocked(ModBridgeRuntime& rt, bool allowHostUnregister) {
    std::vector<ScriptHookRegEntry> remaining;
    if (allowHostUnregister && IsRuntimeOnGameThread(rt) && rt.api.unregScriptHook &&
        (!rt.api.isGameThreadInit || rt.api.isGameThreadInit()))
    {
        for (const auto& entry : rt.camSeqScriptHooks) {
            if (!entry.uFn || (entry.hookIds.first == 0 && entry.hookIds.second == 0)) continue;
            bool uFnLive = false;
            if (rt.reflection) {
                try {
                    void* cur = rt.reflection->StaticFindObject(entry.fullPath.c_str());
                    uFnLive   = (cur == entry.uFn) && (!rt.api.isUnreachable || !rt.api.isUnreachable(cur));
                } catch (...) {
                    uFnLive = false;
                }
            }
            if (!uFnLive) {
                remaining.push_back(entry);
                continue;
            }
            bool invoked = false;
            try {
                rt.api.unregScriptHook(entry.uFn, entry.hookIds);
                invoked = true;
            } catch (...) {
                invoked = false;
            }
            if (!invoked) {
                remaining.push_back(entry);
            }
        }
        rt.camSeqScriptHooks.swap(remaining);
    }
    rt.camSeqScriptHooksArmed = !rt.camSeqScriptHooks.empty();
    rt.camSeqHasLiveScriptHooks.store(!rt.camSeqScriptHooks.empty(), std::memory_order_release);
    if (rt.camSeqScriptHooks.empty()) {
        std::lock_guard wlock(rt.camSeqSyncWaitMu);
        rt.camSeqSyncWaitCv.notify_all();
    }
}

void SyncCamSeqScriptHooksLocked(ModBridgeRuntime& rt) {
    if (!rt.gate) return;
    const bool want = rt.camSeqScriptHooksDesired.load(std::memory_order_acquire) &&
                      rt.gate->accepting.load(std::memory_order_acquire) &&
                      !rt.directShutdownSealed.load(std::memory_order_seq_cst);
    if (want) {
        RegisterCamSeqScriptHooksOnGtLocked(rt, rt.gate);
    } else if (!rt.camSeqScriptHooks.empty()) {
        UnregisterCamSeqScriptHooksOnGtLocked(rt, true);
    } else {
        rt.camSeqScriptHooksArmed = false;
        rt.camSeqHasLiveScriptHooks.store(false, std::memory_order_release);
        std::lock_guard wlock(rt.camSeqSyncWaitMu);
        rt.camSeqSyncWaitCv.notify_all();
    }
    const bool wantAfter = rt.camSeqScriptHooksDesired.load(std::memory_order_acquire) &&
                           rt.gate->accepting.load(std::memory_order_acquire) &&
                           !rt.directShutdownSealed.load(std::memory_order_seq_cst);
    rt.camSeqScriptHooksNeedSync.store(wantAfter != want, std::memory_order_release);
}

void SyncCamSeqScriptHooksRuntimeOnGt(const std::shared_ptr<ModBridgeRuntime>& rt) {
    if (!rt || !rt->gate || !IsRuntimeOnGameThread(*rt)) return;
    std::lock_guard chLock(rt->camSeqHookMu);
    SyncCamSeqScriptHooksLocked(*rt);
}

// --- Derived CppUserModBase Instance (0x100 Base Storage + Up to 32 Verified Vtable Slots) ---

struct UECaptureMod {
    abi::CppUserModBaseStorage       base{};
    void*                            vtable[abi::kMaxModVtableSlots]{};
    Ue4ssApiTable                    api{};
    Ue4ssHostAbiCheckResult          abiCheck{};
    VerifiedHostExports              verifiedExports{};
    std::wstring                     modRoot;
    std::shared_ptr<ModBridgeRuntime> runtime;
    std::atomic<bool>                unrealInitFired{ false };
    std::atomic<bool>                destroying{ false };
};

std::mutex                                     g_lifecycleMutex;
std::mutex                                     g_modMutex;
UECaptureMod*                                  g_activeMod = nullptr;
std::shared_ptr<ModBridgeRuntime>              g_activeRuntime;
std::string                                    g_bridgeDiag;
std::mutex                                     g_quarantineMutex;
std::vector<std::shared_ptr<ModBridgeRuntime>> g_quarantinedRuntimes;
std::atomic<bool>                              g_hasUndrainedInFlightQuarantine{ false };
std::atomic<bool>                              g_hasQuarantinedScriptHooks{ false };

bool IsQuarantinedRuntimeStillWedgedLocked(const std::shared_ptr<ModBridgeRuntime>& r) {
    if (!r || !r->wedgedInFlight.load(std::memory_order_acquire)) return false;
    if (r->gate && r->gate->inFlight.load(std::memory_order_seq_cst) != 0) return true;
    if (!r->initSealMu.try_lock()) return true;
    r->initSealMu.unlock();
    return r->engineTickCbId.load(std::memory_order_acquire) != 0 ||
           r->viewportTickCbId.load(std::memory_order_acquire) != 0 ||
           r->processEventCbId.load(std::memory_order_acquire) != 0 ||
           r->camSeqPePreId.load(std::memory_order_acquire) != 0 ||
           r->camSeqPePostId.load(std::memory_order_acquire) != 0;
}

bool RefreshUndrainedQuarantineFlagLocked() {
    bool anyWedged      = false;
    bool anyScriptHooks = false;
    for (const auto& r : g_quarantinedRuntimes) {
        if (r && r->camSeqHasLiveScriptHooks.load(std::memory_order_acquire)) {
            anyScriptHooks = true;
        }
        if (IsQuarantinedRuntimeStillWedgedLocked(r)) {
            anyWedged = true;
        }
    }
    g_hasQuarantinedScriptHooks.store(anyScriptHooks, std::memory_order_release);
    g_hasUndrainedInFlightQuarantine.store(anyWedged, std::memory_order_release);
    return anyWedged;
}

void PushQuarantinedRuntimeUnique(const std::shared_ptr<ModBridgeRuntime>& r) {
    if (!r) return;
    if (!r->quarantinedPushed.exchange(true, std::memory_order_acq_rel)) {
        std::lock_guard qlock(g_quarantineMutex);
        g_quarantinedRuntimes.push_back(r);
        RefreshUndrainedQuarantineFlagLocked();
    } else {
        std::lock_guard qlock(g_quarantineMutex);
        RefreshUndrainedQuarantineFlagLocked();
    }
}

void DrainQuarantinedScriptHooksOnGameThread() {
    if (!g_hasQuarantinedScriptHooks.load(std::memory_order_acquire)) return;
    std::vector<std::shared_ptr<ModBridgeRuntime>> targets;
    {
        std::lock_guard qlock(g_quarantineMutex);
        for (const auto& r : g_quarantinedRuntimes) {
            if (r && r->camSeqHasLiveScriptHooks.load(std::memory_order_acquire)) {
                targets.push_back(r);
            }
        }
    }
    for (const auto& r : targets) {
        if (!IsRuntimeOnGameThread(*r)) continue;
        {
            std::lock_guard chLock(r->camSeqHookMu);
            if (!r->camSeqScriptHooks.empty()) {
                UnregisterCamSeqScriptHooksOnGtLocked(*r, true);
            }
        }
        const bool callbacksClear =
            (!r->gate || r->gate->inFlight.load(std::memory_order_seq_cst) == 0) &&
            r->engineTickCbId.load(std::memory_order_acquire) == 0 &&
            r->viewportTickCbId.load(std::memory_order_acquire) == 0 &&
            r->processEventCbId.load(std::memory_order_acquire) == 0 &&
            r->camSeqPePreId.load(std::memory_order_acquire) == 0 &&
            r->camSeqPePostId.load(std::memory_order_acquire) == 0 &&
            !r->camSeqHasLiveScriptHooks.load(std::memory_order_acquire);
        if (callbacksClear) {
            std::lock_guard ulock(r->unregMu);
            if (r->initSealMu.try_lock()) {
                if (!r->camSeqHasLiveScriptHooks.load(std::memory_order_acquire)) {
                    r->reflection.reset();
                    r->wedgedInFlight.store(false, std::memory_order_release);
                }
                r->initSealMu.unlock();
            }
        }
    }
    std::lock_guard qlock(g_quarantineMutex);
    RefreshUndrainedQuarantineFlagLocked();
}

void OnVerifiedGameThreadSyncHooks(const std::shared_ptr<ModCallbackGate>& gate) {
    if (g_hasQuarantinedScriptHooks.load(std::memory_order_acquire)) {
        DrainQuarantinedScriptHooksOnGameThread();
    }
    if (!gate) return;
    if (auto rt = gate->ownerRuntime.lock()) {
        if (rt->camSeqScriptHooksNeedSync.load(std::memory_order_acquire)) {
            SyncCamSeqScriptHooksRuntimeOnGt(rt);
        }
    }
}
std::atomic<uint32_t>                          g_pendingDeferredTeardowns{ 0 };
std::mutex                                     g_teardownSyncMu;
std::condition_variable                        g_teardownSyncCv;
uint32_t                                       g_activeModTeardowns = 0;
std::atomic<bool>                              g_testFailDeferredTeardownThread{ false };
std::atomic<uint32_t>                          g_startModTeardownWaitMs{ 8000 };

struct ActiveTeardownTicket {
    bool armed = false;
    ActiveTeardownTicket() = default;
    explicit ActiveTeardownTicket(bool take) : armed(take) {}
    ActiveTeardownTicket(ActiveTeardownTicket&& o) noexcept : armed(o.armed) { o.armed = false; }
    ActiveTeardownTicket& operator=(ActiveTeardownTicket&& o) noexcept {
        if (this != &o) {
            Release();
            armed   = o.armed;
            o.armed = false;
        }
        return *this;
    }
    ActiveTeardownTicket(const ActiveTeardownTicket&)            = delete;
    ActiveTeardownTicket& operator=(const ActiveTeardownTicket&) = delete;
    ~ActiveTeardownTicket() { Release(); }
    void Release() {
        if (!armed) return;
        armed = false;
        {
            std::lock_guard lock(g_teardownSyncMu);
            if (g_activeModTeardowns > 0) --g_activeModTeardowns;
        }
        g_teardownSyncCv.notify_all();
    }
};

struct FallbackTeardownEntry {
    std::shared_ptr<ModBridgeRuntime> runtime;
    UECaptureMod*                     mod              = nullptr;
    uint32_t                          deleteFlags      = 0;
    ActiveTeardownTicket              ticket;
    bool                              isDirectShutdown = false;
};

std::vector<FallbackTeardownEntry>             g_fallbackTeardowns;
std::atomic<bool>                              g_hasFallbackTeardowns{ false };

bool HasReadyFallbackTeardownLocked() {
    for (const auto& entry : g_fallbackTeardowns) {
        if (!entry.runtime || !entry.runtime->gate ||
            entry.runtime->gate->inFlight.load(std::memory_order_seq_cst) == 0)
        {
            return true;
        }
    }
    return false;
}

void FinalizeRuntimeUnregisterAndFree(
    std::shared_ptr<ModBridgeRuntime> runtime,
    UECaptureMod*                     mod,
    uint32_t                          deleteFlags,
    bool                              isDirectShutdown = false);

void DrainReadyFallbackTeardownsInternal() {
    if (tl_inUe4ssCallbackDepth > 0) return;
    if (!g_hasFallbackTeardowns.load(std::memory_order_acquire)) return;

    for (;;) {
        FallbackTeardownEntry readyEntry{};
        bool found = false;
        {
            std::lock_guard tlock(g_teardownSyncMu);
            for (auto it = g_fallbackTeardowns.begin(); it != g_fallbackTeardowns.end(); ++it) {
                if (!it->runtime || !it->runtime->gate ||
                    it->runtime->gate->inFlight.load(std::memory_order_seq_cst) == 0)
                {
                    readyEntry = std::move(*it);
                    g_fallbackTeardowns.erase(it);
                    found = true;
                    break;
                }
            }
            if (g_fallbackTeardowns.empty()) {
                g_hasFallbackTeardowns.store(false, std::memory_order_release);
            }
        }
        if (!found) break;

        if (!readyEntry.isDirectShutdown) {
            CaptureManager::Instance().WaitUnloadSessionDrain(5000);
        }
        FinalizeRuntimeUnregisterAndFree(
            std::move(readyEntry.runtime), readyEntry.mod, readyEntry.deleteFlags, readyEntry.isDirectShutdown);
        readyEntry.ticket.Release();
    }
}

void* __fastcall UECaptureMod_ScalarDeletingDtor(void* self, uint32_t deleteFlags) {
    Ue4ssBridge::Instance().OnDestroyModInternal(self, deleteFlags);
    return self;
}

void __fastcall UECaptureMod_OnUnrealInit(void* self) {
    try {
        Ue4ssBridge::Instance().OnUnrealInitInternal(self);
    } catch (...) {
    }
}

struct ScopedGtCallback {
    ModCallbackGate* gate = nullptr;
    bool active           = false;
    explicit ScopedGtCallback(const std::shared_ptr<ModCallbackGate>& g) : gate(g.get()) {
        if (gate && gate->accepting.load(std::memory_order_acquire)) {
            gate->inFlight.fetch_add(1, std::memory_order_seq_cst);
            if (gate->accepting.load(std::memory_order_seq_cst)) {
                ++tl_inUe4ssCallbackDepth;
                active = true;
            } else {
                gate->inFlight.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
    }
    ~ScopedGtCallback() {
        if (active && gate) {
            if (tl_inUe4ssCallbackDepth > 0) --tl_inUe4ssCallbackDepth;
            const uint32_t prev = gate->inFlight.fetch_sub(1, std::memory_order_acq_rel);
            if (prev == 1 && g_hasFallbackTeardowns.load(std::memory_order_acquire)) {
                {
                    std::lock_guard tlock(g_teardownSyncMu);
                }
                g_teardownSyncCv.notify_all();
                CaptureManager::Instance().WakeWorker();
            }
        }
    }
};

bool VerifyCallbackThreadIsGameThread(const ModCallbackGate& gate, bool requireHostOrPriorAuthoritative) {
    if (gate.isInGameThreadRaw && gate.isGameThreadInit) {
        if (gate.isGameThreadInit()) {
            return gate.isInGameThreadRaw();
        }
    } else if (gate.isInGameThreadRaw) {
        if (gate.isInGameThreadRaw()) return true;
    }
    if (!requireHostOrPriorAuthoritative) {
        return true;
    }
    const DWORD knownGt = gate.authoritativeGtTid.load(std::memory_order_acquire);
    return (knownGt != 0) && (GetCurrentThreadId() == knownGt);
}

// Strict 3-tier mutually exclusive GameThread tick hierarchy:
//   Tier 1: EngineTickPre (primary authoritative frame tick)
//   Tier 2: GameViewportClientTickPre (dormant once EngineTickPre is live -> zero same-frame double-tick during map travel!)
//   Tier 3: ProcessEventPre (dormant once Tier 1 or Tier 2 is live; NEVER claims first-caller TID; requires IsInGameThreadRaw!)
void DispatchModEngineTick(const std::shared_ptr<ModCallbackGate>& gate) {
    ScopedGtCallback guard(gate);
    if (!guard.active) return;
    try {
        if (!VerifyCallbackThreadIsGameThread(*gate, false)) return;
        gate->authoritativeGtTid.store(GetCurrentThreadId(), std::memory_order_release);
        OnVerifiedGameThreadSyncHooks(gate);
        const double nowSec = NowClockSeconds();
        CaptureManager::Instance().GetGtController().OnGameThreadCallback(true, nowSec);
        CaptureManager::Instance().GetCamSeqController().OnGameThreadTick(
            CaptureManager::Instance().GetGtController().GetCurrentWorldGeneration(), true, nowSec);
        gate->engineTicksSeen.fetch_add(1, std::memory_order_release);
    } catch (...) {
    }
}

void DispatchModViewportTick(const std::shared_ptr<ModCallbackGate>& gate) {
    ScopedGtCallback guard(gate);
    if (!guard.active) return;
    try {
        if (gate->engineTicksSeen.load(std::memory_order_acquire) > 0) return;
        if (!VerifyCallbackThreadIsGameThread(*gate, false)) return;
        gate->authoritativeGtTid.store(GetCurrentThreadId(), std::memory_order_release);
        OnVerifiedGameThreadSyncHooks(gate);
        const double nowSec = NowClockSeconds();
        CaptureManager::Instance().GetGtController().OnGameThreadCallback(true, nowSec);
        CaptureManager::Instance().GetCamSeqController().OnGameThreadTick(
            CaptureManager::Instance().GetGtController().GetCurrentWorldGeneration(), true, nowSec);
        gate->viewportTicksSeen.fetch_add(1, std::memory_order_release);
    } catch (...) {
    }
}

void DispatchModProcessEventFallback(const std::shared_ptr<ModCallbackGate>& gate) {
    if (tl_inReflectionCall) return;
    // Dormant once a frame hook has taken over. The callback owns the gate.
    if (gate && (gate->engineTicksSeen.load(std::memory_order_acquire) ||
                 gate->viewportTicksSeen.load(std::memory_order_acquire))) return;
    ScopedGtCallback guard(gate);
    if (!guard.active) return;
    try {
        if (gate->engineTicksSeen.load(std::memory_order_acquire) > 0 ||
            gate->viewportTicksSeen.load(std::memory_order_acquire) > 0)
        {
            return;
        }
        // Strictly require host `IsInGameThreadRaw()` (or previously proven authoritative GT TID) — NEVER self-claim first caller!
        if (!VerifyCallbackThreadIsGameThread(*gate, true)) return;
        OnVerifiedGameThreadSyncHooks(gate);
        const double nowSec = NowClockSeconds();
        const bool observedNewFrame = CaptureManager::Instance().GetGtController().OnGameThreadCallback(false, nowSec);
        CaptureManager::Instance().GetCamSeqController().OnGameThreadTick(
            CaptureManager::Instance().GetGtController().GetCurrentWorldGeneration(), observedNewFrame, nowSec);
    } catch (...) {
    }
}

void DispatchModCamSeqPePre(const std::shared_ptr<ModCallbackGate>& gate, void* obj, void* uFn, void* parms) {
    if (tl_inReflectionCall) return;
    ScopedGtCallback guard(gate);
    if (!guard.active) return;
    try {
        if (!VerifyCallbackThreadIsGameThread(*gate, true)) return;
        CaptureManager::Instance().GetCamSeqController().OnProcessEventPreFast(obj, uFn, parms);
    } catch (...) {
    }
}

void DispatchModCamSeqPePost(const std::shared_ptr<ModCallbackGate>& gate, void* obj, void* uFn, void* parms) {
    if (tl_inReflectionCall) return;
    ScopedGtCallback guard(gate);
    if (!guard.active) return;
    try {
        if (!VerifyCallbackThreadIsGameThread(*gate, true)) return;
        CaptureManager::Instance().GetCamSeqController().OnProcessEventPostFast(obj, uFn, parms);
    } catch (...) {
    }
}

uint8_t* ExtractScriptFrameParms(const std::shared_ptr<ModCallbackGate>& gate, const RC::Unreal::UnrealScriptFunctionCallableContext& ctx) {
    if (!gate || !ctx.theStack || !gate->fframeLocals) return nullptr;
    try {
        uint8_t** pLocals = gate->fframeLocals(ctx.theStack);
        return pLocals ? *pLocals : nullptr;
    } catch (...) {
        return nullptr;
    }
}

void DispatchModCamSeqScriptPre(
    const std::shared_ptr<ModCallbackGate>& gate, void* uFn, RC::Unreal::UnrealScriptFunctionCallableContext& ctx)
{
    if (tl_inReflectionCall || !uFn) return;
    ScopedGtCallback guard(gate);
    if (!guard.active) return;
    try {
        if (!VerifyCallbackThreadIsGameThread(*gate, true)) return;
        uint8_t* parms = ExtractScriptFrameParms(gate, ctx);
        CaptureManager::Instance().GetCamSeqController().OnScriptFunctionPreFast(ctx.context, uFn, parms);
    } catch (...) {
    }
}

void DispatchModCamSeqScriptPost(
    const std::shared_ptr<ModCallbackGate>& gate, void* uFn, RC::Unreal::UnrealScriptFunctionCallableContext& ctx)
{
    if (tl_inReflectionCall || !uFn) return;
    ScopedGtCallback guard(gate);
    if (!guard.active) return;
    try {
        if (!VerifyCallbackThreadIsGameThread(*gate, true)) return;
        uint8_t* parms = ExtractScriptFrameParms(gate, ctx);
        CaptureManager::Instance().GetCamSeqController().OnScriptFunctionPostFast(ctx.context, uFn, parms, ctx.result);
    } catch (...) {
    }
}

HMODULE LocateUe4ssHostModule(const void* callerRetAddr, const std::wstring& modRoot) {
    auto hasBaseSymbols = [](HMODULE h) -> bool {
        return h != nullptr &&
               GetProcAddress(h, Syms::kCppUserModBaseCtor) != nullptr &&
               GetProcAddress(h, Syms::kCppUserModBaseDtor) != nullptr;
    };

    if (callerRetAddr) {
        HMODULE hCaller = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(callerRetAddr),
                &hCaller) &&
            hasBaseSymbols(hCaller))
        {
            return hCaller;
        }
    }

    if (!modRoot.empty()) {
        std::wstring root = modRoot;
        size_t ms = root.find(L"\\Mods\\");
        if (ms != std::wstring::npos) {
            std::wstring ue4ssPath = root.substr(0, ms) + L"\\UE4SS.dll";
            HMODULE hByPath = nullptr;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, ue4ssPath.c_str(), &hByPath) &&
                hasBaseSymbols(hByPath))
            {
                return hByPath;
            }
        }
    }

    HMODULE hDefault = GetModuleHandleW(L"UE4SS.dll");
    if (hasBaseSymbols(hDefault)) return hDefault;
    return nullptr;
}

// Unified PE64 ABI verifier used identically by BOTH live `start_mod` (mapped image) AND offline `VerifyUe4ssPeFileOffline` (raw file bytes).
// ZERO mock exemptions, strict section bounds, export-forwarder rejection, executable-section check, and dynamic N-slot vtable verification!
Ue4ssHostAbiCheckResult AnalyzeHostPeImage(
    const uint8_t*       imageBytes,
    size_t               imageLen,
    bool                 isMappedInMemory,
    uint64_t             runtimeBaseVa,
    uint64_t&            outBaseVtableVa,
    VerifiedHostExports* outVerifiedExports = nullptr)
{
    Ue4ssHostAbiCheckResult res{};
    outBaseVtableVa = 0;
    if (outVerifiedExports) *outVerifiedExports = VerifiedHostExports{};

    if (!imageBytes || imageLen < sizeof(IMAGE_DOS_HEADER) + sizeof(IMAGE_NT_HEADERS64)) {
        res.detail = "invalid_pe_size";
        return res;
    }

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(imageBytes);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > imageLen)
    {
        res.detail = "invalid_pe_dos_header";
        return res;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(imageBytes + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        res.detail = "invalid_pe64_nt_header";
        return res;
    }

    const uint16_t numSecs = nt->FileHeader.NumberOfSections;
    const auto* secs = IMAGE_FIRST_SECTION(nt);
    const size_t secTableEnd = static_cast<size_t>(reinterpret_cast<const uint8_t*>(secs + numSecs) - imageBytes);
    if (numSecs == 0 || secTableEnd > imageLen) {
        res.detail = "corrupt_pe_section_table";
        return res;
    }

    const uint64_t imgBase = isMappedInMemory ? runtimeBaseVa : nt->OptionalHeader.ImageBase;
    const uint64_t imgSize = nt->OptionalHeader.SizeOfImage;
    if (isMappedInMemory && imgSize > imageLen) {
        // `imageLen` passed for mapped image equals SizeOfImage
        res.detail = "invalid_mapped_image_size";
        return res;
    }

    auto rvaToPtr = [&](uint32_t rva, size_t needBytes, uint32_t* outSecChars = nullptr) -> const uint8_t* {
        if (needBytes == 0) needBytes = 1;
        for (uint16_t i = 0; i < numSecs; ++i) {
            const uint32_t secVa = secs[i].VirtualAddress;
            const uint32_t secVsz = secs[i].Misc.VirtualSize ? secs[i].Misc.VirtualSize : secs[i].SizeOfRawData;
            if (isMappedInMemory) {
                if (rva >= secVa && static_cast<uint64_t>(rva - secVa) + needBytes <= secVsz &&
                    static_cast<uint64_t>(rva) + needBytes <= imageLen)
                {
                    if (outSecChars) *outSecChars = secs[i].Characteristics;
                    return imageBytes + rva;
                }
            } else {
                const uint32_t rawLimit = std::min<uint32_t>(secVsz, static_cast<uint32_t>(secs[i].SizeOfRawData));
                if (rva >= secVa && static_cast<uint64_t>(rva - secVa) + needBytes <= rawLimit) {
                    const uint64_t fileOff = static_cast<uint64_t>(secs[i].PointerToRawData) + (rva - secVa);
                    if (fileOff + needBytes <= imageLen) {
                        if (outSecChars) *outSecChars = secs[i].Characteristics;
                        return imageBytes + fileOff;
                    }
                }
            }
        }
        return nullptr;
    };

    auto isExecutableRva = [&](uint32_t rva, size_t needBytes = 4) -> bool {
        uint32_t chars = 0;
        return rvaToPtr(rva, needBytes, &chars) != nullptr && ((chars & IMAGE_SCN_MEM_EXECUTE) != 0);
    };

    auto isReadOnlyDataRva = [&](uint32_t rva, size_t needBytes) -> bool {
        uint32_t chars = 0;
        return rvaToPtr(rva, needBytes, &chars) != nullptr &&
               ((chars & IMAGE_SCN_MEM_READ) != 0) && ((chars & IMAGE_SCN_MEM_WRITE) == 0);
    };

    // Bounded C-string validator: verifies NUL termination within BOTH the containing section AND `imageLen`!
    auto rvaToCStr = [&](uint32_t rva, size_t maxScan = 4096) -> const char* {
        for (uint16_t i = 0; i < numSecs; ++i) {
            const uint32_t secVa  = secs[i].VirtualAddress;
            const uint32_t secVsz = secs[i].Misc.VirtualSize ? secs[i].Misc.VirtualSize : secs[i].SizeOfRawData;
            if (isMappedInMemory) {
                if (rva >= secVa && static_cast<uint64_t>(rva - secVa) < secVsz && rva < imageLen) {
                    const size_t secAvail = static_cast<size_t>(secVsz - (rva - secVa));
                    const size_t imgAvail = imageLen - rva;
                    const size_t avail    = std::min<size_t>({ maxScan, secAvail, imgAvail });
                    const char* ptr       = reinterpret_cast<const char*>(imageBytes + rva);
                    if (avail > 0 && std::memchr(ptr, '\0', avail) != nullptr) {
                        return ptr;
                    }
                    return nullptr;
                }
            } else {
                const uint32_t rawLimit = std::min<uint32_t>(secVsz, static_cast<uint32_t>(secs[i].SizeOfRawData));
                if (rva >= secVa && static_cast<uint64_t>(rva - secVa) < rawLimit) {
                    const uint64_t fileOff = static_cast<uint64_t>(secs[i].PointerToRawData) + (rva - secVa);
                    if (fileOff < imageLen) {
                        const size_t secAvail = static_cast<size_t>(rawLimit - (rva - secVa));
                        const size_t imgAvail = static_cast<size_t>(imageLen - fileOff);
                        const size_t avail    = std::min<size_t>({ maxScan, secAvail, imgAvail });
                        const char* ptr       = reinterpret_cast<const char*>(imageBytes + fileOff);
                        if (avail > 0 && std::memchr(ptr, '\0', avail) != nullptr) {
                            return ptr;
                        }
                        return nullptr;
                    }
                }
            }
        }
        return nullptr;
    };

    // 1. Verify PE CRT imports (/MD Release or Debug match)
    const auto& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    const auto* impDesc = (impDir.VirtualAddress != 0)
        ? reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(rvaToPtr(impDir.VirtualAddress, sizeof(IMAGE_IMPORT_DESCRIPTOR)))
        : nullptr;
    if (!impDesc) {
        res.detail = "missing_pe_import_directory";
        return res;
    }
    bool sawRelMsvcp = false, sawRelVc = false, sawDbgMsvcp = false, sawDbgVc = false;
    for (uint32_t idx = 0; idx < 512; ++idx) {
        const auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
            rvaToPtr(impDir.VirtualAddress + idx * static_cast<uint32_t>(sizeof(IMAGE_IMPORT_DESCRIPTOR)),
                     sizeof(IMAGE_IMPORT_DESCRIPTOR)));
        if (!d || d->Name == 0) break;
        const char* dllName = rvaToCStr(d->Name);
        if (!dllName) {
            res.detail = "corrupt_pe_unterminated_import_name";
            return res;
        }
        if (ASCIIEqualsIgnoreCase(dllName, "MSVCP140.dll"))    sawRelMsvcp = true;
        if (ASCIIEqualsIgnoreCase(dllName, "VCRUNTIME140.dll")) sawRelVc = true;
        if (ASCIIEqualsIgnoreCase(dllName, "MSVCP140D.dll"))   sawDbgMsvcp = true;
        if (ASCIIEqualsIgnoreCase(dllName, "VCRUNTIME140D.dll")) sawDbgVc = true;
    }
#ifdef _DEBUG
    if (!(sawDbgMsvcp && sawDbgVc && !sawRelMsvcp)) {
        res.detail = "crt_mismatch_expected_debug_md";
        return res;
    }
#else
    if (!(sawRelMsvcp && sawRelVc && !sawDbgMsvcp && !sawDbgVc)) {
        res.detail = (sawDbgMsvcp || sawDbgVc) ? "crt_mismatch_host_is_debug_md" : "crt_mismatch_host_missing_release_md";
        return res;
    }
#endif

    // 2. Parse Export Directory with forwarder detection
    const auto& expDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    const auto* exp = (expDir.VirtualAddress != 0 && expDir.Size >= sizeof(IMAGE_EXPORT_DIRECTORY))
        ? reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(rvaToPtr(expDir.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY)))
        : nullptr;
    if (!exp) {
        res.detail = "missing_pe_export_directory";
        return res;
    }
    const auto* nameRvas = reinterpret_cast<const uint32_t*>(rvaToPtr(exp->AddressOfNames, exp->NumberOfNames * 4ULL));
    const auto* ords     = reinterpret_cast<const uint16_t*>(rvaToPtr(exp->AddressOfNameOrdinals, exp->NumberOfNames * 2ULL));
    const auto* funcRvas = reinterpret_cast<const uint32_t*>(rvaToPtr(exp->AddressOfFunctions, exp->NumberOfFunctions * 4ULL));
    if (!nameRvas || !ords || !funcRvas) {
        res.detail = "corrupt_pe_export_tables";
        return res;
    }

    auto isForwarderRva = [&](uint32_t rva) -> bool {
        return rva >= expDir.VirtualAddress && rva < expDir.VirtualAddress + expDir.Size;
    };

    bool exportTableCorruptString = false;
    auto findExportRva = [&](const char* targetName, uint32_t& outRva) -> bool {
        uint32_t lo = 0, hi = exp->NumberOfNames;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            const char* nm = rvaToCStr(nameRvas[mid]);
            if (!nm) {
                exportTableCorruptString = true;
                return false;
            }
            int cmp = std::strcmp(nm, targetName);
            if (cmp == 0) {
                uint16_t ord = ords[mid];
                if (ord >= exp->NumberOfFunctions) return false;
                uint32_t rva = funcRvas[ord];
                if (rva == 0 || isForwarderRva(rva)) return false; // Reject forwarded symbols!
                outRva = rva;
                return true;
            }
            if (cmp < 0) lo = mid + 1;
            else hi = mid;
        }
        return false;
    };

    uint32_t regInitRva = 0, isInitRva = 0, isEngTickRva = 0;
    const bool regInitValid = findExportRva(Syms::kRegisterOnUnrealInit, regInitRva) && isExecutableRva(regInitRva, 4);
    const bool isInitValid  = findExportRva(Syms::kIsUe4ssInitialized, isInitRva) && isExecutableRva(isInitRva, 4);
    const bool isEngValid   = findExportRva(Syms::kIsEngineTickAvailable, isEngTickRva) && isExecutableRva(isEngTickRva, 4);
    if (exportTableCorruptString) {
        res.detail = "corrupt_pe_unterminated_export_name";
        return res;
    }
    res.hasRegisterOnUnrealInit = regInitValid;
    res.hasIsUe4ssInitialized   = isInitValid;
    if (outVerifiedExports) {
        outVerifiedExports->regOnUnrealInitRva   = regInitValid ? regInitRva : 0;
        outVerifiedExports->isUe4ssInitRva       = isInitValid ? isInitRva : 0;
        outVerifiedExports->isEngineTickAvailRva = isEngValid ? isEngTickRva : 0;
    }

    // 3. Collect all non-forwarded `CppUserModBase` virtual method exports to determine exact vtable length `N`!
    uint32_t ctorRva = 0, dtorRva = 0, onUpdateRva = 0, onUnrealInitRva = 0;
    if (!findExportRva(Syms::kCppUserModBaseCtor, ctorRva) ||
        !findExportRva(Syms::kCppUserModBaseDtor, dtorRva) ||
        !findExportRva(Syms::kCppUserModBaseOnUpdate, onUpdateRva) ||
        !findExportRva(Syms::kCppUserModBaseOnUnrealInit, onUnrealInitRva))
    {
        res.detail = exportTableCorruptString ? "corrupt_pe_unterminated_export_name" : "missing_cppusermodbase_core_exports";
        return res;
    }

    if (!isExecutableRva(ctorRva, 64) || !isExecutableRva(dtorRva, 16) ||
        !isExecutableRva(onUpdateRva, 1) || !isExecutableRva(onUnrealInitRva, 1))
    {
        res.detail = "cppusermodbase_exports_not_in_executable_section";
        return res;
    }
    if (outVerifiedExports) {
        outVerifiedExports->baseCtorRva = ctorRva;
        outVerifiedExports->baseDtorRva = dtorRva;
    }

    uint32_t exportedVirtCount = 0;
    std::vector<uint32_t> nonDtorVirtualRvas;
    nonDtorVirtualRvas.reserve(32);
    for (uint32_t i = 0; i < exp->NumberOfNames; ++i) {
        const char* nm = rvaToCStr(nameRvas[i]);
        if (!nm) {
            res.detail = "corrupt_pe_unterminated_export_name";
            return res;
        }
        const bool isDtor = (std::strcmp(nm, Syms::kCppUserModBaseDtor) == 0);
        const bool isNonDtorVirt = (!isDtor && nm[0] == '?' && std::strstr(nm, "@CppUserModBase@RC@@UEAA") != nullptr);
        if (!isDtor && !isNonDtorVirt) continue;
        uint16_t ord = ords[i];
        if (ord >= exp->NumberOfFunctions) continue;
        uint32_t frva = funcRvas[ord];
        if (frva == 0 || isForwarderRva(frva) || !isExecutableRva(frva, 1)) {
            res.detail = "cppusermodbase_virtual_export_invalid_or_forwarded";
            return res;
        }
        ++exportedVirtCount;
        if (isNonDtorVirt) {
            nonDtorVirtualRvas.push_back(frva);
        }
    }

    if (exportedVirtCount < abi::kMinModVtableSlots || exportedVirtCount > abi::kMaxModVtableSlots) {
        res.detail = "cppusermodbase_vtable_slot_count_out_of_profile_range:" + std::to_string(exportedVirtCount);
        return res;
    }

    // 4. Verify `??0CppUserModBase@RC@@QEAA@XZ` machine code & extract its `.rdata` vtable RVA
    const uint8_t* ctorPtr = rvaToPtr(ctorRva, 160);
    if (!ctorPtr) {
        res.detail = "cppusermodbase_ctor_unreadable";
        return res;
    }
    uint32_t vtRva = 0;
    std::string ctorErr;
    if (!VerifyCppUserModBaseCtorBytes(ctorPtr, 160, ctorRva, imgSize, vtRva, ctorErr)) {
        res.detail = ctorErr;
        return res;
    }

    // 5. Verify vtable resides in read-only data, every slot [0..N-1] is executable,
    //    slot[1]==on_update, slot[2]==on_unreal_init, every slot[1..N-1] matches an exported virtual method,
    //    and slot[N] (if readable) is NOT an exported CppUserModBase virtual method!
    const size_t vtBytes = static_cast<size_t>(exportedVirtCount) * sizeof(uint64_t);
    if (!isReadOnlyDataRva(vtRva, vtBytes)) {
        res.detail = "cppusermodbase_vtable_not_in_readonly_section";
        return res;
    }
    const auto* origVt = reinterpret_cast<const uint64_t*>(rvaToPtr(vtRva, vtBytes));
    if (!origVt) {
        res.detail = "cppusermodbase_vtable_unreadable";
        return res;
    }

    auto vaToRvaChecked = [&](uint64_t va, uint32_t& outRva) -> bool {
        if (va < imgBase || va >= imgBase + imgSize) return false;
        outRva = static_cast<uint32_t>(va - imgBase);
        return true;
    };

    uint32_t slot0Rva = 0;
    if (!vaToRvaChecked(origVt[0], slot0Rva) || !isExecutableRva(slot0Rva, 4)) {
        res.detail = "cppusermodbase_vtable_slot0_not_executable";
        return res;
    }

    auto isKnownNonDtorVirtRva = [&](uint32_t rva) -> bool {
        return std::find(nonDtorVirtualRvas.begin(), nonDtorVirtualRvas.end(), rva) != nonDtorVirtualRvas.end();
    };

    for (uint32_t i = 1; i < exportedVirtCount; ++i) {
        uint32_t slotRva = 0;
        if (!vaToRvaChecked(origVt[i], slotRva) || !isExecutableRva(slotRva, 1)) {
            res.detail = "cppusermodbase_vtable_slot_not_executable:" + std::to_string(i);
            return res;
        }
        if (!isKnownNonDtorVirtRva(slotRva)) {
            res.detail = "cppusermodbase_vtable_slot_not_exported_virtual:" + std::to_string(i);
            return res;
        }
        if (i == abi::kSlotOnUpdate && slotRva != onUpdateRva) {
            res.detail = "cppusermodbase_vtable_slot1_not_on_update";
            return res;
        }
        if (i == abi::kSlotOnUnrealInit && slotRva != onUnrealInitRva) {
            res.detail = "cppusermodbase_vtable_slot2_not_on_unreal_init";
            return res;
        }
    }

    // Boundary check at slot[N]: ensure vtable does not continue with another CppUserModBase virtual method!
    if (const auto* pastEnd = reinterpret_cast<const uint64_t*>(rvaToPtr(vtRva + static_cast<uint32_t>(vtBytes), 8))) {
        uint32_t pastRva = 0;
        if (vaToRvaChecked(*pastEnd, pastRva) && isKnownNonDtorVirtRva(pastRva)) {
            res.detail = "cppusermodbase_vtable_length_exceeds_exported_virtuals";
            return res;
        }
    }

    outBaseVtableVa         = imgBase + vtRva;
    if (outVerifiedExports) {
        outVerifiedExports->baseVtableRva = vtRva;
    }
    res.verifiedVtableSlots = exportedVirtCount;
    res.loadAbiOk           = true;
    res.bridgeLevel         = 1;

    // 6. Verify Level 2 reflection, weak-ptr, thread-identity & callback symbols (all non-forwarded + executable)
    for (const char* sym : kRequiredLevel2Symbols) {
        uint32_t symRva = 0;
        if (!findExportRva(sym, symRva) || !isExecutableRva(symRva, 1)) {
            res.detail = exportTableCorruptString
                ? "corrupt_pe_unterminated_export_name"
                : (std::string("level1_missing_reflection_symbol:") + sym);
            return res;
        }
        if (outVerifiedExports) {
            outVerifiedExports->level2Rvas[sym] = symRva;
        }
    }

    uint32_t fcoRva = 0;
    findExportRva(Syms::kFCallbackOptionsCtor, fcoRva);
    const uint8_t* fcoPtr = rvaToPtr(fcoRva, 96);
    std::string fcoErr;
    if (!fcoPtr || !VerifyFCallbackOptionsCtorBytes(fcoPtr, 96, fcoErr)) {
        res.detail = fcoErr.empty() ? "fcallbackoptions_ctor_unreadable" : fcoErr;
        return res;
    }

    res.level2ReflectionOk = true;
    res.bridgeLevel        = 2;
    res.detail             = "verified_ue4ss_md_level2";

    static const char* const kOptionalCamSeqSymbols[] = {
        Syms::kRegProcessEventPostId,
        Syms::kFNameCtorW,
        Syms::kFNameToString,
        Syms::kUObjectGetInternalIndex,
        Syms::kFUObjectItemGetSerial,
        Syms::kUObjectGlobalsRegHook,
        Syms::kUObjectGlobalsUnregHook,
        Syms::kFFrameLocals,
    };
    for (const char* sym : kOptionalCamSeqSymbols) {
        if (!sym || !sym[0]) continue;
        uint32_t symRva = 0;
        if (findExportRva(sym, symRva) && isExecutableRva(symRva, 1) && outVerifiedExports) {
            outVerifiedExports->optionalRvas[sym] = symRva;
        }
    }
    return res;
}

Ue4ssHostAbiCheckResult VerifyLiveHostAbi(HMODULE hHost, uint64_t& outBaseVtableVa, VerifiedHostExports& outVerifiedExports) {
    Ue4ssHostAbiCheckResult res{};
    outBaseVtableVa    = 0;
    outVerifiedExports = VerifiedHostExports{};
    if (!hHost) {
        res.detail = "ue4ss_host_module_not_found";
        return res;
    }
    const auto* base = reinterpret_cast<const uint8_t*>(hHost);
    const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 4096) {
        res.detail = "invalid_pe_dos_header";
        return res;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        res.detail = "invalid_pe64_nt_header";
        return res;
    }
    return AnalyzeHostPeImage(
        base,
        nt->OptionalHeader.SizeOfImage,
        true,
        reinterpret_cast<uint64_t>(base),
        outBaseVtableVa,
        &outVerifiedExports);
}

struct DeferredTeardownPacket {
    std::shared_ptr<ModBridgeRuntime> runtime;
    UECaptureMod*                     mod              = nullptr;
    uint32_t                          deleteFlags      = 0;
    ActiveTeardownTicket              ticket;
    bool                              isDirectShutdown = false;
};

void FinalizeRuntimeUnregisterAndFree(
    std::shared_ptr<ModBridgeRuntime> runtime,
    UECaptureMod*                     mod,
    uint32_t                          deleteFlags,
    bool                              isDirectShutdown)
{
    bool allUnregOk = true;
    bool drainedOk  = true;

    if (runtime) {
        std::lock_guard ulock(runtime->unregMu);
        auto gate = runtime->gate;
        gate->accepting.store(false, std::memory_order_seq_cst);

        // Strictly verify EVERY `UnregisterCallback(id)` return value (atomic exchange prevents double-unregister)!
        if (uint64_t id = runtime->engineTickCbId.exchange(0, std::memory_order_acq_rel)) {
            bool ok = runtime->api.unregisterCallback && runtime->api.unregisterCallback(id);
            allUnregOk &= ok;
            if (!ok) runtime->engineTickCbId.store(id, std::memory_order_release);
        }
        if (uint64_t id = runtime->viewportTickCbId.exchange(0, std::memory_order_acq_rel)) {
            bool ok = runtime->api.unregisterCallback && runtime->api.unregisterCallback(id);
            allUnregOk &= ok;
            if (!ok) runtime->viewportTickCbId.store(id, std::memory_order_release);
        }
        if (uint64_t id = runtime->processEventCbId.exchange(0, std::memory_order_acq_rel)) {
            bool ok = runtime->api.unregisterCallback && runtime->api.unregisterCallback(id);
            allUnregOk &= ok;
            if (!ok) runtime->processEventCbId.store(id, std::memory_order_release);
        }
        {
            std::lock_guard chLock(runtime->camSeqHookMu);
            if (uint64_t preId = runtime->camSeqPePreId.exchange(0, std::memory_order_acq_rel)) {
                bool ok = runtime->api.unregisterCallback && runtime->api.unregisterCallback(preId);
                allUnregOk &= ok;
                if (!ok) runtime->camSeqPePreId.store(preId, std::memory_order_release);
            }
            if (uint64_t postId = runtime->camSeqPePostId.exchange(0, std::memory_order_acq_rel)) {
                bool ok = runtime->api.unregisterCallback && runtime->api.unregisterCallback(postId);
                allUnregOk &= ok;
                if (!ok) runtime->camSeqPePostId.store(postId, std::memory_order_release);
            }
            if (!runtime->camSeqScriptHooks.empty()) {
                runtime->camSeqScriptHooksDesired.store(false, std::memory_order_release);
                if (!isDirectShutdown && IsRuntimeOnGameThread(*runtime)) {
                    UnregisterCamSeqScriptHooksOnGtLocked(*runtime, true);
                }
                if (!runtime->camSeqScriptHooks.empty()) {
                    allUnregOk = false;
                    g_hasQuarantinedScriptHooks.store(true, std::memory_order_release);
                }
            }
        }

        // Wait up to 3000ms for all in-flight callbacks to exit.
        for (int i = 0; i < 1500 && gate->inFlight.load(std::memory_order_seq_cst) != 0; ++i) {
            Sleep(2);
        }
        drainedOk = (gate->inFlight.load(std::memory_order_seq_cst) == 0);

        if (drainedOk) {
            // Owner-checked detach preserves any un-restored engine / cam-seq baseline across reload
            // and never touches a newer mod instance's reflection adapter or calls ProcessEvent off-GT.
            CaptureManager::Instance().DetachEngineReflection(runtime->reflection.get(), runtime->reflection.get(), false);
            if (allUnregOk) {
                runtime->wedgedInFlight.store(false, std::memory_order_release);
                std::lock_guard qlock(g_quarantineMutex);
                RefreshUndrainedQuarantineFlagLocked();
            }
        } else {
            runtime->wedgedInFlight.store(true, std::memory_order_release);
            g_hasUndrainedInFlightQuarantine.store(true, std::memory_order_release);
        }

        if (allUnregOk && drainedOk) {
            if (!runtime->quarantinedPushed.load(std::memory_order_acquire)) {
                runtime->reflection.reset();
            }
        } else {
            // Quarantine runtime (and its Ue4ssReflectionApi / live ScriptHook IDs) so an un-drained callback
            // or still-registered ScriptHook can NEVER UAF or lose its host unregister IDs!
            PushQuarantinedRuntimeUnique(runtime);
            AppendBootLog(runtime->modRoot,
                "[UECapture] Quarantined bridge runtime during unload (allUnregOk=" +
                std::string(allUnregOk ? "true" : "false") + ", drainedOk=" +
                std::string(drainedOk ? "true" : "false") +
                ", pendingScriptHooks=" + std::to_string(runtime->camSeqScriptHooks.size()) + ")");
        }
    }

    if (isDirectShutdown) {
        Ue4ssBridge::Instance().OnDirectShutdownDetached(
            (allUnregOk && drainedOk) ? "capture_shutdown_gt_detached" : "capture_shutdown_quarantined");
    } else {
        const bool restorePending = CaptureManager::Instance().GetGtController().HasSavedOrDeferredState();
        std::string finalDiag = (allUnregOk && drainedOk) ? "mod_uninstalled" : "mod_uninstalled_quarantined";
        if (restorePending) {
            finalDiag += ":restore_pending";
        }
        bool stillNoActiveMod = false;
        {
            std::lock_guard lock(g_modMutex);
            if (g_activeMod == nullptr) {
                g_bridgeDiag     = finalDiag;
                stillNoActiveMod = true;
            }
        }
        if (stillNoActiveMod) {
            CaptureManager::Instance().SetHostBridgeMetadata(false, 0, finalDiag);
        }
    }

    if (mod) {
        if (mod->api.baseDtor) {
            mod->api.baseDtor(&mod->base);
        }
        if ((deleteFlags & 1u) != 0) {
            delete mod;
        }
    }
}

DWORD WINAPI DeferredTeardownThreadProc(LPVOID param) {
    std::unique_ptr<DeferredTeardownPacket> pkt(static_cast<DeferredTeardownPacket*>(param));
    if (pkt && pkt->runtime && pkt->runtime->gate) {
        // Wait briefly for the originating callback frame on the GT stack to unwind before invoking
        // host `UnregisterCallback` (avoiding `WaitForExecutorsToFinish` self-deadlock!).
        for (int i = 0; i < 1500 && pkt->runtime->gate->inFlight.load(std::memory_order_seq_cst) != 0; ++i) {
            Sleep(2);
        }
    }
    if (pkt) {
        if (!pkt->isDirectShutdown) {
            CaptureManager::Instance().WaitUnloadSessionDrain(5000);
        }
        FinalizeRuntimeUnregisterAndFree(
            std::move(pkt->runtime), pkt->mod, pkt->deleteFlags, pkt->isDirectShutdown);
        pkt->ticket.Release();
    }
    g_pendingDeferredTeardowns.fetch_sub(1, std::memory_order_release);
    return 0;
}

} // namespace

// --- Offline Pure-Bytes PE Analyzer (Exact Same Unified Engine as Live Gate, Zero Code Execution!) ---

Ue4ssHostAbiCheckResult VerifyUe4ssPeFileOffline(const wchar_t* ue4ssDllPath) {
    Ue4ssHostAbiCheckResult res{};
    if (!ue4ssDllPath || !ue4ssDllPath[0]) {
        res.detail = "empty_path";
        return res;
    }

    HANDLE hf = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 20; ++attempt) {
        hf = CreateFileW(ue4ssDllPath, GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) break;
        const DWORD err = GetLastError();
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) break;
        Sleep(25);
    }
    if (hf == INVALID_HANDLE_VALUE) {
        res.detail = "cannot_open_file";
        return res;
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(hf, &sz) || sz.QuadPart < 4096 || sz.QuadPart > 256LL * 1024 * 1024) {
        CloseHandle(hf);
        res.detail = "invalid_file_size";
        return res;
    }
    std::vector<uint8_t> data(static_cast<size_t>(sz.QuadPart));
    DWORD totalRead = 0;
    while (totalRead < data.size()) {
        DWORD chunk = 0;
        if (!ReadFile(hf, data.data() + totalRead, static_cast<DWORD>(data.size() - totalRead), &chunk, nullptr) || chunk == 0) {
            break;
        }
        totalRead += chunk;
    }
    CloseHandle(hf);
    if (totalRead != data.size()) {
        res.detail = "short_read";
        return res;
    }

    uint64_t vtVa = 0;
    return AnalyzeHostPeImage(data.data(), data.size(), false, 0, vtVa);
}

// --- Live Ue4ssBridge Implementation ---

Ue4ssBridge& Ue4ssBridge::Instance() {
    static Ue4ssBridge s_inst;
    return s_inst;
}

void* Ue4ssBridge::StartMod(const void* callerRetAddr) {
    // Serialize hot-reload strictly behind any in-progress old Mod teardown (including `CreateThread`-failure
    // fallback entries drained asynchronously on `CaptureManager::WorkerThreadProc`!).
    // `StartMod()` NEVER invokes host `UnregisterCallback()` synchronously on its own thread, so `waitBudgetMs`
    // strictly bounds startup even if the host executor is still blocked inside `WaitForExecutorsToFinish()`!
    {
        const uint32_t waitBudgetMs = g_startModTeardownWaitMs.load(std::memory_order_acquire);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitBudgetMs);
        std::unique_lock tlock(g_teardownSyncMu);
        while (g_activeModTeardowns > 0) {
            if (tl_inUe4ssCallbackDepth > 0) {
                tlock.unlock();
                std::lock_guard lock(g_modMutex);
                g_bridgeDiag = "start_mod_refused_reentrant_during_teardown";
                return nullptr;
            }
            if (HasReadyFallbackTeardownLocked()) {
                if (CaptureManager::Instance().HasRunningWorkerThread()) {
                    CaptureManager::Instance().WakeWorker();
                } else if (!g_fallbackTeardowns.empty()) {
                    // Fallback if no background worker is running (e.g. direct shutdown occurred earlier):
                    // dispatch an async helper thread so `StartMod()` STILL stays strictly bounded by `deadline`!
                    for (auto it = g_fallbackTeardowns.begin(); it != g_fallbackTeardowns.end(); ++it) {
                        if (!it->runtime || !it->runtime->gate ||
                            it->runtime->gate->inFlight.load(std::memory_order_seq_cst) == 0)
                        {
                            auto* pkt = new DeferredTeardownPacket{
                                std::move(it->runtime), it->mod, it->deleteFlags, std::move(it->ticket)
                            };
                            g_fallbackTeardowns.erase(it);
                            if (g_fallbackTeardowns.empty()) {
                                g_hasFallbackTeardowns.store(false, std::memory_order_release);
                            }
                            g_pendingDeferredTeardowns.fetch_add(1, std::memory_order_acq_rel);
                            HANDLE hRetry = CreateThread(nullptr, 0, DeferredTeardownThreadProc, pkt, 0, nullptr);
                            if (hRetry) {
                                CloseHandle(hRetry);
                            } else {
                                g_pendingDeferredTeardowns.fetch_sub(1, std::memory_order_release);
                                g_fallbackTeardowns.push_back(FallbackTeardownEntry{
                                    std::move(pkt->runtime), pkt->mod, pkt->deleteFlags, std::move(pkt->ticket)
                                });
                                g_hasFallbackTeardowns.store(true, std::memory_order_release);
                                delete pkt;
                            }
                            break;
                        }
                    }
                }
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                tlock.unlock();
                std::lock_guard lock(g_modMutex);
                g_bridgeDiag = "start_mod_refused_previous_instance_still_draining";
                return nullptr;
            }
            g_teardownSyncCv.wait_until(tlock, deadline, []() {
                return g_activeModTeardowns == 0;
            });
        }
    }

    std::lock_guard lifeLock(g_lifecycleMutex);
    {
        std::lock_guard tlock(g_teardownSyncMu);
        if (g_activeModTeardowns > 0) {
            std::lock_guard lock(g_modMutex);
            g_bridgeDiag = "start_mod_refused_previous_instance_still_draining";
            return nullptr;
        }
    }
    if (g_hasUndrainedInFlightQuarantine.load(std::memory_order_acquire)) {
        bool stillWedged = true;
        {
            std::lock_guard qlock(g_quarantineMutex);
            stillWedged = RefreshUndrainedQuarantineFlagLocked();
        }
        if (stillWedged) {
            std::lock_guard lock(g_modMutex);
            g_bridgeDiag = "start_mod_refused_prior_gt_callback_still_wedged";
            return nullptr;
        }
    }

    std::wstring modRoot = ResolveSelfModRootDir();
    HMODULE hHost = LocateUe4ssHostModule(callerRetAddr, modRoot);

    uint64_t baseVtableVa = 0;
    VerifiedHostExports verifiedExports{};
    Ue4ssHostAbiCheckResult check = VerifyLiveHostAbi(hHost, baseVtableVa, verifiedExports);

    if (!check.loadAbiOk) {
        std::lock_guard lock(g_modMutex);
        g_bridgeDiag = "start_mod_aborted_unverified_abi:" + check.detail;
        m_hostLoaded.store(false, std::memory_order_release);
        m_bridgeLevel.store(0, std::memory_order_release);
        AppendBootLog(modRoot, "[UECapture] Refused start_mod on unverified UE4SS host ABI: " + check.detail);
        return nullptr;
    }

    auto* mod = new UECaptureMod();
    mod->modRoot            = modRoot;
    mod->abiCheck           = check;
    mod->verifiedExports    = verifiedExports;
    mod->api.hHost          = hHost;
    mod->runtime            = std::make_shared<ModBridgeRuntime>();
    mod->runtime->modRoot   = modRoot;
    mod->runtime->api.hHost = hHost;
    // Strictly bind ALL core & optional exports from gate-verified RVAs (NEVER re-query GetProcAddress!).
    if (!mod->api.BindCoreFromVerified(hHost, verifiedExports)) {
        delete mod;
        std::lock_guard lock(g_modMutex);
        g_bridgeDiag = "start_mod_aborted_verified_rva_bind_failed";
        return nullptr;
    }
    mod->runtime->api = mod->api;

    // F-P2-06: Initialize CaptureManager BEFORE constructing CppUserModBase or publishing g_activeMod;
    // if a prior deferred shutdown is still draining an old provider/thread, refuse start_mod cleanly!
    const bool hostAlreadyInit = (mod->api.isUe4ssInitialized != nullptr) && mod->api.isUe4ssInitialized();
    CaptureManager::Instance().InitializeEarlyFromMod(modRoot.c_str(), hostAlreadyInit);
    if (CaptureManager::Instance().IsShutdownDraining() || !CaptureManager::Instance().IsInitialized()) {
        delete mod;
        std::lock_guard lock(g_modMutex);
        g_bridgeDiag = "start_mod_refused_shutdown_draining";
        AppendBootLog(modRoot, "[UECapture] start_mod refused: prior CaptureManager shutdown is still draining.");
        return nullptr;
    }

    // 1. Construct CppUserModBase via verified host constructor.
    mod->api.baseCtor(&mod->base);

    // 2. Verify runtime constructed vptr matches the exact verified `.rdata` vtable VA AND copy strictly
    //    `check.verifiedVtableSlots` verified slots, overriding ONLY slot[0] & slot[2].
    void** origVt = *reinterpret_cast<void***>(&mod->base);
    if (!origVt ||
        reinterpret_cast<uint64_t>(origVt) != baseVtableVa ||
        check.verifiedVtableSlots < abi::kMinModVtableSlots ||
        check.verifiedVtableSlots > abi::kMaxModVtableSlots)
    {
        mod->api.baseDtor(&mod->base);
        delete mod;
        std::lock_guard lock(g_modMutex);
        g_bridgeDiag = "start_mod_aborted_runtime_vptr_mismatch";
        AppendBootLog(modRoot, "[UECapture] Host CppUserModBase constructor wrote unexpected vtable pointer; aborting.");
        return nullptr;
    }
    for (size_t i = 0; i < check.verifiedVtableSlots; ++i) {
        mod->vtable[i] = origVt[i];
    }
    mod->vtable[abi::kSlotScalarDeletingDtor] = reinterpret_cast<void*>(&UECaptureMod_ScalarDeletingDtor);
    mod->vtable[abi::kSlotOnUnrealInit]       = reinterpret_cast<void*>(&UECaptureMod_OnUnrealInit);
    *reinterpret_cast<void***>(&mod->base)    = mod->vtable;

    // 3. Register callback-style on_unreal_init on builds exposing it (#560411f1 / v4.0.0 / #235d248e).
    if (mod->api.regOnUnrealInit) {
        mod->api.regOnUnrealInit(&mod->base, &UECaptureMod_OnUnrealInit);
    }

    {
        std::lock_guard lock(g_modMutex);
        g_activeMod     = mod;
        g_activeRuntime = mod->runtime;
        g_bridgeDiag    = check.detail;
    }
    m_hostLoaded.store(true, std::memory_order_release);
    m_bridgeLevel.store(1, std::memory_order_release);

    CaptureManager::Instance().SetHostBridgeMetadata(true, 1, check.detail);

    AppendBootLog(modRoot, "[UECapture] start_mod succeeded (profile=" + check.abiProfile +
                           ", vtable_slots=" + std::to_string(check.verifiedVtableSlots) +
                           ", host_already_init=" + std::string(hostAlreadyInit ? "true" : "false") +
                           ", check=" + check.detail + ")");

    if (hostAlreadyInit) {
        ActivateUnrealInitLocked(&mod->base);
    }
    return &mod->base;
}

void Ue4ssBridge::OnUnrealInitInternal(void* modBasePtr) {
    if (!modBasePtr) return;
    {
        std::lock_guard lifeLock(g_lifecycleMutex);
        ActivateUnrealInitLocked(modBasePtr);
    }
    if (g_hasQuarantinedScriptHooks.load(std::memory_order_acquire)) {
        DrainQuarantinedScriptHooksOnGameThread();
    }
}

void Ue4ssBridge::ActivateUnrealInitLocked(void* modBasePtr) {
    if (!modBasePtr) return;
    auto* mod = reinterpret_cast<UECaptureMod*>(modBasePtr);
    if (mod->destroying.load(std::memory_order_acquire)) return;
    std::shared_ptr<ModBridgeRuntime> runtime;
    {
        std::lock_guard lock(g_modMutex);
        if (g_activeMod != mod) return;
        runtime = mod->runtime;
    }
    if (!runtime) return;

    // Serialize with direct `uecap_shutdown()` (`PrepareForDirectCaptureShutdown`): once direct shutdown seals
    // `directShutdownSealed` (or `CaptureManager` is no longer initialized), `on_unreal_init` MUST NOT attach
    // reflection, re-open `gate->accepting`, or register host GT callbacks!
    std::unique_lock<std::timed_mutex> initLock(runtime->initSealMu);
    if (mod->destroying.load(std::memory_order_acquire) ||
        runtime->directShutdownSealed.load(std::memory_order_seq_cst) ||
        !CaptureManager::Instance().IsInitialized() ||
        CaptureManager::Instance().IsShutdownDraining())
    {
        AppendBootLog(mod->modRoot, "[UECapture] OnUnrealInit skipped: runtime already sealed by shutdown/destroy");
        return;
    }

    bool expected = false;
    if (!mod->unrealInitFired.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return; // Deduplicate when both register_on_unreal_init and vtable slot[2] fire!
    }

    CaptureManager::Instance().OnUe4ssUnrealInit();

    if (!mod->abiCheck.level2ReflectionOk || !runtime->api.BindLevel2FromVerified(mod->api.hHost, mod->verifiedExports)) {
        m_bridgeLevel.store(1, std::memory_order_release);
        std::string diag = mod->abiCheck.level2ReflectionOk ? "level1_bind_level2_failed" : mod->abiCheck.detail;
        {
            std::lock_guard lock(g_modMutex);
            g_bridgeDiag = diag;
        }
        CaptureManager::Instance().SetHostBridgeMetadata(true, 1, diag);
        CaptureManager::Instance().SetGameThreadBridgeActive(false);
        AppendBootLog(mod->modRoot, "[UECapture] OnUnrealInit staying at Level 1 (native capture only): " + diag);
        return;
    }

    mod->api = runtime->api;
    runtime->reflection = std::make_unique<Ue4ssReflectionApi>(runtime->api);
    CaptureManager::Instance().AttachEngineReflection(runtime->reflection.get(), runtime->reflection.get());

    auto gate = runtime->gate;
    gate->isInGameThreadRaw = runtime->api.isInGameThreadRaw;
    gate->isGameThreadInit  = runtime->api.isGameThreadInit;
    gate->fframeLocals      = runtime->api.fframeLocals;
    gate->ownerRuntime      = runtime;
    gate->accepting.store(true, std::memory_order_release);

    // Register ID-returning UE4SS callbacks using EXACT `RC::Unreal::Hook::TCallbackIterationData<void>&` types!
    abi::FCallbackOptionsAbi optsEngine{};
    optsEngine.ownerModName = L"UECapture";
    optsEngine.hookName     = L"UECapture_EngineTickPre";

    const bool engineTickAvail = (!runtime->api.isEngineTickAvail) || runtime->api.isEngineTickAvail();
    if (engineTickAvail && runtime->api.regEngineTickPre) {
        runtime->engineTickCbId.store(runtime->api.regEngineTickPre(
            [gate](RC::Unreal::Hook::TCallbackIterationData<void>&, RC::Unreal::UEngine*, float, bool) {
                DispatchModEngineTick(gate);
            },
            optsEngine), std::memory_order_release);
    }

    abi::FCallbackOptionsAbi optsVp{};
    optsVp.ownerModName = L"UECapture";
    optsVp.hookName     = L"UECapture_ViewportTickPre";
    if (runtime->api.regViewportTickPre) {
        runtime->viewportTickCbId.store(runtime->api.regViewportTickPre(
            [gate](RC::Unreal::Hook::TCallbackIterationData<void>&, RC::Unreal::UGameViewportClient*, float) {
                DispatchModViewportTick(gate);
            },
            optsVp), std::memory_order_release);
    }

    abi::FCallbackOptionsAbi optsPe{};
    optsPe.ownerModName = L"UECapture";
    optsPe.hookName     = L"UECapture_ProcessEventFallback";
    if (runtime->api.regProcessEventPre) {
        runtime->processEventCbId.store(runtime->api.regProcessEventPre(
            [gate](RC::Unreal::Hook::TCallbackIterationData<void>&, RC::Unreal::UObject*, RC::Unreal::UFunction*, void*) {
                DispatchModProcessEventFallback(gate);
            },
            optsPe), std::memory_order_release);
    }

    const uint64_t engId = runtime->engineTickCbId.load(std::memory_order_acquire);
    const uint64_t vpId  = runtime->viewportTickCbId.load(std::memory_order_acquire);
    const uint64_t peId  = runtime->processEventCbId.load(std::memory_order_acquire);
    const bool anyRegistered = (engId != 0 || vpId != 0 || peId != 0);
    if (!anyRegistered) {
        gate->accepting.store(false, std::memory_order_release);
        CaptureManager::Instance().DetachEngineReflection();
        runtime->reflection.reset();
        m_bridgeLevel.store(1, std::memory_order_release);
        std::string diag = "level1_all_gt_callback_registrations_returned_zero";
        {
            std::lock_guard lock(g_modMutex);
            g_bridgeDiag = diag;
        }
        CaptureManager::Instance().SetHostBridgeMetadata(true, 1, diag);
        CaptureManager::Instance().SetGameThreadBridgeActive(false);
        AppendBootLog(mod->modRoot, "[UECapture] OnUnrealInit fallback to Level 1: " + diag);
        return;
    }

    m_bridgeLevel.store(2, std::memory_order_release);
    std::ostringstream oss;
    oss << mod->abiCheck.detail
        << " (slots=" << mod->abiCheck.verifiedVtableSlots
        << ", engTickId=" << engId
        << ", vpTickId=" << vpId
        << ", peId=" << peId << ")";
    {
        std::lock_guard lock(g_modMutex);
        g_bridgeDiag = oss.str();
    }
    CaptureManager::Instance().SetHostBridgeMetadata(true, 2, oss.str());
    CaptureManager::Instance().SetGameThreadBridgeActive(true);
    AppendBootLog(mod->modRoot, "[UECapture] OnUnrealInit Level 2 GameThread bridge active: " + oss.str());
}

void Ue4ssBridge::UninstallMod(void* modPtr) {
    if (!modPtr) return;
    void** vt = *reinterpret_cast<void***>(modPtr);
    if (vt && vt[abi::kSlotScalarDeletingDtor]) {
        using PFN_ScalarDtor = void*(__fastcall*)(void*, uint32_t);
        auto fn = reinterpret_cast<PFN_ScalarDtor>(vt[abi::kSlotScalarDeletingDtor]);
        fn(modPtr, 1);
    }
}

void Ue4ssBridge::OnDestroyModInternal(void* modBasePtr, uint32_t deleteFlags) {
    if (!modBasePtr) return;
    auto* mod = reinterpret_cast<UECaptureMod*>(modBasePtr);

    std::shared_ptr<ModBridgeRuntime> runtime;
    ActiveTeardownTicket teardownTicket(false);
    {
        std::lock_guard lifeLock(g_lifecycleMutex);
        bool expected = false;
        if (!mod->destroying.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return; // Already tearing down
        }
        {
            std::lock_guard tlock(g_teardownSyncMu);
            ++g_activeModTeardowns;
            teardownTicket = ActiveTeardownTicket(true);
        }
        {
            std::lock_guard lock(g_modMutex);
            if (g_activeMod == mod) {
                g_activeMod = nullptr;
                g_activeRuntime.reset();
            }
        }
        runtime = std::move(mod->runtime);
        m_bridgeLevel.store(0, std::memory_order_release);
        m_hostLoaded.store(false, std::memory_order_release);
    }

    const bool insideCallback = (tl_inUe4ssCallbackDepth > 0);
    const bool onGameThread = insideCallback ||
        (runtime && runtime->reflection && runtime->gate &&
         ((runtime->api.isInGameThreadRaw && runtime->api.isGameThreadInit &&
           runtime->api.isGameThreadInit() && runtime->api.isInGameThreadRaw()) ||
          (runtime->gate->authoritativeGtTid.load(std::memory_order_acquire) == GetCurrentThreadId())));
    // F-P1-01: Whenever uninstall runs outside an active UE4SS callback stack with live reflection
    // (BOTH on-GT AND off-GT!), defer CaptureWindowSession restoration until AFTER GT engine/GUS
    // restore runs so any user third-resolution selected during Recording is detected as a takeover
    // BEFORE HWND restoration executes!
    const bool deferWinRestoreUntilAfterGt = (!insideCallback && runtime && runtime->reflection);

    // 1. Immediately seal CaptureManager against any new RPC `start` / `audio_start` and disable GT bridge!
    CaptureManager::Instance().SetGameThreadBridgeActive(false);
    CaptureManager::Instance().OnModUninstalling(insideCallback, deferWinRestoreUntilAfterGt);

    // 2. Restore engine overrides safely BEFORE unregistering callbacks!
    if (runtime && runtime->reflection) {
        auto gate = runtime->gate;
        if (onGameThread) {
            try {
                auto& camSeq = CaptureManager::Instance().GetCamSeqController();
                auto& gt     = CaptureManager::Instance().GetGtController();
                const bool camSeqActiveOp = camSeq.IsGtOperationActive();
                const bool camSeqRestored = camSeq.RequestOrRunUnloadRestoreOnGameThread();
                bool gtDeferred = false;
                bool gtRestored = true;
                if (!camSeqActiveOp) {
                    gtDeferred = gt.IsGtOperationActive();
                    gtRestored = gt.RequestOrRunUnloadRestoreOnGameThread();
                } else {
                    // CamSeq unwind will restore CamSeq FIRST when its outer GT stack returns to 0;
                    // then our hook host invokes EngineGtController unload restore strictly second (LIFO)!
                    camSeq.SetDeferredExitRestoreContinuation([]() {
                        CaptureManager::Instance().GetGtController().RequestOrRunUnloadRestoreOnGameThread();
                    });
                }
                if ((!camSeqActiveOp && !camSeqRestored) || camSeq.HasPendingOrDeferredUndo()) {
                    AppendBootLog(runtime->modRoot, "[UECapture] Warning: camseq_unload_restore_incomplete_preserved_for_reload");
                }
                if (!camSeqActiveOp && !gtDeferred && (!gtRestored || gt.HasSavedOrDeferredState())) {
                    AppendBootLog(runtime->modRoot, "[UECapture] Warning: unload_restore_incomplete_preserved_for_reload");
                }
            } catch (...) {
                AppendBootLog(runtime->modRoot, "[UECapture] Warning: unload_restore_exception_caught");
            }
            if (runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire)) {
                runtime->camSeqScriptHooksDesired.store(false, std::memory_order_release);
                runtime->camSeqScriptHooksNeedSync.store(true, std::memory_order_release);
                std::lock_guard chLock(runtime->camSeqHookMu);
                UnregisterCamSeqScriptHooksOnGtLocked(*runtime, true);
                runtime->camSeqScriptHooksNeedSync.store(false, std::memory_order_release);
            }
        } else {
            auto& camSeq = CaptureManager::Instance().GetCamSeqController();
            if (!camSeq.RequestRestoreAllSync(1500) && camSeq.HasPendingOrDeferredUndo()) {
                AppendBootLog(runtime->modRoot, "[UECapture] Warning: camseq_unload_restore_pending_gt_stalled_preserved_for_reload");
            }
            if (CaptureManager::Instance().GetGtController().HasSavedOrDeferredState()) {
                auto sig = CaptureManager::Instance().GetGtController().ArmRestoreIdleSignal();
                if (sig && sig->hEvt) {
                    GtWorkItem item{};
                    item.action = GtWorkItem::Action::Restore;
                    CaptureManager::Instance().GetGtController().EnqueueWork(std::move(item));
                    if (CaptureManager::Instance().GetGtController().HasSavedOrDeferredState()) {
                        WaitForSingleObject(static_cast<HANDLE>(sig->hEvt), 3000);
                    }
                    CaptureManager::Instance().GetGtController().ClearRestoreIdleSignal(sig);
                }
                if (CaptureManager::Instance().GetGtController().HasSavedOrDeferredState()) {
                    AppendBootLog(runtime->modRoot, "[UECapture] Warning: unload_restore_pending_gt_stalled_preserved_for_reload");
                }
            }
            if (runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire) &&
                runtime->gate && runtime->gate->accepting.load(std::memory_order_acquire))
            {
                runtime->camSeqScriptHooksDesired.store(false, std::memory_order_release);
                runtime->camSeqScriptHooksNeedSync.store(true, std::memory_order_release);
                std::unique_lock wlock(runtime->camSeqSyncWaitMu);
                runtime->camSeqSyncWaitCv.wait_for(wlock, std::chrono::milliseconds(800), [&]() {
                    return !runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire);
                });
            }
        }
        if (deferWinRestoreUntilAfterGt) {
            CaptureManager::Instance().FinishModUninstallingWindowRestore();
        }
    }

    // 3. Seal callback gate immediately.
    if (runtime && runtime->gate) {
        runtime->gate->accepting.store(false, std::memory_order_seq_cst);
    }
    CaptureManager::Instance().NotifyBridgeSealing();

    // 4. Anti-deadlock check: if uninstall was triggered synchronously FROM INSIDE an active UE4SS callback,
    //    NEVER call host `UnregisterCallback` on this callback stack (would deadlock inside `WaitForExecutorsToFinish`)!
    //    Hand off unregister + drain + destroy to a short-lived helper thread while keeping `teardownTicket` held.
    if (insideCallback) {
        auto* pkt = new DeferredTeardownPacket{ std::move(runtime), mod, deleteFlags, std::move(teardownTicket) };
        g_pendingDeferredTeardowns.fetch_add(1, std::memory_order_acq_rel);
        const bool injectFail = g_testFailDeferredTeardownThread.exchange(false, std::memory_order_acq_rel);
        HANDLE hThread = injectFail ? nullptr : CreateThread(nullptr, 0, DeferredTeardownThreadProc, pkt, 0, nullptr);
        if (hThread) {
            CloseHandle(hThread);
            return;
        }
        // Fallback if helper thread creation failed: keep `pkt->ticket` ARMED (`g_activeModTeardowns > 0`) in
        // `g_fallbackTeardowns` and wake the long-lived background `CaptureManager::WorkerThreadProc` so teardown,
        // session/audio drain, and host callback unregister run asynchronously on a non-callback thread even if
        // no subsequent `start_mod()` ever arrives!
        g_pendingDeferredTeardowns.fetch_sub(1, std::memory_order_release);
        {
            std::lock_guard tlock(g_teardownSyncMu);
            g_fallbackTeardowns.push_back(FallbackTeardownEntry{
                std::move(pkt->runtime),
                pkt->mod,
                pkt->deleteFlags,
                std::move(pkt->ticket)
            });
            g_hasFallbackTeardowns.store(true, std::memory_order_release);
        }
        delete pkt; // `pkt->ticket` was moved into `g_fallbackTeardowns`, so barrier remains ARMED!
        CaptureManager::Instance().WakeWorker();
        return;
    }

    FinalizeRuntimeUnregisterAndFree(std::move(runtime), mod, deleteFlags);
    teardownTicket.Release();
}

bool Ue4ssBridge::HasFallbackTeardowns() const {
    return g_hasFallbackTeardowns.load(std::memory_order_acquire);
}

void Ue4ssBridge::DrainReadyFallbackTeardownsOnWorker() {
    DrainReadyFallbackTeardownsInternal();
}

bool Ue4ssBridge::PrepareForDirectCaptureShutdown(uint32_t timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::shared_ptr<ModBridgeRuntime> runtime;
    {
        std::lock_guard lock(g_modMutex);
        runtime = g_activeRuntime;
    }

    // Re-entrant direct `uecap_shutdown()` from inside an active UE4SS GT callback:
    // seal `directShutdownSealed` & callback gate, request outer-scope GT restore, and fail closed (`false`)
    // so `Shutdown()` NEVER resets `EngineGtController` or blocks waiting on itself!
    if (tl_inUe4ssCallbackDepth > 0) {
        if (runtime) {
            if (IsRuntimeOnGameThread(*runtime) && runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire)) {
                runtime->camSeqScriptHooksDesired.store(false, std::memory_order_release);
                std::lock_guard chLock(runtime->camSeqHookMu);
                UnregisterCamSeqScriptHooksOnGtLocked(*runtime, true);
                runtime->camSeqScriptHooksNeedSync.store(false, std::memory_order_release);
            }
            runtime->directShutdownSealed.store(true, std::memory_order_seq_cst);
            if (runtime->gate) {
                runtime->gate->accepting.store(false, std::memory_order_seq_cst);
            }
        }
        CaptureManager::Instance().NotifyBridgeSealing();
        auto& camSeq = CaptureManager::Instance().GetCamSeqController();
        auto& gt     = CaptureManager::Instance().GetGtController();
        const bool camSeqActiveOp = camSeq.IsGtOperationActive();
        camSeq.RequestOrRunUnloadRestoreOnGameThread();
        if (!camSeqActiveOp) {
            gt.RequestOrRunUnloadRestoreOnGameThread();
        } else {
            camSeq.SetDeferredExitRestoreContinuation([]() {
                CaptureManager::Instance().GetGtController().RequestOrRunUnloadRestoreOnGameThread();
            });
        }
        return false;
    }

    if (runtime && runtime->gate) {
        auto gate = runtime->gate;

        // 0. Seal unified lifecycle state FIRST so delayed/concurrent `on_unreal_init` can NEVER re-open GT bridge!
        runtime->directShutdownSealed.store(true, std::memory_order_seq_cst);
        CaptureManager::Instance().NotifyBridgeSealing();
        std::unique_lock<std::timed_mutex> initLock(runtime->initSealMu, std::defer_lock);
        if (!initLock.try_lock_until(deadline)) {
            gate->accepting.store(false, std::memory_order_seq_cst);
            CaptureManager::Instance().NotifyBridgeSealing();
            runtime->wedgedInFlight.store(true, std::memory_order_release);
            g_hasUndrainedInFlightQuarantine.store(true, std::memory_order_release);
            PushQuarantinedRuntimeUnique(runtime);
            return false;
        }
        const bool hasReflection = (runtime->reflection != nullptr);
        initLock.unlock();

        // 1. Restore saved/deferred CamSeq & EngineGT overrides and unregister ScriptHooks on the live GameThread BEFORE sealing callbacks!
        auto& camSeq = CaptureManager::Instance().GetCamSeqController();
        auto& gt     = CaptureManager::Instance().GetGtController();
        const bool onGameThreadEarly =
            (runtime->api.isInGameThreadRaw && runtime->api.isGameThreadInit &&
             runtime->api.isGameThreadInit() && runtime->api.isInGameThreadRaw()) ||
            (gate->authoritativeGtTid.load(std::memory_order_acquire) == GetCurrentThreadId());
        if (hasReflection &&
            (camSeq.HasPendingOrDeferredUndo() || gt.HasSavedOrDeferredState() ||
             runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire)) &&
            gate->accepting.load(std::memory_order_acquire))
        {
            if (onGameThreadEarly) {
                const bool camSeqActiveOp = camSeq.IsGtOperationActive();
                camSeq.RequestOrRunUnloadRestoreOnGameThread();
                if (!camSeqActiveOp) {
                    gt.RequestOrRunUnloadRestoreOnGameThread();
                } else {
                    camSeq.SetDeferredExitRestoreContinuation([]() {
                        CaptureManager::Instance().GetGtController().RequestOrRunUnloadRestoreOnGameThread();
                    });
                }
                if (runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire)) {
                    runtime->camSeqScriptHooksDesired.store(false, std::memory_order_release);
                    std::lock_guard chLock(runtime->camSeqHookMu);
                    UnregisterCamSeqScriptHooksOnGtLocked(*runtime, true);
                    runtime->camSeqScriptHooksNeedSync.store(false, std::memory_order_release);
                }
            } else {
                if (camSeq.HasPendingOrDeferredUndo()) {
                    const auto now = std::chrono::steady_clock::now();
                    const uint32_t remMs = (now < deadline)
                        ? static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count())
                        : 0u;
                    if (remMs > 0) {
                        camSeq.RequestRestoreAllSync(std::min<uint32_t>(remMs, 1500u));
                    }
                }
                if (gt.HasSavedOrDeferredState()) {
                    const auto now = std::chrono::steady_clock::now();
                    const uint32_t remMs = (now < deadline)
                        ? static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count())
                        : 0u;
                    if (remMs > 0) {
                        auto sig = gt.ArmRestoreIdleSignal();
                        if (sig && sig->hEvt) {
                            GtWorkItem item{};
                            item.action = GtWorkItem::Action::Restore;
                            gt.EnqueueWork(std::move(item));
                            if (gt.HasSavedOrDeferredState()) {
                                WaitForSingleObject(static_cast<HANDLE>(sig->hEvt), std::min<uint32_t>(remMs, 3000u));
                            }
                            gt.ClearRestoreIdleSignal(sig);
                        }
                    }
                }
                if (runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire)) {
                    runtime->camSeqScriptHooksDesired.store(false, std::memory_order_release);
                    runtime->camSeqScriptHooksNeedSync.store(true, std::memory_order_release);
                    const auto now = std::chrono::steady_clock::now();
                    const auto waitEnd = std::min(deadline, now + std::chrono::milliseconds(1500));
                    if (now < waitEnd) {
                        std::unique_lock wlock(runtime->camSeqSyncWaitMu);
                        runtime->camSeqSyncWaitCv.wait_until(wlock, waitEnd, [&]() {
                            return !runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire);
                        });
                    }
                }
            }
        }

        // 2. Seal callback gate and wait up to `deadline` for `inFlight == 0`.
        gate->accepting.store(false, std::memory_order_seq_cst);
        CaptureManager::Instance().NotifyBridgeSealing();
        while (gate->inFlight.load(std::memory_order_seq_cst) != 0 && std::chrono::steady_clock::now() < deadline) {
            Sleep(2);
        }
        if (gate->inFlight.load(std::memory_order_seq_cst) != 0) {
            runtime->wedgedInFlight.store(true, std::memory_order_release);
            g_hasUndrainedInFlightQuarantine.store(true, std::memory_order_release);
            PushQuarantinedRuntimeUnique(runtime);
            return false;
        }

        // 3. NEVER call blocking host `UnregisterCallback()` or acquire `runtime->unregMu` unconditionally on
        //    the `uecap_shutdown()` caller thread (host executor may still hold callback item in
        //    `WaitForExecutorsToFinish()` or a concurrent Mod unload may own `unregMu`)!
        //    Dispatch host unregister onto an independent execution path tracked by `g_activeModTeardowns` and
        //    wait strictly up to `deadline`!
        const bool needsUnreg = hasReflection ||
            runtime->engineTickCbId.load(std::memory_order_acquire) != 0 ||
            runtime->viewportTickCbId.load(std::memory_order_acquire) != 0 ||
            runtime->processEventCbId.load(std::memory_order_acquire) != 0 ||
            runtime->camSeqPePreId.load(std::memory_order_acquire) != 0 ||
            runtime->camSeqPePostId.load(std::memory_order_acquire) != 0 ||
            runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire);

        if (needsUnreg) {
            {
                std::lock_guard tlock(g_teardownSyncMu);
                ++g_activeModTeardowns;
            }
            ActiveTeardownTicket ticket(true);
            auto* pkt = new DeferredTeardownPacket{ runtime, nullptr, 0, std::move(ticket), /*isDirectShutdown=*/true };
            g_pendingDeferredTeardowns.fetch_add(1, std::memory_order_acq_rel);
            const bool injectFail = g_testFailDeferredTeardownThread.exchange(false, std::memory_order_acq_rel);
            HANDLE hThread = injectFail ? nullptr : CreateThread(nullptr, 0, DeferredTeardownThreadProc, pkt, 0, nullptr);
            if (hThread) {
                CloseHandle(hThread);
            } else {
                g_pendingDeferredTeardowns.fetch_sub(1, std::memory_order_release);
                {
                    std::lock_guard tlock(g_teardownSyncMu);
                    g_fallbackTeardowns.push_back(FallbackTeardownEntry{
                        std::move(pkt->runtime),
                        nullptr,
                        0,
                        std::move(pkt->ticket),
                        /*isDirectShutdown=*/true
                    });
                    g_hasFallbackTeardowns.store(true, std::memory_order_release);
                }
                delete pkt;
                CaptureManager::Instance().WakeWorker();
            }
        }
    }

    // 4. Strictly bounded wait up to `deadline` for async direct-shutdown host unregister AND any concurrent
    //    Mod teardown to finish! On timeout, quarantine runtime and return `false` fail-closed so resources stay protected.
    std::unique_lock tlock(g_teardownSyncMu);
    if (HasReadyFallbackTeardownLocked()) {
        CaptureManager::Instance().WakeWorker();
    }
    const bool allFinished = g_teardownSyncCv.wait_until(tlock, deadline, []() {
        return g_activeModTeardowns == 0;
    });
    if (!allFinished) {
        tlock.unlock();
        PushQuarantinedRuntimeUnique(runtime);
        return false;
    }
    return true;
}

bool Ue4ssBridge::WaitForDeferredTeardowns(uint32_t timeoutMs) {
    const uint64_t deadline = GetTickCount64() + timeoutMs;
    while (true) {
        if (g_hasFallbackTeardowns.load(std::memory_order_acquire)) {
            if (CaptureManager::Instance().HasRunningWorkerThread()) {
                CaptureManager::Instance().WakeWorker();
            } else if (tl_inUe4ssCallbackDepth == 0) {
                DrainReadyFallbackTeardownsInternal();
            }
        }
        uint32_t activeCount = 0;
        {
            std::lock_guard tlock(g_teardownSyncMu);
            activeCount = g_activeModTeardowns;
        }
        if (g_pendingDeferredTeardowns.load(std::memory_order_acquire) == 0 &&
            !g_hasFallbackTeardowns.load(std::memory_order_acquire) &&
            activeCount == 0)
        {
            return true;
        }
        if (GetTickCount64() >= deadline) {
            break;
        }
        Sleep(2);
    }
    uint32_t activeCount = 0;
    {
        std::lock_guard tlock(g_teardownSyncMu);
        activeCount = g_activeModTeardowns;
    }
    return g_pendingDeferredTeardowns.load(std::memory_order_acquire) == 0 &&
           !g_hasFallbackTeardowns.load(std::memory_order_acquire) &&
           activeCount == 0;
}

void Ue4ssBridge::SetTestFailDeferredTeardownThread(bool failOnce) {
    g_testFailDeferredTeardownThread.store(failOnce, std::memory_order_release);
}

void Ue4ssBridge::SetTestTeardownWaitTimeoutMs(uint32_t timeoutMs) {
    g_startModTeardownWaitMs.store(timeoutMs > 0 ? timeoutMs : 8000u, std::memory_order_release);
}

void Ue4ssBridge::OnDirectShutdownDetached(const std::string& diag) {
    if (m_hostLoaded.load(std::memory_order_acquire) && m_bridgeLevel.load(std::memory_order_acquire) > 1) {
        m_bridgeLevel.store(1, std::memory_order_release);
        std::lock_guard lock(g_modMutex);
        g_bridgeDiag = diag;
    }
}

uint32_t Ue4ssBridge::GetQuarantinedRuntimeCount() const {
    std::lock_guard qlock(g_quarantineMutex);
    return static_cast<uint32_t>(g_quarantinedRuntimes.size());
}

bool Ue4ssBridge::IsUnrealInitialized() const {
    std::lock_guard lock(g_modMutex);
    if (!g_activeMod) return false;
    if (g_activeMod->unrealInitFired.load(std::memory_order_acquire)) return true;
    return (g_activeMod->api.isUe4ssInitialized != nullptr) && g_activeMod->api.isUe4ssInitialized();
}

std::string Ue4ssBridge::GetBridgeDiag() const {
    std::lock_guard lock(g_modMutex);
    return g_bridgeDiag;
}

bool Ue4ssBridge::SetCamSeqHooksEnabled(bool enabled) {
    if (tl_inUe4ssCallbackDepth > 0) return false;
    // Never hold `g_lifecycleMutex` across potentially blocking `unregisterCallback`:
    // callbacks unwinding through `Mock_UninstallMod` -> `OnDestroyModInternal` acquire `g_lifecycleMutex`!
    std::shared_ptr<ModBridgeRuntime> runtime;
    {
        std::lock_guard lock(g_modMutex);
        if (!g_activeMod || g_activeMod->destroying.load(std::memory_order_acquire) || !g_activeMod->runtime) {
            return false;
        }
        runtime = g_activeMod->runtime;
    }
    if (!runtime || !runtime->gate) return false;
    std::lock_guard chLock(runtime->camSeqHookMu);
    auto gate = runtime->gate;
    if (enabled) {
        if (!gate->accepting.load(std::memory_order_acquire) ||
            runtime->directShutdownSealed.load(std::memory_order_seq_cst) ||
            m_bridgeLevel.load(std::memory_order_acquire) < 2)
        {
            return false;
        }
        if (runtime->camSeqPePreId.load(std::memory_order_acquire) == 0 && runtime->api.regProcessEventPre) {
            abi::FCallbackOptionsAbi optsPre{};
            optsPre.ownerModName = L"UECapture";
            optsPre.hookName     = L"UECapture_CamSeqProcessEventPre";
            const uint64_t idPre = runtime->api.regProcessEventPre(
                [gate](RC::Unreal::Hook::TCallbackIterationData<void>&, RC::Unreal::UObject* obj, RC::Unreal::UFunction* fn, void* parms) {
                    DispatchModCamSeqPePre(gate, obj, fn, parms);
                },
                optsPre);
            runtime->camSeqPePreId.store(idPre, std::memory_order_release);
        }
        if (runtime->camSeqPePostId.load(std::memory_order_acquire) == 0 && runtime->api.regProcessEventPostId) {
            abi::FCallbackOptionsAbi optsPost{};
            optsPost.ownerModName = L"UECapture";
            optsPost.hookName     = L"UECapture_CamSeqProcessEventPost";
            const uint64_t idPost = runtime->api.regProcessEventPostId(
                [gate](RC::Unreal::Hook::TCallbackIterationData<void>&, RC::Unreal::UObject* obj, RC::Unreal::UFunction* fn, void* parms) {
                    DispatchModCamSeqPePost(gate, obj, fn, parms);
                },
                optsPost);
            runtime->camSeqPePostId.store(idPost, std::memory_order_release);
        }
        const uint64_t curPre  = runtime->camSeqPePreId.load(std::memory_order_acquire);
        const uint64_t curPost = runtime->camSeqPePostId.load(std::memory_order_acquire);
        const bool postReq     = (runtime->api.regProcessEventPostId != nullptr);
        if (curPre == 0 || (postReq && curPost == 0)) {
            if (curPre != 0 && runtime->api.unregisterCallback && runtime->api.unregisterCallback(curPre)) {
                runtime->camSeqPePreId.store(0, std::memory_order_release);
            }
            if (curPost != 0 && runtime->api.unregisterCallback && runtime->api.unregisterCallback(curPost)) {
                runtime->camSeqPePostId.store(0, std::memory_order_release);
            }
            runtime->camSeqScriptHooksDesired.store(false, std::memory_order_release);
            if (IsRuntimeOnGameThread(*runtime)) {
                UnregisterCamSeqScriptHooksOnGtLocked(*runtime, true);
                runtime->camSeqScriptHooksNeedSync.store(false, std::memory_order_release);
            } else if (runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire)) {
                runtime->camSeqScriptHooksNeedSync.store(true, std::memory_order_release);
            }
            return false;
        }
        runtime->camSeqScriptHooksDesired.store(true, std::memory_order_release);
        if (IsRuntimeOnGameThread(*runtime)) {
            RegisterCamSeqScriptHooksOnGtLocked(*runtime, gate);
            runtime->camSeqScriptHooksNeedSync.store(false, std::memory_order_release);
        } else {
            runtime->camSeqScriptHooksNeedSync.store(true, std::memory_order_release);
        }
        return true;
    }

    // Re-check under `camSeqHookMu` so a concurrent enable cannot lose its newly needed hooks.
    if (CaptureManager::Instance().GetCamSeqController().WantsPeHooks() &&
        gate->accepting.load(std::memory_order_acquire) &&
        !runtime->directShutdownSealed.load(std::memory_order_seq_cst))
    {
        return true;
    }

    bool ok = true;
    if (const uint64_t curPre = runtime->camSeqPePreId.exchange(0, std::memory_order_acq_rel)) {
        if (!runtime->api.unregisterCallback || !runtime->api.unregisterCallback(curPre)) {
            runtime->camSeqPePreId.store(curPre, std::memory_order_release);
            ok = false;
        }
    }
    if (const uint64_t curPost = runtime->camSeqPePostId.exchange(0, std::memory_order_acq_rel)) {
        if (!runtime->api.unregisterCallback || !runtime->api.unregisterCallback(curPost)) {
            runtime->camSeqPePostId.store(curPost, std::memory_order_release);
            ok = false;
        }
    }
    runtime->camSeqScriptHooksDesired.store(false, std::memory_order_release);
    if (IsRuntimeOnGameThread(*runtime)) {
        UnregisterCamSeqScriptHooksOnGtLocked(*runtime, true);
        runtime->camSeqScriptHooksNeedSync.store(false, std::memory_order_release);
    } else if (runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire)) {
        runtime->camSeqScriptHooksNeedSync.store(true, std::memory_order_release);
    }
    return ok;
}

bool Ue4ssBridge::AreCamSeqHooksRegistered() const {
    std::lock_guard lock(g_modMutex);
    if (!g_activeMod || !g_activeMod->runtime) return false;
    return g_activeMod->runtime->camSeqPePreId.load(std::memory_order_acquire) != 0 ||
           g_activeMod->runtime->camSeqPePostId.load(std::memory_order_acquire) != 0 ||
           g_activeMod->runtime->camSeqScriptHooksDesired.load(std::memory_order_acquire) ||
           g_activeMod->runtime->camSeqHasLiveScriptHooks.load(std::memory_order_acquire);
}

void Ue4ssBridge::SyncCamSeqScriptHooksOnGameThread() {
    std::shared_ptr<ModBridgeRuntime> runtime;
    {
        std::lock_guard lock(g_modMutex);
        if (!g_activeMod || g_activeMod->destroying.load(std::memory_order_acquire) || !g_activeMod->runtime) {
            return;
        }
        runtime = g_activeMod->runtime;
    }
    if (!runtime || !runtime->gate || !IsRuntimeOnGameThread(*runtime)) {
        return;
    }
    std::lock_guard chLock(runtime->camSeqHookMu);
    if (CaptureManager::Instance().GetCamSeqController().WantsPeHooks() &&
        runtime->gate->accepting.load(std::memory_order_acquire) &&
        !runtime->directShutdownSealed.load(std::memory_order_seq_cst))
    {
        runtime->camSeqScriptHooksDesired.store(true, std::memory_order_release);
    }
    SyncCamSeqScriptHooksLocked(*runtime);
}

void Ue4ssBridge::PumpAuthoritativeTickForTest(double nowClockSec) {
    std::shared_ptr<ModCallbackGate> gate;
    {
        std::lock_guard lock(g_modMutex);
        if (g_activeMod && g_activeMod->runtime) gate = g_activeMod->runtime->gate;
    }
    if (!gate) return;
    ScopedGtCallback guard(gate);
    if (!guard.active) return;
    try {
        gate->authoritativeGtTid.store(GetCurrentThreadId(), std::memory_order_release);
        OnVerifiedGameThreadSyncHooks(gate);
        CaptureManager::Instance().GetGtController().OnGameThreadCallback(true, nowClockSec);
        CaptureManager::Instance().GetCamSeqController().OnGameThreadTick(
            CaptureManager::Instance().GetGtController().GetCurrentWorldGeneration(), true, nowClockSec);
    } catch (...) {
    }
}

bool Ue4ssBridge::IsInActiveCallback() const {
    return (tl_inUe4ssCallbackDepth > 0 || tl_inReflectionCall);
}

bool Ue4ssBridge::IsCurrentThreadGameThread() const {
    std::shared_ptr<ModBridgeRuntime> runtime;
    {
        std::lock_guard lock(g_modMutex);
        if (g_activeMod && g_activeMod->runtime) runtime = g_activeMod->runtime;
    }
    if (!runtime || !runtime->gate) return false;
    if (runtime->api.isInGameThreadRaw && runtime->api.isGameThreadInit &&
        runtime->api.isGameThreadInit() && runtime->api.isInGameThreadRaw())
    {
        return true;
    }
    const DWORD gtTid = runtime->gate->authoritativeGtTid.load(std::memory_order_acquire);
    return (gtTid != 0 && gtTid == GetCurrentThreadId());
}

bool Ue4ssBridge::IsCurrentThreadOnGameOrCallback() const {
    return IsInActiveCallback() || IsCurrentThreadGameThread();
}

} // namespace uecap

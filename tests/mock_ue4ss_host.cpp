#include "mock_ue4ss_host.h"
#include "abi_profiles/ue4ss_v3_msvc143_md.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

// Concrete definition of UE4SS TCallbackIterationData<void> so mock callbacks invoke
// the exact same reference-collapsing MSVC std::function ABI as real UE4SS.dll!
namespace RC::Unreal::Hook {
template <>
struct TCallbackIterationData<void> {
    uint64_t reserved = 0;
};
} // namespace RC::Unreal::Hook

#ifndef MOCK_UE4SS_VARIANT
#define MOCK_UE4SS_VARIANT 2
#endif

// Forward declarations for `.rdata` vtable entries (exported via `.def` as real RC::CppUserModBase virtuals!)
extern "C" {
void __fastcall Mock_CppUserModBase_Dtor(void* self);
void __fastcall Mock_CppUserModBase_OnUpdate(void* self);
void __fastcall Mock_CppUserModBase_OnUnrealInit(void* self);
void __fastcall Mock_CppUserModBase_Slot3(void* self);
void __fastcall Mock_CppUserModBase_Slot4(void* self);
void __fastcall Mock_CppUserModBase_Slot5(void* self);
void __fastcall Mock_CppUserModBase_Slot6(void* self);
void __fastcall Mock_CppUserModBase_Slot7(void* self);
void __fastcall Mock_CppUserModBase_Slot8(void* self);
void __fastcall Mock_CppUserModBase_Slot9(void* self);
void __fastcall Mock_CppUserModBase_Slot10(void* self);
void __fastcall Mock_CppUserModBase_Slot11(void* self);
void __fastcall Mock_CppUserModBase_Slot12(void* self);
void __fastcall Mock_CppUserModBase_Slot13(void* self);
void __fastcall Mock_CppUserModBase_Slot14(void* self);
void __fastcall Mock_CppUserModBase_Slot15(void* self);
void __cdecl    Mock_UninstallMod(void* modPtr);
}

namespace {

using namespace mock_ue4ss;
using namespace uecap::abi;

constexpr uint64_t kCpfParm       = 0x0000000000000080ULL;
constexpr uint64_t kCpfReturnParm = 0x0000000000000400ULL;

volatile int g_slotAnchor = 0;

void* __fastcall MockBase_ScalarDeletingDtor(void* self, uint32_t flags) {
    Mock_CppUserModBase_Dtor(self);
    if ((flags & 1u) != 0) {
        ::operator delete(self);
    }
    return self;
}

#if MOCK_UE4SS_VARIANT == 1
// Official v3.0.1: strictly 10 virtual slots + trailing nullptr boundary sentinel in read-only `.rdata`!
constexpr size_t kVariantVtableSlots = 10;
const void* const g_mockBaseVtable[kVariantVtableSlots + 1] = {
    reinterpret_cast<const void*>(&MockBase_ScalarDeletingDtor),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_OnUpdate),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_OnUnrealInit),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot3),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot4),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot5),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot6),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot7),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot8),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot9),
    nullptr,
};
#else
// v3.0.1-dev (#201ceabf), Experimental (#560411f1, #235d248e), v4.0.0: 16 virtual slots + nullptr sentinel in `.rdata`!
constexpr size_t kVariantVtableSlots = 16;
const void* const g_mockBaseVtable[kVariantVtableSlots + 1] = {
    reinterpret_cast<const void*>(&MockBase_ScalarDeletingDtor),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_OnUpdate),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_OnUnrealInit),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot3),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot4),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot5),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot6),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot7),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot8),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot9),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot10),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot11),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot12),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot13),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot14),
    reinterpret_cast<const void*>(&Mock_CppUserModBase_Slot15),
    nullptr,
};
#endif

#if MOCK_UE4SS_VARIANT == 0
// Deliberately drifted CppUserModBase layout (shifts std::wstring SSO off +0x38/+0x58) so the unexempted
// production PE machine-code verifier rejects `mock_ue4ss_bad_abi.dll` with bridge_level == 0!
struct MockCppUserModBaseLayout {
    const void* const* vfptr = g_mockBaseVtable;
    uint64_t           badDrift[8]{};
    std::wstring       modName;
    std::wstring       modVersion;
};
#else
// Exact Release /MD RC::CppUserModBase memory layout (`_Myres == 7` at +0x38, +0x58, +0x78; total 0xC0 <= 0x100).
struct MockCppUserModBaseLayout {
    const void* const* vfptr = g_mockBaseVtable;
    void*              pad[3]{};
    std::wstring       modName;
    std::wstring       modVersion;
    std::wstring       modDescription;
    std::wstring       modAuthors;
    std::wstring       modIntendedBuild;
};
#if !defined(_DEBUG) && defined(_DLL)
static_assert(offsetof(MockCppUserModBaseLayout, modName) == 0x20, "modName must sit at +0x20");
static_assert(offsetof(MockCppUserModBaseLayout, modVersion) == 0x40, "modVersion must sit at +0x40");
static_assert(sizeof(MockCppUserModBaseLayout) == 0xC0, "CppUserModBase size must equal 0xC0");
#endif
#endif

// Fake reflected metadata structs exercising exact UE4SS reference-returning APIs!
struct MockField {
    std::wstring name;
    std::wstring clsName;
    int32_t      offset      = 0;
    int32_t      size        = 4;
    int32_t      arrayDim    = 1;
    uint64_t     flags       = 0;
    uint8_t      boolBitMask = 1;
    MockField*   next        = nullptr;
    MockField*   innerProp   = nullptr;
};

struct MockFunction {
    std::wstring name;
    uint16_t     parmsSize  = 64;
    MockField*   firstProp  = nullptr;
};

struct MockStruct {
    MockField* firstProp = nullptr;
};

enum class MockObjKind : int {
    GameEngine = 1,
    GameInstance,
    PlayerController,
    World1,
    World2,
    KismetSystemLibrary,
    GameplayStatics,
    GameUserSettingsCdo,
    GameUserSettingsInst,
    Hud,
    CameraManager,
    LevelSequenceActor,
    SequencePlayer,
    SlomoTrack,
    LocalPlayer0,
    CameraActorClass,
    SpawnedCameraActor,
    CameraComponent,
    FollowActor,
    FollowSkeletalMesh,
    ExternalCutCamera,
    CreatedSequencePlayer,
    SequenceAsset,
    LevelSeqPlayerCdo,
    KismetStringCdo
};

struct MockUObject {
    MockObjKind  kind                  = MockObjKind::GameEngine;
    std::wstring fullName;
    std::wstring shortName;
    uint32_t     bitfieldFlags         = 0; // Bitmask 0x04=bUseFixedFrameRate, 0x08=bShowHUD, 0x10=bEnableFading, 0x20=bHoldFade, 0x40=bConstrainAspect
    float        fixedFrameRate        = 37.0f;
    void*        objRef0               = nullptr;
    void*        objRef1               = nullptr;
    void*        objRef2               = nullptr;
    void*        classObj              = nullptr;
    void*        outerObj              = nullptr;
    void*        superObj              = nullptr;
    double       scalar0               = 0.0;
    double       scalar1               = 0.0;
    double       scalar2               = 0.0;
    float        blendTimeToGoF        = 0.0f;
    struct MockBlendParamsData {
        float   timeF    = 0.0f;
        uint8_t funcB    = 0;
        float   expF     = 0.0f;
        uint8_t lockFlag = 0;
    } blendParams{};
    double       vecX                  = 0.0;
    double       vecY                  = 0.0;
    double       vecZ                  = 0.0;
    double       rotPitch              = 0.0;
    double       rotYaw                = 0.0;
    double       rotRoll               = 0.0;
    uint32_t     resSizeX              = 1920;
    uint32_t     resSizeY              = 1080;
    int32_t      preferredFullscreenMode = 0;
    int32_t      desiredScreenWidth    = 1920;
    int32_t      desiredScreenHeight   = 1080;
    int32_t      lastConfirmedDesiredW = 1920;
    int32_t      lastConfirmedDesiredH = 1080;
    struct {
        void**  data = nullptr;
        int32_t num  = 0;
        int32_t max  = 0;
    } localPlayersArr{};
};

struct MockUObjectItem {
    void*        obj         = nullptr;
    bool         unreachable = false;
    int32_t      serial      = 100;
};

struct WCaseLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const noexcept {
        const size_t n = (a.size() < b.size()) ? a.size() : b.size();
        for (size_t i = 0; i < n; ++i) {
            wchar_t ca = a[i];
            wchar_t cb = b[i];
            if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
            if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
            if (ca != cb) return ca < cb;
        }
        return a.size() < b.size();
    }
};

bool WEqualsIgnoreCase(const std::wstring& a, const wchar_t* b) {
    if (!b) return false;
    const size_t len = std::wcslen(b);
    if (a.size() != len) return false;
    for (size_t i = 0; i < len; ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) return false;
    }
    return true;
}

MockEngineState                            g_state{};
std::mutex                                 g_cvarMu;
std::map<std::wstring, double, WCaseLess>  g_cvars;
std::map<std::wstring, int, WCaseLess>     g_cvarPriority; // 0 = SetByConstructor, 3 = SetByGameSetting, 7 = SetByConsole
std::wstring                               g_liveSetResCvar;
std::mutex                                 g_fnameMu;
std::vector<std::wstring>                  g_fnameTable{ L"None" };

MockUObject g_objGe{};
MockUObject g_objGi{};
MockUObject g_objPc{};
MockUObject g_objWorld1{};
MockUObject g_objWorld2{};
MockUObject g_objKsl{};
MockUObject g_objGps{};
MockUObject g_objGusCdo{};
MockUObject g_objGusInst{};
MockUObject g_objHud{};
MockUObject g_objCam{};
MockUObject g_objSeqActor{};
MockUObject g_objSeqPlayer{};
MockUObject g_objSlomo{};
MockUObject g_objLp0{};
MockUObject g_objCamActorCls{};
constexpr size_t kMockSpawnedCamPoolSize = 4;
MockUObject g_objSpawnedCams[kMockSpawnedCamPoolSize]{};
bool        g_spawnedCamAlive[kMockSpawnedCamPoolSize]{};
void*       g_lastSpawnedCam = nullptr;
void*       g_currentViewTarget = nullptr;
MockUObject g_objCamComp{};
MockUObject g_objFollowActor{};
MockUObject g_objFollowSkel{};
MockUObject g_objExternalCutCam{};
MockUObject g_objCreatedSeqPlayer{};
MockUObject g_objSeqAsset{};
MockUObject g_objLevelSeqPlayerCdo{};
MockUObject g_objKismetStringCdo{};
MockUObject g_clsActor{};
MockUObject g_clsCameraActor{};
MockUObject g_clsFollowHero{};
MockUObject g_clsSkeletalMesh{};
MockUObject g_clsLevelSeqPlayer{};
void*       g_lp0PtrSlot = nullptr;

std::vector<MockUObjectItem> g_objItems;
MockFunction g_reloadedPlayLooping{};
MockUObject g_extraActors[128]{};
constexpr size_t kPlaySlot = 25;
constexpr size_t kLoopSlot = 26;
bool g_prevHudDestroyed    = false;
bool g_prevSeqDestroyed    = false;
bool g_prevWorld1Destroyed = false;
bool g_prevKslDestroyed    = false;

MockField g_propUseFixedFrameRate{};
MockField g_propFixedFrameRate{};
MockField g_propShowHud{};
MockField g_propEnableFading{};
MockField g_propFadeAmount{};
MockField g_propFadeTimeRem{};
MockField g_propHoldFade{};
MockField g_propCamMgr{};
MockField g_propSeqPlayer{};
MockField g_propSeqAsset{};
MockField g_propMyHud{};
MockField g_propLpPc{};
MockField g_propLpElem{};
MockField g_propLocalPlayers{};
MockField g_propGusResX{};
MockField g_propGusResY{};
MockField g_propGusPrefFs{};
MockField g_propGusDesW{};
MockField g_propGusDesH{};
MockField g_propGusLastConfDesW{};
MockField g_propGusLastConfDesH{};
MockField g_propPcPawn{};
MockField g_propPcAckPawn{};
MockField g_propCamComp{};
MockField g_propCamFov{};
MockField g_propCamAspect{};
MockField g_propCamConstrain{};
MockField g_propActorMesh{};
MockField g_propCompOwner{};
MockField g_propPcmViewTarget{};
MockField g_propPcmPendingVt{};
MockField g_propPcmBlendTime{};
MockField g_propPcmBlendParams{};
MockField g_propBpTime{}, g_propBpFunc{}, g_propBpExp{}, g_propBpLock{};
MockStruct g_structBlendParams{};
MockField g_propTvtTarget{};
MockStruct g_structTViewTarget{};

MockField  g_propIntPointX{}, g_propIntPointY{};
MockStruct g_structIntPoint{};

MockField  g_propVecX{}, g_propVecY{}, g_propVecZ{};
MockStruct g_structVector{};
MockField  g_propRotPitch{}, g_propRotYaw{}, g_propRotRoll{};
MockStruct g_structRotator{};
MockField  g_propQuatX{}, g_propQuatY{}, g_propQuatZ{}, g_propQuatW{};
MockStruct g_structQuat{};
MockField  g_propTfRot{}, g_propTfTrans{}, g_propTfScale{};
MockStruct g_structTransform{};
MockField  g_propFnVal{};
MockStruct g_structFrameNumber{};
MockField  g_propFtFn{}, g_propFtSub{};
MockStruct g_structFrameTime{};
MockField  g_propQftTime{}, g_propQftRate{};
MockStruct g_structQualifiedFrameTime{};
MockField  g_propPpFrame{}, g_propPpPosType{}, g_propPpUpdateMethod{}, g_propPpHasJumped{};
MockStruct g_structPlaybackParams{};

static constexpr const wchar_t* kMockSgCvars[10] = {
    L"sg.ViewDistanceQuality",
    L"sg.AntiAliasingQuality",
    L"sg.ShadowQuality",
    L"sg.GlobalIlluminationQuality",
    L"sg.ReflectionQuality",
    L"sg.PostProcessQuality",
    L"sg.TextureQuality",
    L"sg.EffectsQuality",
    L"sg.FoliageQuality",
    L"sg.ShadingQuality",
};
static constexpr const wchar_t* kMockSgGetters[10] = {
    L"GetViewDistanceQuality",
    L"GetAntiAliasingQuality",
    L"GetShadowQuality",
    L"GetGlobalIlluminationQuality",
    L"GetReflectionQuality",
    L"GetPostProcessingQuality",
    L"GetTextureQuality",
    L"GetVisualEffectQuality",
    L"GetFoliageQuality",
    L"GetShadingQuality",
};
static constexpr const wchar_t* kMockSgSetters[10] = {
    L"SetViewDistanceQuality",
    L"SetAntiAliasingQuality",
    L"SetShadowQuality",
    L"SetGlobalIlluminationQuality",
    L"SetReflectionQuality",
    L"SetPostProcessingQuality",
    L"SetTextureQuality",
    L"SetVisualEffectQuality",
    L"SetFoliageQuality",
    L"SetShadingQuality",
};

MockFunction g_fnGetCvarFloat{}, g_fnGetCvarInt{}, g_fnGetCvarStr{}, g_fnExecConsole{}, g_fnGetFrameCount{};
MockFunction g_fnGetWorldDt{}, g_fnGetDil{}, g_fnSetDil{}, g_fnGetRealTime{}, g_fnGetPc0{};
MockFunction g_fnGetGus{}, g_fnGetScreenRes{}, g_fnSetScreenRes{}, g_fnGetFsMode{}, g_fnSetFsMode{}, g_fnApplyRes{};
MockFunction g_fnIsVsync{}, g_fnSetVsync{}, g_fnGetFpsLim{}, g_fnSetFpsLim{}, g_fnIsHdrOut{}, g_fnApplyNonRes{};
MockFunction g_fnGetResScaleInfo{}, g_fnSetResScaleVal{};
MockFunction g_fnSgGet[10]{}, g_fnSgSet[10]{};
MockFunction g_fnGetHud{}, g_fnIsCamCutsDis{}, g_fnSetCamCutsDis{}, g_fnStopCameraFade{};
MockFunction g_fnBeginSpawnActor{}, g_fnFinishSpawnActor{};
MockFunction g_fnSetActorLocRot{}, g_fnGetActorLoc{}, g_fnGetActorRot{}, g_fnDestroyActor{};
MockFunction g_fnGetCamComp{}, g_fnSetFov{};
MockFunction g_fnDoesSocketExist{}, g_fnGetSocketLoc{};
MockFunction g_fnSetViewTarget{}, g_fnGetViewTarget{};
MockFunction g_fnCreateSeqPlayer{}, g_fnSeqPlay{}, g_fnSeqPlayLooping{}, g_fnSeqPlayTo{}, g_fnSeqStop{}, g_fnSeqStopCur{}, g_fnGetSequence{}, g_fnGetIsPlaying{};
MockFunction g_fnSetFrameRange{}, g_fnGetStartTime{}, g_fnGetCurrentTime{}, g_fnGetEndTime{}, g_fnSetPlaybackPos{};
MockFunction g_fnConvStringToName{};

MockField g_pGetCvarF_Name{}, g_pGetCvarF_Ret{};
MockField g_pGetCvarI_Name{}, g_pGetCvarI_Ret{};
MockField g_pGetCvarS_Name{}, g_pGetCvarS_Ret{};
MockField g_pExec_Ctx{}, g_pExec_Cmd{}, g_pExec_Pc{};
MockField g_pFrameCnt_Ret{};
MockField g_pWorldDt_Ctx{}, g_pWorldDt_Ret{};
MockField g_pGetDil_Ctx{}, g_pGetDil_Ret{};
MockField g_pSetDil_Ctx{}, g_pSetDil_Val{};
MockField g_pRealTime_Ctx{}, g_pRealTime_Ret{};
MockField g_pGetPc0_Ctx{}, g_pGetPc0_Idx{}, g_pGetPc0_Ret{};
MockField g_pGetGus_Ret{};
MockField g_pGetRes_Ret{};
MockField g_pSetRes_Val{};
MockField g_pGetFs_Ret{};
MockField g_pSetFs_Val{};
MockField g_pApplyRes_Chk{};
MockField g_pIsVsync_Ret{};
MockField g_pSetVsync_Val{};
MockField g_pGetFpsLim_Ret{};
MockField g_pSetFpsLim_Val{};
MockField g_pIsHdrOut_Ret{};
MockField g_pResScale_Norm{}, g_pResScale_Val{}, g_pResScale_Min{}, g_pResScale_Max{};
MockField g_pSetResScale_Val{};
MockField g_pSgGet_Ret[10]{}, g_pSgSet_Val[10]{};
MockField g_pGetHud_Ret{};
MockField g_pIsCuts_Ret{};
MockField g_pSetCuts_Val{};

MockField g_pBeginSp_Ctx{}, g_pBeginSp_Cls{}, g_pBeginSp_Tf{}, g_pBeginSp_Coll{}, g_pBeginSp_Ret{};
MockField g_pFinSp_Actor{}, g_pFinSp_Tf{}, g_pFinSp_Ret{};
MockField g_pSetLocRot_Loc{}, g_pSetLocRot_Rot{}, g_pSetLocRot_Sweep{}, g_pSetLocRot_Tel{};
MockField g_pGetLoc_Ret{}, g_pGetRot_Ret{};
MockField g_pGetCamComp_Ret{}, g_pSetFov_Val{};
MockField g_pDoesSock_Name{}, g_pDoesSock_Ret{};
MockField g_pGetSockLoc_Name{}, g_pGetSockLoc_Ret{};
MockField g_pSetVt_Target{}, g_pSetVt_Time{}, g_pSetVt_Func{}, g_pSetVt_Exp{}, g_pSetVt_Lock{};
MockField g_pGetVt_Ret{};
MockField g_pCreateSeq_Ctx{}, g_pCreateSeq_Asset{}, g_pCreateSeq_Ret{}, g_pGetSeq_Ret{}, g_pGetIsPlaying_Ret{};
MockField g_pSetRange_Start{}, g_pSetRange_Dur{}, g_pSetRange_Sub{};
MockField g_pGetStart_Ret{}, g_pGetCur_Ret{}, g_pGetEnd_Ret{}, g_pSetPos_Params{};
MockField g_pConvStrName_In{}, g_pConvStrName_Ret{};

bool ParseMockSetResSpec(const std::wstring& spec, int32_t& outW, int32_t& outH, int32_t& outMode) {
    size_t i = 0;
    while (i < spec.size() && (spec[i] == L' ' || spec[i] == L'\t')) ++i;
    int w = 0, h = 0;
    while (i < spec.size() && spec[i] >= L'0' && spec[i] <= L'9') { w = w * 10 + (spec[i++] - L'0'); if (w > 65536) return false; }
    if (w <= 0 || i >= spec.size() || (spec[i] != L'x' && spec[i] != L'X')) return false;
    ++i;
    while (i < spec.size() && spec[i] >= L'0' && spec[i] <= L'9') { h = h * 10 + (spec[i++] - L'0'); if (h > 65536) return false; }
    if (h <= 0 || i >= spec.size()) return false;
    std::wstring suf = spec.substr(i);
    while (!suf.empty() && (suf.back() == L' ' || suf.back() == L'\t')) suf.pop_back();
    if (WEqualsIgnoreCase(suf, L"f"))       outMode = 0;
    else if (WEqualsIgnoreCase(suf, L"wf")) outMode = 1;
    else if (WEqualsIgnoreCase(suf, L"w"))  outMode = 2;
    else return false;
    outW = w;
    outH = h;
    return true;
}

void ApplyMockViewportResize(int32_t newW, int32_t newH, int32_t newMode) {
    if (g_state.mockGameHwnd && IsWindow(g_state.mockGameHwnd)) {
        if (newMode == 0 || newMode == 1) {
            SetWindowPos(g_state.mockGameHwnd, nullptr, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        } else if (newMode == 2) {
            const bool unchangedWindowed =
                (g_state.liveViewportMode == 2 && g_state.liveViewportW == newW && g_state.liveViewportH == newH);
            if (!unchangedWindowed) {
                SetWindowPos(g_state.mockGameHwnd, nullptr, 320, 180, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
    }
    g_state.liveViewportW    = newW;
    g_state.liveViewportH    = newH;
    g_state.liveViewportMode = newMode;
}

void ApplyMockResolutionSettingsLocked() {
    const int mode = g_state.fullscreenMode;
    const char* sfx = (mode == 0) ? "f" : ((mode == 1) ? "wf" : "w");
    char spec[64]{};
    std::snprintf(spec, sizeof(spec), "%dx%d%s", g_state.screenResX, g_state.screenResY, sfx);
    std::snprintf(g_state.lastResCmdExecuted, sizeof(g_state.lastResCmdExecuted), "r.SetRes %s", spec);
    g_liveSetResCvar.assign(spec, spec + std::strlen(spec));
    if (mode == 0 || mode == 1) {
        const int pref = (mode == 0) ? 0 : 1;
        g_state.preferredFullscreenMode      = pref;
        g_objGusInst.preferredFullscreenMode = pref;
        if (g_cvarPriority[L"r.FullScreenMode"] <= 3) {
            g_cvars[L"r.FullScreenMode"]        = static_cast<double>(pref);
            g_cvarPriority[L"r.FullScreenMode"] = 3; // ECVF_SetByGameSetting
        } else {
            ++g_state.cvarPriorityBlockedWrites;
        }
    }
    ApplyMockViewportResize(g_state.screenResX, g_state.screenResY, mode);
}

void ApplyMockScalabilityCommandLocked(int32_t level) {
    const double resQ = (level <= 0) ? 50.0 : ((level == 1) ? 71.0 : ((level == 2) ? 85.0 : 100.0));
    if (g_cvarPriority[L"sg.ResolutionQuality"] <= 2) {
        g_cvars[L"sg.ResolutionQuality"]        = resQ;
        g_cvarPriority[L"sg.ResolutionQuality"] = 2; // ECVF_SetByScalability
    } else {
        ++g_state.cvarPriorityBlockedWrites;
    }
    for (int i = 0; i < 10; ++i) {
        if (g_cvarPriority[kMockSgCvars[i]] <= 2) {
            g_cvars[kMockSgCvars[i]]        = static_cast<double>(level);
            g_cvarPriority[kMockSgCvars[i]] = 2;
        } else {
            ++g_state.cvarPriorityBlockedWrites;
        }
    }
}

// Blocking executor-tracking callbacks mirroring real UE4SS `UnregisterCallback -> WaitForExecutorsToFinish()`!
template <typename Fn>
struct CallbackEntry {
    Fn               fn;
    std::atomic<int> activeExecutors{ 0 };
};

using EngEntry = CallbackEntry<uecap::abi::EngineTickFn>;
using VpEntry  = CallbackEntry<uecap::abi::ViewportTickFn>;
using PeEntry  = CallbackEntry<uecap::abi::ProcessEventFn>;

struct ScriptHookEntry {
    int32_t                      preId  = 0;
    int32_t                      postId = 0;
    uecap::abi::ScriptFunctionHookFn preFn;
    uecap::abi::ScriptFunctionHookFn postFn;
    void*                        customData = nullptr;
    std::atomic<int>             activeExecutors{ 0 };
};

struct MockFFrame {
    uint8_t* locals = nullptr;
};

thread_local int tl_mockCallbackDepth = 0;

std::mutex                                  g_cbMu;
uint64_t                                    g_nextCbId = 1;
int32_t                                     g_nextScriptHookId = 1;
std::map<uint64_t, std::shared_ptr<EngEntry>> g_engCbs;
std::map<uint64_t, std::shared_ptr<VpEntry>>  g_vpCbs;
std::map<uint64_t, std::shared_ptr<PeEntry>>  g_peCbs;
std::map<uint64_t, std::shared_ptr<PeEntry>>  g_pePostCbs;
std::map<void*, std::vector<std::shared_ptr<ScriptHookEntry>>> g_scriptHooks;

void(*g_registeredUnrealInitCb)(void*) = nullptr;
HMODULE g_loadedModDll = nullptr;
std::atomic<void*> g_lastStartedMod{ nullptr };

void* EncodeObjSlot(void* raw) {
    if (!raw || !g_state.useObjectPtrEncoding) return raw;
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(raw) ^ 0x5ULL);
}

void* DecodeObjSlot(void* stored) {
    if (!stored || !g_state.useObjectPtrEncoding) return stored;
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(stored) ^ 0x5ULL);
}

void MaybeTriggerInCallbackSelfUninstall() {
    if (g_state.selfUninstallModOnNextReflectionCall) {
        void* modPtr = g_state.selfUninstallModOnNextReflectionCall;
        g_state.selfUninstallModOnNextReflectionCall = nullptr;
        Mock_UninstallMod(modPtr);
        if (g_state.callbackEnteredHoldEvt) {
            SetEvent(g_state.callbackEnteredHoldEvt);
        }
        if (g_state.holdCallbackExitEvt) {
            WaitForSingleObject(g_state.holdCallbackExitEvt, 5000);
        }
    } else if (g_state.directShutdownOnNextReflectionCall) {
        g_state.directShutdownOnNextReflectionCall = false;
        if (g_loadedModDll) {
            using PFN_Shut = void(__cdecl*)();
            if (auto fnShut = reinterpret_cast<PFN_Shut>(GetProcAddress(g_loadedModDll, "uecap_shutdown"))) {
                fnShut();
            }
        }
        if (g_state.callbackEnteredHoldEvt) {
            SetEvent(g_state.callbackEnteredHoldEvt);
        }
        if (g_state.holdCallbackExitEvt) {
            WaitForSingleObject(g_state.holdCallbackExitEvt, 5000);
        }
    } else if (g_state.holdCallbackExitEvt) {
        HANDLE hHold = g_state.holdCallbackExitEvt;
        g_state.holdCallbackExitEvt = nullptr;
        if (g_state.callbackEnteredHoldEvt) {
            SetEvent(g_state.callbackEnteredHoldEvt);
        }
        WaitForSingleObject(hHold, 5000);
    }
}

[[noreturn]] void ThrowSimulatedRuntimeError(const char* msg) {
    throw std::runtime_error(msg);
}

[[noreturn]] void ThrowSimulatedPeException() {
    ThrowSimulatedRuntimeError("simulated_ue_process_event_exception");
}

void InitMockSchemaOnce() {
    static std::once_flag s_once;
    std::call_once(s_once, []() {

    g_objGe.kind            = MockObjKind::GameEngine;           g_objGe.fullName = L"GameEngine /Engine/Transient.GameEngine_0";
    g_objGi.kind            = MockObjKind::GameInstance;         g_objGi.fullName = L"GameInstance /Engine/Transient.MockGameInstance_0";
    g_objPc.kind            = MockObjKind::PlayerController;     g_objPc.fullName = L"PlayerController /Game/Maps/Test.Test:PersistentLevel.PC1";
    g_objWorld1.kind        = MockObjKind::World1;               g_objWorld1.fullName = L"World /Game/Maps/World1.World1";
    g_objWorld2.kind        = MockObjKind::World2;               g_objWorld2.fullName = L"World /Game/Maps/World2.World2";
    g_objKsl.kind           = MockObjKind::KismetSystemLibrary;  g_objKsl.fullName = L"KismetSystemLibrary /Script/Engine.Default__KismetSystemLibrary";
    g_objGps.kind           = MockObjKind::GameplayStatics;      g_objGps.fullName = L"GameplayStatics /Script/Engine.Default__GameplayStatics";
    g_objGusCdo.kind        = MockObjKind::GameUserSettingsCdo;  g_objGusCdo.fullName = L"GameUserSettings /Script/Engine.Default__GameUserSettings";
    g_objGusInst.kind       = MockObjKind::GameUserSettingsInst; g_objGusInst.fullName = L"GameUserSettings /Engine/Transient.GameUserSettings_0";
    g_objHud.kind           = MockObjKind::Hud;                  g_objHud.fullName = L"HUD /Game/Maps/Test.Test:PersistentLevel.HUD_0";
    g_objCam.kind           = MockObjKind::CameraManager;        g_objCam.fullName = L"PlayerCameraManager /Game/Maps/Test.Test:PersistentLevel.Cam_0";
    g_objSeqActor.kind      = MockObjKind::LevelSequenceActor;   g_objSeqActor.fullName = L"LevelSequenceActor /Game/Maps/Test.Test:PersistentLevel.Seq_0";
    g_objSeqPlayer.kind         = MockObjKind::SequencePlayer;       g_objSeqPlayer.fullName = L"LevelSequencePlayer /Game/Maps/Test.Test:PersistentLevel.SeqPlayer_0"; g_objSeqPlayer.shortName = L"SeqPlayer_0";
    g_objSlomo.kind             = MockObjKind::SlomoTrack;           g_objSlomo.fullName = L"MovieSceneSlomoTrack /Game/Seq/Cut.Cut:MovieScene_0.SlomoTrack_0";
    g_objLp0.kind               = MockObjKind::LocalPlayer0;         g_objLp0.fullName = L"LocalPlayer /Engine/Transient.LocalPlayer_0";
    g_objCamActorCls.kind       = MockObjKind::CameraActorClass;     g_objCamActorCls.fullName = L"Class /Script/Engine.CameraActor"; g_objCamActorCls.shortName = L"CameraActor";
    static const wchar_t* const kCamFullNames[kMockSpawnedCamPoolSize] = {
        L"CameraActor /Game/Maps/Test.Test:PersistentLevel.UECapSpawnedCam_0",
        L"CameraActor /Game/Maps/Test.Test:PersistentLevel.UECapSpawnedCam_1",
        L"CameraActor /Game/Maps/Test.Test:PersistentLevel.UECapSpawnedCam_2",
        L"CameraActor /Game/Maps/Test.Test:PersistentLevel.UECapSpawnedCam_3",
    };
    static const wchar_t* const kCamShortNames[kMockSpawnedCamPoolSize] = {
        L"UECapSpawnedCam_0", L"UECapSpawnedCam_1", L"UECapSpawnedCam_2", L"UECapSpawnedCam_3"
    };
    for (size_t i = 0; i < kMockSpawnedCamPoolSize; ++i) {
        g_objSpawnedCams[i].kind      = MockObjKind::SpawnedCameraActor;
        g_objSpawnedCams[i].fullName  = kCamFullNames[i];
        g_objSpawnedCams[i].shortName = kCamShortNames[i];
    }
    g_objCamComp.kind           = MockObjKind::CameraComponent;      g_objCamComp.fullName = L"CameraComponent /Game/Maps/Test.Test:PersistentLevel.UECapSpawnedCam_0.CameraComponent"; g_objCamComp.shortName = L"CameraComponent";
    g_objFollowActor.kind       = MockObjKind::FollowActor;          g_objFollowActor.fullName = L"BP_HeroCharacter_C /Game/Maps/Test.Test:PersistentLevel.Hero_0"; g_objFollowActor.shortName = L"Hero_0";
    g_objFollowSkel.kind        = MockObjKind::FollowSkeletalMesh;   g_objFollowSkel.fullName = L"SkeletalMeshComponent /Game/Maps/Test.Test:PersistentLevel.Hero_0.CharacterMesh0"; g_objFollowSkel.shortName = L"CharacterMesh0";
    g_objExternalCutCam.kind    = MockObjKind::ExternalCutCamera;    g_objExternalCutCam.fullName = L"CameraActor /Game/Maps/Test.Test:PersistentLevel.SeqCutCam_0"; g_objExternalCutCam.shortName = L"SeqCutCam_0";
    g_objCreatedSeqPlayer.kind  = MockObjKind::CreatedSequencePlayer;g_objCreatedSeqPlayer.fullName = L"LevelSequencePlayer /Game/Maps/Test.Test:PersistentLevel.CreatedSeqPlayer_1"; g_objCreatedSeqPlayer.shortName = L"CreatedSeqPlayer_1";
    g_objSeqAsset.kind          = MockObjKind::SequenceAsset;        g_objSeqAsset.fullName = L"LevelSequence /Game/Cutscenes/CS_BossIntro.CS_BossIntro"; g_objSeqAsset.shortName = L"CS_BossIntro";
    g_objLevelSeqPlayerCdo.kind = MockObjKind::LevelSeqPlayerCdo;    g_objLevelSeqPlayerCdo.fullName = L"LevelSequencePlayer /Script/LevelSequence.Default__LevelSequencePlayer";
    g_objKismetStringCdo.kind   = MockObjKind::KismetStringCdo;      g_objKismetStringCdo.fullName = L"KismetStringLibrary /Script/Engine.Default__KismetStringLibrary";

    g_clsActor.shortName          = L"Actor";
    g_clsCameraActor.shortName    = L"CameraActor";        g_clsCameraActor.superObj    = &g_clsActor;
    g_clsFollowHero.shortName     = L"BP_HeroCharacter_C"; g_clsFollowHero.superObj     = &g_clsActor;
    g_clsSkeletalMesh.shortName   = L"SkeletalMeshComponent";
    g_clsLevelSeqPlayer.shortName = L"LevelSequencePlayer";

    for (size_t i = 0; i < kMockSpawnedCamPoolSize; ++i) {
        g_objSpawnedCams[i].classObj = &g_clsCameraActor;
        g_objSpawnedCams[i].objRef0  = &g_objCamComp;
    }
    g_objFollowActor.classObj      = &g_clsFollowHero;
    g_objFollowSkel.classObj       = &g_clsSkeletalMesh;
    g_objFollowSkel.outerObj       = &g_objFollowActor;
    g_objCreatedSeqPlayer.classObj = &g_clsLevelSeqPlayer;
    g_objSeqPlayer.classObj        = &g_clsLevelSeqPlayer;

    g_lp0PtrSlot = &g_objLp0;
    g_objGi.localPlayersArr = { &g_lp0PtrSlot, 1, 1 };
    g_objLp0.objRef0        = &g_objPc;
    g_objPc.objRef0         = &g_objCam;
    g_objPc.objRef1         = &g_objFollowActor;
    g_objSeqActor.objRef0   = &g_objSeqPlayer;
    g_objSeqActor.objRef1   = &g_objSeqAsset;
    g_objFollowActor.objRef0= &g_objFollowSkel;
    g_objFollowSkel.objRef0 = &g_objFollowActor;
    g_objCam.objRef0        = &g_objFollowActor;

    g_propUseFixedFrameRate = { L"bUseFixedFrameRate", L"BoolProperty", static_cast<int32_t>(offsetof(MockUObject, bitfieldFlags)), 1, 1, 0, 0x04, nullptr, nullptr };
    g_propFixedFrameRate    = { L"FixedFrameRate", L"FloatProperty", static_cast<int32_t>(offsetof(MockUObject, fixedFrameRate)), 4, 1, 0, 0, nullptr, nullptr };
    g_propShowHud           = { L"bShowHUD", L"BoolProperty", static_cast<int32_t>(offsetof(MockUObject, bitfieldFlags)), 1, 1, 0, 0x08, nullptr, nullptr };
    g_propEnableFading      = { L"bEnableFading", L"BoolProperty", static_cast<int32_t>(offsetof(MockUObject, bitfieldFlags)), 1, 1, 0, 0x10, nullptr, nullptr };
    g_propHoldFade          = { L"bHoldFadeWhenFinished", L"BoolProperty", static_cast<int32_t>(offsetof(MockUObject, bitfieldFlags)), 1, 1, 0, 0x20, nullptr, nullptr };
    g_propFadeAmount        = { L"FadeAmount", L"DoubleProperty", static_cast<int32_t>(offsetof(MockUObject, scalar0)), 8, 1, 0, 0, nullptr, nullptr };
    g_propFadeTimeRem       = { L"FadeTimeRemaining", L"DoubleProperty", static_cast<int32_t>(offsetof(MockUObject, scalar1)), 8, 1, 0, 0, nullptr, nullptr };
    g_propCamMgr            = { L"PlayerCameraManager", L"ObjectProperty", static_cast<int32_t>(offsetof(MockUObject, objRef0)), 8, 1, 0, 0, nullptr, nullptr };
    g_propSeqPlayer         = { L"SequencePlayer", L"ObjectProperty", static_cast<int32_t>(offsetof(MockUObject, objRef0)), 8, 1, 0, 0, nullptr, nullptr };
    g_propSeqAsset          = { L"LevelSequenceAsset", L"ObjectProperty", static_cast<int32_t>(offsetof(MockUObject, objRef1)), 8, 1, 0, 0, nullptr, nullptr };
    g_propMyHud             = { L"MyHUD", L"ObjectProperty", static_cast<int32_t>(offsetof(MockUObject, objRef0)), 8, 1, 0, 0, nullptr, nullptr };
    g_propLpPc              = { L"PlayerController", L"ObjectProperty", static_cast<int32_t>(offsetof(MockUObject, objRef0)), 8, 1, 0, 0, nullptr, nullptr };
    g_propLpElem            = { L"LocalPlayers_Inner", L"ObjectProperty", 0, 8, 1, 0, 0, nullptr, nullptr };
    g_propLocalPlayers      = { L"LocalPlayers", L"ArrayProperty", static_cast<int32_t>(offsetof(MockUObject, localPlayersArr)), 16, 1, 0, 0, nullptr, &g_propLpElem };
    g_propGusResX           = { L"ResolutionSizeX", L"UInt32Property", static_cast<int32_t>(offsetof(MockUObject, resSizeX)), 4, 1, 0, 0, nullptr, nullptr };
    g_propGusResY           = { L"ResolutionSizeY", L"UInt32Property", static_cast<int32_t>(offsetof(MockUObject, resSizeY)), 4, 1, 0, 0, nullptr, nullptr };
    g_propGusPrefFs         = { L"PreferredFullscreenMode", L"IntProperty", static_cast<int32_t>(offsetof(MockUObject, preferredFullscreenMode)), 4, 1, 0, 0, nullptr, nullptr };
    g_propGusDesW           = { L"DesiredScreenWidth", L"IntProperty", static_cast<int32_t>(offsetof(MockUObject, desiredScreenWidth)), 4, 1, 0, 0, nullptr, nullptr };
    g_propGusDesH           = { L"DesiredScreenHeight", L"IntProperty", static_cast<int32_t>(offsetof(MockUObject, desiredScreenHeight)), 4, 1, 0, 0, nullptr, nullptr };
    g_propGusLastConfDesW   = { L"LastUserConfirmedDesiredScreenWidth", L"IntProperty", static_cast<int32_t>(offsetof(MockUObject, lastConfirmedDesiredW)), 4, 1, 0, 0, nullptr, nullptr };
    g_propGusLastConfDesH   = { L"LastUserConfirmedDesiredScreenHeight", L"IntProperty", static_cast<int32_t>(offsetof(MockUObject, lastConfirmedDesiredH)), 4, 1, 0, 0, nullptr, nullptr };
    g_propPcPawn            = { L"Pawn", L"ObjectProperty", static_cast<int32_t>(offsetof(MockUObject, objRef1)), 8, 1, 0, 0, nullptr, nullptr };
    g_propPcAckPawn         = { L"AcknowledgedPawn", L"ObjectProperty", static_cast<int32_t>(offsetof(MockUObject, objRef1)), 8, 1, 0, 0, nullptr, nullptr };
    g_propCamComp           = { L"CameraComponent", L"ObjectProperty", static_cast<int32_t>(offsetof(MockUObject, objRef0)), 8, 1, 0, 0, nullptr, nullptr };
    g_propCamFov            = { L"FieldOfView", L"DoubleProperty", static_cast<int32_t>(offsetof(MockUObject, scalar0)), 8, 1, 0, 0, nullptr, nullptr };
    g_propCamAspect         = { L"AspectRatio", L"DoubleProperty", static_cast<int32_t>(offsetof(MockUObject, scalar1)), 8, 1, 0, 0, nullptr, nullptr };
    g_propCamConstrain      = { L"bConstrainAspectRatio", L"BoolProperty", static_cast<int32_t>(offsetof(MockUObject, bitfieldFlags)), 1, 1, 0, 0x40, nullptr, nullptr };
    g_propActorMesh         = { L"Mesh", L"ObjectProperty", static_cast<int32_t>(offsetof(MockUObject, objRef0)), 8, 1, 0, 0, nullptr, nullptr };
    g_propCompOwner         = { L"Owner", L"ObjectProperty", static_cast<int32_t>(offsetof(MockUObject, objRef0)), 8, 1, 0, 0, nullptr, nullptr };
    g_propPcmViewTarget     = { L"ViewTarget", L"StructProperty", static_cast<int32_t>(offsetof(MockUObject, objRef0)), 8, 1, 0, 0, nullptr, nullptr };
    g_propPcmPendingVt      = { L"PendingViewTarget", L"StructProperty", static_cast<int32_t>(offsetof(MockUObject, objRef2)), 8, 1, 0, 0, nullptr, nullptr };
    g_propPcmBlendTime      = { L"BlendTimeToGo", L"FloatProperty", static_cast<int32_t>(offsetof(MockUObject, blendTimeToGoF)), 4, 1, 0, 0, nullptr, nullptr };
    g_propPcmBlendParams    = { L"BlendParams", L"StructProperty", static_cast<int32_t>(offsetof(MockUObject, blendParams)), static_cast<int32_t>(sizeof(MockUObject::MockBlendParamsData)), 1, 0, 0, nullptr, nullptr };
    g_propBpLock            = { L"bLockOutgoing", L"BoolProperty", static_cast<int32_t>(offsetof(MockUObject::MockBlendParamsData, lockFlag)), 1, 1, 0, 0x01, nullptr, nullptr };
    g_propBpExp             = { L"BlendExp", L"FloatProperty", static_cast<int32_t>(offsetof(MockUObject::MockBlendParamsData, expF)), 4, 1, 0, 0, &g_propBpLock, nullptr };
    g_propBpFunc            = { L"BlendFunction", L"ByteProperty", static_cast<int32_t>(offsetof(MockUObject::MockBlendParamsData, funcB)), 1, 1, 0, 0, &g_propBpExp, nullptr };
    g_propBpTime            = { L"BlendTime", L"FloatProperty", static_cast<int32_t>(offsetof(MockUObject::MockBlendParamsData, timeF)), 4, 1, 0, 0, &g_propBpFunc, nullptr };
    g_structBlendParams.firstProp = &g_propBpTime;
    g_propTvtTarget         = { L"Target", L"ObjectProperty", 0, 8, 1, 0, 0, nullptr, nullptr };
    g_structTViewTarget.firstProp = &g_propTvtTarget;

    g_propIntPointY = { L"Y", L"IntProperty", 4, 4, 1, 0, 0, nullptr, nullptr };
    g_propIntPointX = { L"X", L"IntProperty", 0, 4, 1, 0, 0, &g_propIntPointY, nullptr };
    g_structIntPoint.firstProp = &g_propIntPointX;

    g_propFnVal = { L"Value", L"IntProperty", 0, 4, 1, 0, 0, nullptr, nullptr };
    g_structFrameNumber.firstProp = &g_propFnVal;
    g_propFtSub = { L"SubFrame", L"FloatProperty", 4, 4, 1, 0, 0, nullptr, nullptr };
    g_propFtFn  = { L"FrameNumber", L"StructProperty", 0, 4, 1, 0, 0, &g_propFtSub, nullptr };
    g_structFrameTime.firstProp = &g_propFtFn;
    g_propQftRate = { L"Rate", L"StructProperty", 8, 8, 1, 0, 0, nullptr, nullptr };
    g_propQftTime = { L"Time", L"StructProperty", 0, 8, 1, 0, 0, &g_propQftRate, nullptr };
    g_structQualifiedFrameTime.firstProp = &g_propQftTime;
    g_propPpHasJumped = { L"bHasJumped", L"BoolProperty", 16, 1, 1, 0, 0x01, nullptr, nullptr };
    g_propPpUpdateMethod = { L"UpdateMethod", L"ByteProperty", 9, 1, 1, 0, 0, &g_propPpHasJumped, nullptr };
    g_propPpPosType = { L"PositionType", L"ByteProperty", 8, 1, 1, 0, 0, &g_propPpUpdateMethod, nullptr };
    g_propPpFrame = { L"Frame", L"StructProperty", 0, 8, 1, 0, 0, &g_propPpPosType, nullptr };
    g_structPlaybackParams.firstProp = &g_propPpFrame;

    g_structVector.firstProp    = &g_propVecX;
    g_structRotator.firstProp   = &g_propRotPitch;
    g_structQuat.firstProp      = &g_propQuatX;
    g_structTransform.firstProp = &g_propTfRot;

    g_pGetCvarF_Ret  = { L"ReturnValue", L"FloatProperty", 16, 4, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pGetCvarF_Name = { L"VariableName", L"StrProperty", 0, 16, 1, kCpfParm, 0, &g_pGetCvarF_Ret, nullptr };
    g_fnGetCvarFloat = { L"GetConsoleVariableFloatValue", 24, &g_pGetCvarF_Name };

    g_pGetCvarI_Ret  = { L"ReturnValue", L"IntProperty", 16, 4, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pGetCvarI_Name = { L"VariableName", L"StrProperty", 0, 16, 1, kCpfParm, 0, &g_pGetCvarI_Ret, nullptr };
    g_fnGetCvarInt   = { L"GetConsoleVariableIntValue", 24, &g_pGetCvarI_Name };

    g_pGetCvarS_Ret  = { L"ReturnValue", L"StrProperty", 16, 16, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pGetCvarS_Name = { L"VariableName", L"StrProperty", 0, 16, 1, kCpfParm, 0, &g_pGetCvarS_Ret, nullptr };
    g_fnGetCvarStr   = { L"GetConsoleVariableStringValue", 32, &g_pGetCvarS_Name };

    g_pExec_Pc  = { L"SpecificPlayer", L"ObjectProperty", 24, 8, 1, kCpfParm, 0, nullptr, nullptr };
    g_pExec_Cmd = { L"Command", L"StrProperty", 8, 16, 1, kCpfParm, 0, &g_pExec_Pc, nullptr };
    g_pExec_Ctx = { L"WorldContextObject", L"ObjectProperty", 0, 8, 1, kCpfParm, 0, &g_pExec_Cmd, nullptr };
    g_fnExecConsole = { L"ExecuteConsoleCommand", 32, &g_pExec_Ctx };

    g_pFrameCnt_Ret   = { L"ReturnValue", L"Int64Property", 0, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetFrameCount = { L"GetFrameCount", 8, &g_pFrameCnt_Ret };

    g_pWorldDt_Ret = { L"ReturnValue", L"FloatProperty", 8, 4, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pWorldDt_Ctx = { L"WorldContextObject", L"ObjectProperty", 0, 8, 1, kCpfParm, 0, &g_pWorldDt_Ret, nullptr };
    g_fnGetWorldDt = { L"GetWorldDeltaSeconds", 16, &g_pWorldDt_Ctx };

    g_pGetDil_Ret = { L"ReturnValue", L"FloatProperty", 8, 4, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pGetDil_Ctx = { L"WorldContextObject", L"ObjectProperty", 0, 8, 1, kCpfParm, 0, &g_pGetDil_Ret, nullptr };
    g_fnGetDil    = { L"GetGlobalTimeDilation", 16, &g_pGetDil_Ctx };

    g_pSetDil_Val = { L"TimeDilation", L"FloatProperty", 8, 4, 1, kCpfParm, 0, nullptr, nullptr };
    g_pSetDil_Ctx = { L"WorldContextObject", L"ObjectProperty", 0, 8, 1, kCpfParm, 0, &g_pSetDil_Val, nullptr };
    g_fnSetDil    = { L"SetGlobalTimeDilation", 16, &g_pSetDil_Ctx };

    g_pRealTime_Ret = { L"ReturnValue", L"FloatProperty", 8, 4, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pRealTime_Ctx = { L"WorldContextObject", L"ObjectProperty", 0, 8, 1, kCpfParm, 0, &g_pRealTime_Ret, nullptr };
    g_fnGetRealTime = { L"GetRealTimeSeconds", 16, &g_pRealTime_Ctx };

    g_pGetPc0_Ret = { L"ReturnValue", L"ObjectProperty", 16, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pGetPc0_Idx = { L"PlayerIndex", L"IntProperty", 8, 4, 1, kCpfParm, 0, &g_pGetPc0_Ret, nullptr };
    g_pGetPc0_Ctx = { L"WorldContextObject", L"ObjectProperty", 0, 8, 1, kCpfParm, 0, &g_pGetPc0_Idx, nullptr };
    g_fnGetPc0    = { L"GetPlayerController", 24, &g_pGetPc0_Ctx };

    g_pGetGus_Ret = { L"ReturnValue", L"ObjectProperty", 0, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetGus    = { L"GetGameUserSettings", 8, &g_pGetGus_Ret };

    g_pGetRes_Ret    = { L"ReturnValue", L"StructProperty", 0, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetScreenRes = { L"GetScreenResolution", 8, &g_pGetRes_Ret };

    g_pSetRes_Val    = { L"Resolution", L"StructProperty", 0, 8, 1, kCpfParm, 0, nullptr, nullptr };
    g_fnSetScreenRes = { L"SetScreenResolution", 8, &g_pSetRes_Val };

    g_pGetFs_Ret  = { L"ReturnValue", L"ByteProperty", 0, 1, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetFsMode = { L"GetFullscreenMode", 8, &g_pGetFs_Ret };

    g_pSetFs_Val  = { L"InFullscreenMode", L"ByteProperty", 0, 1, 1, kCpfParm, 0, nullptr, nullptr };
    g_fnSetFsMode = { L"SetFullscreenMode", 8, &g_pSetFs_Val };

    g_pApplyRes_Chk = { L"bCheckForCommandLineOverrides", L"BoolProperty", 0, 1, 1, kCpfParm, 0x01, nullptr, nullptr };
    g_fnApplyRes    = { L"ApplyResolutionSettings", 8, &g_pApplyRes_Chk };

    g_pIsVsync_Ret = { L"ReturnValue", L"BoolProperty", 0, 1, 1, kCpfParm | kCpfReturnParm, 0x01, nullptr, nullptr };
    g_fnIsVsync    = { L"IsVSyncEnabled", 8, &g_pIsVsync_Ret };

    g_pSetVsync_Val = { L"bEnable", L"BoolProperty", 0, 1, 1, kCpfParm, 0x01, nullptr, nullptr };
    g_fnSetVsync    = { L"SetVSyncEnabled", 8, &g_pSetVsync_Val };

    g_pGetFpsLim_Ret = { L"ReturnValue", L"FloatProperty", 0, 4, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetFpsLim    = { L"GetFrameRateLimit", 8, &g_pGetFpsLim_Ret };

    g_pSetFpsLim_Val = { L"NewLimit", L"FloatProperty", 0, 4, 1, kCpfParm, 0, nullptr, nullptr };
    g_fnSetFpsLim    = { L"SetFrameRateLimit", 8, &g_pSetFpsLim_Val };

    g_pIsHdrOut_Ret  = { L"ReturnValue", L"BoolProperty", 0, 1, 1, kCpfParm | kCpfReturnParm, 0x01, nullptr, nullptr };
    g_fnIsHdrOut     = { L"IsHDRDisplayOutputEnabled", 8, &g_pIsHdrOut_Ret };

    g_fnApplyNonRes  = { L"ApplyNonResolutionSettings", 0, nullptr };

    g_pResScale_Max  = { L"MaxScaleValue", L"FloatProperty", 12, 4, 1, kCpfParm, 0, nullptr, nullptr };
    g_pResScale_Min  = { L"MinScaleValue", L"FloatProperty", 8, 4, 1, kCpfParm, 0, &g_pResScale_Max, nullptr };
    g_pResScale_Val  = { L"CurrentScaleValue", L"FloatProperty", 4, 4, 1, kCpfParm, 0, &g_pResScale_Min, nullptr };
    g_pResScale_Norm = { L"CurrentScaleNormalized", L"FloatProperty", 0, 4, 1, kCpfParm, 0, &g_pResScale_Val, nullptr };
    g_fnGetResScaleInfo = { L"GetResolutionScaleInformationEx", 16, &g_pResScale_Norm };

    g_pSetResScale_Val = { L"NewScaleValue", L"FloatProperty", 0, 4, 1, kCpfParm, 0, nullptr, nullptr };
    g_fnSetResScaleVal = { L"SetResolutionScaleValueEx", 8, &g_pSetResScale_Val };

    for (int i = 0; i < 10; ++i) {
        g_pSgGet_Ret[i] = { L"ReturnValue", L"IntProperty", 0, 4, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
        g_fnSgGet[i]    = { kMockSgGetters[i], 8, &g_pSgGet_Ret[i] };
        g_pSgSet_Val[i] = { L"Value", L"IntProperty", 0, 4, 1, kCpfParm, 0, nullptr, nullptr };
        g_fnSgSet[i]    = { kMockSgSetters[i], 8, &g_pSgSet_Val[i] };
    }

    g_pGetHud_Ret = { L"ReturnValue", L"ObjectProperty", 0, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetHud    = { L"GetHUD", 8, &g_pGetHud_Ret };

    g_pIsCuts_Ret   = { L"ReturnValue", L"BoolProperty", 0, 1, 1, kCpfParm | kCpfReturnParm, 0x01, nullptr, nullptr };
    g_fnIsCamCutsDis= { L"GetDisableCameraCuts", 8, &g_pIsCuts_Ret };

    g_pSetCuts_Val   = { L"bDisable", L"BoolProperty", 0, 1, 1, kCpfParm, 0x01, nullptr, nullptr };
    g_fnSetCamCutsDis= { L"SetDisableCameraCuts", 8, &g_pSetCuts_Val };

    g_fnStopCameraFade = { L"StopCameraFade", 0, nullptr };

    g_pBeginSp_Ret  = { L"ReturnValue", L"ObjectProperty", 120, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pBeginSp_Coll = { L"CollisionHandlingOverride", L"ByteProperty", 112, 1, 1, kCpfParm, 0, &g_pBeginSp_Ret, nullptr };
    g_pBeginSp_Tf   = { L"SpawnTransform", L"StructProperty", 16, 48, 1, kCpfParm, 0, &g_pBeginSp_Coll, nullptr };
    g_pBeginSp_Cls  = { L"ActorClass", L"ObjectProperty", 8, 8, 1, kCpfParm, 0, &g_pBeginSp_Tf, nullptr };
    g_pBeginSp_Ctx  = { L"WorldContextObject", L"ObjectProperty", 0, 8, 1, kCpfParm, 0, &g_pBeginSp_Cls, nullptr };
    g_fnBeginSpawnActor = { L"BeginDeferredActorSpawnFromClass", 128, &g_pBeginSp_Ctx };

    g_pFinSp_Ret   = { L"ReturnValue", L"ObjectProperty", 112, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pFinSp_Tf    = { L"SpawnTransform", L"StructProperty", 8, 48, 1, kCpfParm, 0, &g_pFinSp_Ret, nullptr };
    g_pFinSp_Actor = { L"Actor", L"ObjectProperty", 0, 8, 1, kCpfParm, 0, &g_pFinSp_Tf, nullptr };
    g_fnFinishSpawnActor = { L"FinishSpawningActor", 120, &g_pFinSp_Actor };

    g_pSetLocRot_Tel   = { L"bTeleport", L"BoolProperty", 49, 1, 1, kCpfParm, 0x01, nullptr, nullptr };
    g_pSetLocRot_Sweep = { L"bSweep", L"BoolProperty", 48, 1, 1, kCpfParm, 0x01, &g_pSetLocRot_Tel, nullptr };
    g_pSetLocRot_Rot   = { L"NewRotation", L"StructProperty", 12, 12, 1, kCpfParm, 0, &g_pSetLocRot_Sweep, nullptr };
    g_pSetLocRot_Loc   = { L"NewLocation", L"StructProperty", 0, 12, 1, kCpfParm, 0, &g_pSetLocRot_Rot, nullptr };
    g_fnSetActorLocRot = { L"K2_SetActorLocationAndRotation", 64, &g_pSetLocRot_Loc };

    g_pGetLoc_Ret   = { L"ReturnValue", L"StructProperty", 0, 12, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetActorLoc = { L"K2_GetActorLocation", 24, &g_pGetLoc_Ret };

    g_pGetRot_Ret   = { L"ReturnValue", L"StructProperty", 0, 12, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetActorRot = { L"K2_GetActorRotation", 24, &g_pGetRot_Ret };

    g_fnDestroyActor = { L"K2_DestroyActor", 0, nullptr };

    g_pGetCamComp_Ret = { L"ReturnValue", L"ObjectProperty", 0, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetCamComp    = { L"GetCameraComponent", 8, &g_pGetCamComp_Ret };

    g_pSetFov_Val = { L"InFieldOfView", L"FloatProperty", 0, 4, 1, kCpfParm, 0, nullptr, nullptr };
    g_fnSetFov    = { L"SetFieldOfView", 8, &g_pSetFov_Val };

    g_pDoesSock_Ret     = { L"ReturnValue", L"BoolProperty", 8, 1, 1, kCpfParm | kCpfReturnParm, 0x01, nullptr, nullptr };
    g_pDoesSock_Name    = { L"InSocketName", L"NameProperty", 0, 8, 1, kCpfParm, 0, &g_pDoesSock_Ret, nullptr };
    g_fnDoesSocketExist = { L"DoesSocketExist", 16, &g_pDoesSock_Name };

    g_pGetSockLoc_Ret  = { L"ReturnValue", L"StructProperty", 8, 12, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pGetSockLoc_Name = { L"InSocketName", L"NameProperty", 0, 8, 1, kCpfParm, 0, &g_pGetSockLoc_Ret, nullptr };
    g_fnGetSocketLoc   = { L"GetSocketLocation", 32, &g_pGetSockLoc_Name };

    g_pSetVt_Lock     = { L"bLockOutgoing", L"BoolProperty", 20, 1, 1, kCpfParm, 0x01, nullptr, nullptr };
    g_pSetVt_Exp      = { L"BlendExp", L"FloatProperty", 16, 4, 1, kCpfParm, 0, &g_pSetVt_Lock, nullptr };
    g_pSetVt_Func     = { L"BlendFunc", L"ByteProperty", 12, 1, 1, kCpfParm, 0, &g_pSetVt_Exp, nullptr };
    g_pSetVt_Time     = { L"BlendTime", L"FloatProperty", 8, 4, 1, kCpfParm, 0, &g_pSetVt_Func, nullptr };
    g_pSetVt_Target   = { L"NewViewTarget", L"ObjectProperty", 0, 8, 1, kCpfParm, 0, &g_pSetVt_Time, nullptr };
    g_fnSetViewTarget = { L"SetViewTargetWithBlend", 24, &g_pSetVt_Target };

    g_pGetVt_Ret      = { L"ReturnValue", L"ObjectProperty", 0, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetViewTarget = { L"GetViewTarget", 8, &g_pGetVt_Ret };

    g_pCreateSeq_Ret    = { L"ReturnValue", L"ObjectProperty", 16, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pCreateSeq_Asset  = { L"InLevelSequence", L"ObjectProperty", 8, 8, 1, kCpfParm, 0, &g_pCreateSeq_Ret, nullptr };
    g_pCreateSeq_Ctx    = { L"WorldContextObject", L"ObjectProperty", 0, 8, 1, kCpfParm, 0, &g_pCreateSeq_Asset, nullptr };
    g_fnCreateSeqPlayer = { L"CreateLevelSequencePlayer", 24, &g_pCreateSeq_Ctx };

    g_pGetSeq_Ret       = { L"ReturnValue", L"ObjectProperty", 0, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetSequence     = { L"GetSequence", 8, &g_pGetSeq_Ret };
    g_pGetIsPlaying_Ret = { L"ReturnValue", L"BoolProperty", 0, 1, 1, kCpfParm | kCpfReturnParm, 0x01u, nullptr, nullptr };
    g_fnGetIsPlaying    = { L"IsPlaying", 8, &g_pGetIsPlaying_Ret };

    g_fnSeqPlay        = { L"Play", 0, nullptr };
    g_fnSeqPlayLooping = { L"PlayLooping", 0, nullptr };
    g_fnSeqPlayTo      = { L"PlayTo", 0, nullptr };
    g_fnSeqStop        = { L"Stop", 0, nullptr };
    g_fnSeqStopCur     = { L"StopAtCurrentTime", 0, nullptr };

    g_pSetRange_Sub   = { L"SubFrames", L"FloatProperty", 8, 4, 1, kCpfParm, 0, nullptr, nullptr };
    g_pSetRange_Dur   = { L"Duration", L"IntProperty", 4, 4, 1, kCpfParm, 0, nullptr, nullptr };
    g_pSetRange_Start = { L"StartFrame", L"IntProperty", 0, 4, 1, kCpfParm, 0, &g_pSetRange_Dur, nullptr };
    g_fnSetFrameRange = { L"SetFrameRange", 8, &g_pSetRange_Start };

    g_pGetStart_Ret    = { L"ReturnValue", L"StructProperty", 0, 16, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetStartTime   = { L"GetStartTime", 16, &g_pGetStart_Ret };
    g_pGetCur_Ret      = { L"ReturnValue", L"StructProperty", 0, 16, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetCurrentTime = { L"GetCurrentTime", 16, &g_pGetCur_Ret };
    g_pGetEnd_Ret      = { L"ReturnValue", L"StructProperty", 0, 16, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_fnGetEndTime     = { L"GetEndTime", 16, &g_pGetEnd_Ret };
    g_pSetPos_Params   = { L"PlaybackParams", L"StructProperty", 0, 24, 1, kCpfParm, 0, nullptr, nullptr };
    g_fnSetPlaybackPos = { L"SetPlaybackPosition", 24, &g_pSetPos_Params };

    g_pConvStrName_Ret   = { L"ReturnValue", L"NameProperty", 16, 8, 1, kCpfParm | kCpfReturnParm, 0, nullptr, nullptr };
    g_pConvStrName_In    = { L"InString", L"StrProperty", 0, 16, 1, kCpfParm, 0, &g_pConvStrName_Ret, nullptr };
    g_fnConvStringToName = { L"Conv_StringToName", 24, &g_pConvStrName_In };

    for (size_t i = 0; i < 128; ++i) {
        g_extraActors[i].fullName = L"Actor /Game/Test:PersistentLevel.Other_" + std::to_wstring(i);
        g_extraActors[i].classObj = &g_clsActor;
    }
    g_reloadedPlayLooping = g_fnSeqPlayLooping;
    g_objItems = {
        { &g_objGe, false, 100 },               // 0
        { &g_objGi, false, 101 },               // 1
        { &g_objPc, false, 102 },               // 2
        { &g_objWorld1, false, 103 },           // 3
        { &g_objWorld2, false, 104 },           // 4
        { &g_objKsl, false, 105 },              // 5
        { &g_objGps, false, 106 },              // 6
        { &g_objGusCdo, false, 107 },           // 7
        { &g_objGusInst, false, 108 },          // 8
        { &g_objHud, false, 109 },              // 9
        { &g_objCam, false, 110 },              // 10
        { &g_objSeqActor, false, 111 },         // 11
        { &g_objSeqPlayer, false, 112 },        // 12
        { &g_objSlomo, false, 113 },            // 13
        { &g_objLp0, false, 114 },              // 14
        { &g_objSpawnedCams[0], true, 115 },   // 15
        { &g_objCamComp, false, 116 },          // 16
        { &g_objFollowActor, false, 117 },      // 17
        { &g_objFollowSkel, false, 118 },       // 18
        { &g_objExternalCutCam, false, 119 },   // 19
        { &g_objCreatedSeqPlayer, false, 120 }, // 20
        { &g_objSeqAsset, false, 121 },         // 21
        { &g_objSpawnedCams[1], true, 122 },    // 22
        { &g_objSpawnedCams[2], true, 123 },    // 23
        { &g_objSpawnedCams[3], true, 124 },    // 24
        { &g_fnSeqPlay, false, 125 },           // 25
        { &g_fnSeqPlayLooping, false, 0 },      // 26
        { &g_fnSeqPlayTo, false, 127 },
        { &g_fnCreateSeqPlayer, false, 128 },
        { &g_fnSetCamCutsDis, false, 129 },
        { &g_fnSetViewTarget, false, 130 },
        { &g_structVector, false, 0 },
        { &g_structRotator, false, 132 },
        { &g_structTViewTarget, false, 133 },
        { &g_objKismetStringCdo, false, 134 },
    };
    });
}

int FindSpawnedCamIdx(const void* ptr) {
    for (size_t i = 0; i < kMockSpawnedCamPoolSize; ++i) {
        if (ptr == &g_objSpawnedCams[i]) return static_cast<int>(i);
    }
    return -1;
}

size_t ItemIdxForSpawnedCam(int slotIdx) {
    return (slotIdx == 0) ? 15u : static_cast<size_t>(21 + slotIdx);
}

bool AnySpawnedCamAlive() {
    for (size_t i = 0; i < kMockSpawnedCamPoolSize; ++i) {
        if (g_spawnedCamAlive[i]) return true;
    }
    return false;
}

MockUObject* ActiveSpawnedCam() {
    int idx = FindSpawnedCamIdx(g_currentViewTarget);
    if (idx >= 0 && g_spawnedCamAlive[idx]) return &g_objSpawnedCams[idx];
    idx = FindSpawnedCamIdx(g_lastSpawnedCam);
    if (idx >= 0 && g_spawnedCamAlive[idx]) return &g_objSpawnedCams[idx];
    for (size_t i = 0; i < kMockSpawnedCamPoolSize; ++i) {
        if (g_spawnedCamAlive[i]) return &g_objSpawnedCams[i];
    }
    return &g_objSpawnedCams[0];
}

std::mutex g_schemaMu;

void SyncDynamicSchemas() {
    InitMockSchemaOnce();
    std::lock_guard lock(g_schemaMu);
    const bool d      = g_state.ue5DoubleLayout;
    const bool objEnc = g_state.useObjectPtrEncoding;
    const bool badSeq = g_state.badSeqSetFrameRangeSchema;
    static bool s_synced = false;
    static bool s_d      = false;
    static bool s_objEnc = false;
    static bool s_badSeq = false;
    if (s_synced && d == s_d && objEnc == s_objEnc && badSeq == s_badSeq) {
        return;
    }
    s_synced = true;
    s_d      = d;
    s_objEnc = objEnc;
    s_badSeq = badSeq;
    const wchar_t* clsNm = d ? L"DoubleProperty" : L"FloatProperty";
    const int32_t ssz    = d ? 8 : 4;
    const int32_t vSz    = d ? 24 : 12;
    const int32_t qSz    = d ? 32 : 16;
    const int32_t tfSz   = d ? 96 : 48;

    g_propVecZ = { L"Z", clsNm, ssz * 2, ssz, 1, 0, 0, nullptr, nullptr };
    g_propVecY = { L"Y", clsNm, ssz, ssz, 1, 0, 0, &g_propVecZ, nullptr };
    g_propVecX = { L"X", clsNm, 0, ssz, 1, 0, 0, &g_propVecY, nullptr };

    g_propRotRoll  = { L"Roll", clsNm, ssz * 2, ssz, 1, 0, 0, nullptr, nullptr };
    g_propRotYaw   = { L"Yaw", clsNm, ssz, ssz, 1, 0, 0, &g_propRotRoll, nullptr };
    g_propRotPitch = { L"Pitch", clsNm, 0, ssz, 1, 0, 0, &g_propRotYaw, nullptr };

    g_propQuatW = { L"W", clsNm, ssz * 3, ssz, 1, 0, 0, nullptr, nullptr };
    g_propQuatZ = { L"Z", clsNm, ssz * 2, ssz, 1, 0, 0, &g_propQuatW, nullptr };
    g_propQuatY = { L"Y", clsNm, ssz, ssz, 1, 0, 0, &g_propQuatZ, nullptr };
    g_propQuatX = { L"X", clsNm, 0, ssz, 1, 0, 0, &g_propQuatY, nullptr };

    g_propTfScale = { L"Scale3D", L"StructProperty", qSz + (d ? 32 : 16), vSz, 1, 0, 0, nullptr, nullptr };
    g_propTfTrans = { L"Translation", L"StructProperty", qSz, vSz, 1, 0, 0, &g_propTfScale, nullptr };
    g_propTfRot   = { L"Rotation", L"StructProperty", 0, qSz, 1, 0, 0, &g_propTfTrans, nullptr };

    g_pBeginSp_Tf.size            = tfSz;
    g_pBeginSp_Coll.offset        = 16 + tfSz;
    g_pBeginSp_Ret.offset         = 24 + tfSz;
    g_fnBeginSpawnActor.parmsSize = static_cast<uint16_t>(32 + tfSz);

    g_pFinSp_Tf.size               = tfSz;
    g_pFinSp_Ret.offset            = 8 + tfSz;
    g_fnFinishSpawnActor.parmsSize = static_cast<uint16_t>(16 + tfSz);

    g_pSetLocRot_Loc.size        = vSz;
    g_pSetLocRot_Rot.offset      = vSz;
    g_pSetLocRot_Rot.size        = vSz;
    g_pSetLocRot_Sweep.offset    = vSz * 2;
    g_pSetLocRot_Tel.offset      = vSz * 2 + 1;
    g_fnSetActorLocRot.parmsSize = static_cast<uint16_t>(vSz * 2 + 8);

    g_pGetLoc_Ret.size        = vSz;
    g_fnGetActorLoc.parmsSize = static_cast<uint16_t>(vSz);
    g_pGetRot_Ret.size        = vSz;
    g_fnGetActorRot.parmsSize = static_cast<uint16_t>(vSz);
    g_pGetSockLoc_Ret.size    = vSz;
    g_fnGetSocketLoc.parmsSize= static_cast<uint16_t>(8 + vSz);

    const wchar_t* objClsNm = g_state.useObjectPtrEncoding ? L"ObjectPtrProperty" : L"ObjectProperty";
    g_propLpElem.clsName       = objClsNm;
    g_pCreateSeq_Ret.clsName   = objClsNm;
    g_pCreateSeq_Asset.clsName = objClsNm;
    g_pSetVt_Target.clsName    = objClsNm;
    g_pGetVt_Ret.clsName       = objClsNm;
    g_pGetSeq_Ret.clsName      = objClsNm;
    g_propSeqPlayer.clsName    = objClsNm;
    g_propSeqAsset.clsName     = objClsNm;
    g_propTvtTarget.clsName    = objClsNm;

    g_pSetRange_Start.clsName = g_state.badSeqSetFrameRangeSchema ? L"FloatProperty" : L"IntProperty";

    if (d) {
        g_pSetRange_Dur.next        = &g_pSetRange_Sub;
        g_fnSetFrameRange.parmsSize = 16;
    } else {
        g_pSetRange_Dur.next        = nullptr;
        g_fnSetFrameRange.parmsSize = 8;
    }
}

void UpdateCbCounters() {
    g_state.activePrePeCallbacks  = static_cast<int>(g_peCbs.size());
    g_state.activePostPeCallbacks = static_cast<int>(g_pePostCbs.size());
    g_state.activeCallbackCount   = static_cast<int>(g_engCbs.size() + g_vpCbs.size() + g_peCbs.size() + g_pePostCbs.size());
    int sh = 0;
    for (const auto& [fn, vec] : g_scriptHooks) {
        sh += static_cast<int>(vec.size());
    }
    g_state.activeScriptHookCount = sh;
}

void SyncObjectsFromState() {
    SyncDynamicSchemas();
    if (g_state.bUseFixedFrameRate) g_objGe.bitfieldFlags |= 0x04u;
    else                            g_objGe.bitfieldFlags &= ~0x04u;
    g_objGe.fixedFrameRate = g_state.fixedFrameRate;

    if (g_state.bShowHUD) g_objHud.bitfieldFlags |= 0x08u;
    else                  g_objHud.bitfieldFlags &= ~0x08u;

    if (g_state.bEnableFading) g_objCam.bitfieldFlags |= 0x10u;
    else                       g_objCam.bitfieldFlags &= ~0x10u;
    if (g_state.bHoldFadeWhenFinished) g_objCam.bitfieldFlags |= 0x20u;
    else                               g_objCam.bitfieldFlags &= ~0x20u;
    g_objCam.scalar0              = g_state.fadeAmount;
    g_objCam.scalar1              = g_state.fadeTimeRemaining;
    g_objCam.blendTimeToGoF       = static_cast<float>(g_state.blendTimeToGo);
    g_objCam.blendParams.timeF    = static_cast<float>(
        g_state.blendTotalTime > 0.0 ? g_state.blendTotalTime : g_state.blendTimeToGo);
    g_objCam.blendParams.funcB    = g_state.blendFunc;
    g_objCam.blendParams.expF     = static_cast<float>(g_state.blendExp);
    g_objCam.blendParams.lockFlag = g_state.lockOutgoing ? 1u : 0u;

    if (g_state.lastCameraConstrainAspect) g_objCamComp.bitfieldFlags |= 0x40u;
    else                                   g_objCamComp.bitfieldFlags &= ~0x40u;
    g_objCamComp.scalar0 = g_state.lastCameraFov;
    g_objCamComp.scalar1 = g_state.lastCameraAspectRatio;

    if (!AnySpawnedCamAlive()) {
        g_objSpawnedCams[0].vecX     = g_state.lastCameraX;
        g_objSpawnedCams[0].vecY     = g_state.lastCameraY;
        g_objSpawnedCams[0].vecZ     = g_state.lastCameraZ;
        g_objSpawnedCams[0].rotPitch = g_state.lastCameraPitch;
        g_objSpawnedCams[0].rotYaw   = g_state.lastCameraYaw;
        g_objSpawnedCams[0].rotRoll  = g_state.lastCameraRoll;
    }

    g_objFollowActor.vecX    = g_state.followActorX;
    g_objFollowActor.vecY    = g_state.followActorY;
    g_objFollowActor.vecZ    = g_state.followActorZ;
    g_objFollowActor.rotYaw  = g_state.followActorYaw;

    g_objGusInst.resSizeX                = static_cast<uint32_t>(g_state.screenResX);
    g_objGusInst.resSizeY                = static_cast<uint32_t>(g_state.screenResY);
    g_objGusInst.preferredFullscreenMode = g_state.preferredFullscreenMode;

    // Encode ObjectProperty slots according to `useObjectPtrEncoding` (catches raw-pointer reads!)
    g_propLpElem.clsName    = g_state.useObjectPtrEncoding ? L"ObjectPtrProperty" : L"ObjectProperty";
    g_lp0PtrSlot            = EncodeObjSlot(&g_objLp0);
    g_objLp0.objRef0        = EncodeObjSlot(&g_objPc);
    g_objPc.objRef0         = EncodeObjSlot(&g_objCam);
    g_objPc.objRef1         = EncodeObjSlot(g_state.hasFollowActor ? &g_objFollowActor : nullptr);
    g_objSeqActor.objRef0   = EncodeObjSlot(&g_objSeqPlayer);
    g_objSeqActor.objRef1   = EncodeObjSlot(&g_objSeqAsset);
    for (size_t i = 0; i < kMockSpawnedCamPoolSize; ++i) {
        g_objSpawnedCams[i].objRef0 = EncodeObjSlot(&g_objCamComp);
        const size_t itemIdx        = ItemIdxForSpawnedCam(static_cast<int>(i));
        g_objItems[itemIdx].unreachable = !g_spawnedCamAlive[i];
        g_objItems[itemIdx].obj         = g_spawnedCamAlive[i] ? &g_objSpawnedCams[i] : nullptr;
    }
    g_objFollowActor.objRef0= EncodeObjSlot(&g_objFollowSkel);
    g_objFollowSkel.objRef0 = EncodeObjSlot(&g_objFollowActor);

    void* vtPtr = &g_objFollowActor;
    if (g_state.viewTargetKind == 1) vtPtr = ActiveSpawnedCam();
    else if (g_state.viewTargetKind == 2) vtPtr = &g_objExternalCutCam;
    g_objCam.objRef0 = EncodeObjSlot(vtPtr);
    void* pvtPtr = nullptr;
    if (g_state.pendingViewTargetKind == 1) pvtPtr = ActiveSpawnedCam();
    else if (g_state.pendingViewTargetKind == 2) pvtPtr = &g_objExternalCutCam;
    else if (g_state.pendingViewTargetKind == 3) pvtPtr = &g_objFollowActor;
    g_objCam.objRef2 = EncodeObjSlot(pvtPtr);

    g_objItems[kPlaySlot].serial = g_state.replaceHookFunctions ? 225 : 125;
    g_objItems[kLoopSlot].obj = g_state.replaceHookFunctions ? &g_reloadedPlayLooping : &g_fnSeqPlayLooping;
    g_objItems[17].unreachable = !g_state.hasFollowActor;
    g_objItems[17].obj         = g_state.hasFollowActor ? &g_objFollowActor : nullptr;
    g_objItems[18].unreachable = !g_state.hasFollowActor;
    g_objItems[18].obj         = g_state.hasFollowActor ? &g_objFollowSkel : nullptr;
    g_objItems[20].unreachable = !g_state.createdSeqAlive;
    g_objItems[20].obj         = g_state.createdSeqAlive ? &g_objCreatedSeqPlayer : nullptr;
    if (!g_objItems[5].unreachable) {
        g_objItems[5].serial = g_state.zeroSerialKsl ? 0 : 105;
    }
    if (!g_objItems[17].unreachable) {
        g_objItems[17].serial = g_state.zeroSerialFollowActor ? 0 : 117;
    }
    if (!g_objItems[20].unreachable) {
        g_objItems[20].serial = g_state.zeroSerialCreatedSeq ? 0 : 120;
    }

    // Sync IntPoint X/Y offsets to test dynamic StaticFind reflection
    if (g_state.swapIntPointOffsets) {
        g_propIntPointX.offset = 4;
        g_propIntPointY.offset = 0;
    } else {
        g_propIntPointX.offset = 0;
        g_propIntPointY.offset = 4;
    }

    // Sync GC-destroyed GUObjectArray slots & bump serial numbers so FWeakObjectPtr returns nullptr safely!
    auto syncDestroy = [](size_t idx, MockUObject* objPtr, bool destroyed, bool& prevDestroyed) {
        if (destroyed && !prevDestroyed) {
            g_objItems[idx].obj         = nullptr;
            g_objItems[idx].unreachable = true;
            ++g_objItems[idx].serial;
        } else if (!destroyed && prevDestroyed) {
            g_objItems[idx].obj         = objPtr;
            g_objItems[idx].unreachable = false;
            ++g_objItems[idx].serial;
        }
        prevDestroyed = destroyed;
    };
    syncDestroy(9, &g_objHud, g_state.hudDestroyed, g_prevHudDestroyed);
    bool prevSeqCopy = g_prevSeqDestroyed;
    syncDestroy(11, &g_objSeqActor, g_state.seqDestroyed, prevSeqCopy);
    syncDestroy(12, &g_objSeqPlayer, g_state.seqDestroyed, g_prevSeqDestroyed);
    syncDestroy(3, &g_objWorld1, g_state.world1Destroyed, g_prevWorld1Destroyed);
    syncDestroy(5, &g_objKsl, g_state.kslDestroyed, g_prevKslDestroyed);
}

void SyncStateFromObjects() {
    g_state.bUseFixedFrameRate        = ((g_objGe.bitfieldFlags & 0x04u) != 0);
    g_state.fixedFrameRate            = g_objGe.fixedFrameRate;
    g_state.bShowHUD                  = ((g_objHud.bitfieldFlags & 0x08u) != 0);
    g_state.bEnableFading             = ((g_objCam.bitfieldFlags & 0x10u) != 0);
    g_state.bHoldFadeWhenFinished     = ((g_objCam.bitfieldFlags & 0x20u) != 0);
    g_state.fadeAmount                = g_objCam.scalar0;
    g_state.fadeTimeRemaining         = g_objCam.scalar1;
    g_state.screenResX                = static_cast<int32_t>(g_objGusInst.resSizeX);
    g_state.screenResY                = static_cast<int32_t>(g_objGusInst.resSizeY);
    g_state.preferredFullscreenMode   = g_objGusInst.preferredFullscreenMode;
    g_state.blendTimeToGo             = static_cast<double>(g_objCam.blendTimeToGoF);
    g_state.blendTotalTime            = static_cast<double>(g_objCam.blendParams.timeF);
    g_state.blendFunc                 = g_objCam.blendParams.funcB;
    g_state.blendExp                  = static_cast<double>(g_objCam.blendParams.expF);
    g_state.lockOutgoing              = (g_objCam.blendParams.lockFlag & 0x01u) != 0;
    g_state.lastCameraFov             = g_objCamComp.scalar0;
    g_state.lastCameraAspectRatio     = g_objCamComp.scalar1;
    g_state.lastCameraConstrainAspect = ((g_objCamComp.bitfieldFlags & 0x40u) != 0);
    const MockUObject* camView = ActiveSpawnedCam();
    g_state.lastCameraX               = camView->vecX;
    g_state.lastCameraY               = camView->vecY;
    g_state.lastCameraZ               = camView->vecZ;
    g_state.lastCameraPitch           = camView->rotPitch;
    g_state.lastCameraYaw             = camView->rotYaw;
    g_state.lastCameraRoll            = camView->rotRoll;
    void* vtDec = DecodeObjSlot(g_objCam.objRef0);
    if (FindSpawnedCamIdx(vtDec) >= 0) g_state.viewTargetKind = 1;
    else if (vtDec == &g_objExternalCutCam) g_state.viewTargetKind = 2;
    else g_state.viewTargetKind = 0;
    void* pvtDec = DecodeObjSlot(g_objCam.objRef2);
    if (FindSpawnedCamIdx(pvtDec) >= 0) g_state.pendingViewTargetKind = 1;
    else if (pvtDec == &g_objExternalCutCam) g_state.pendingViewTargetKind = 2;
    else if (pvtDec == &g_objFollowActor) g_state.pendingViewTargetKind = 3;
    else g_state.pendingViewTargetKind = 0;
}

void WriteMockVec(void* dst, double x, double y, double z) {
    auto* base = static_cast<uint8_t*>(dst);
    if (g_state.ue5DoubleLayout) {
        std::memcpy(base + 0, &x, 8);
        std::memcpy(base + 8, &y, 8);
        std::memcpy(base + 16, &z, 8);
    } else {
        float fx = static_cast<float>(x), fy = static_cast<float>(y), fz = static_cast<float>(z);
        std::memcpy(base + 0, &fx, 4);
        std::memcpy(base + 4, &fy, 4);
        std::memcpy(base + 8, &fz, 4);
    }
}

void ReadMockVec(const void* src, double& x, double& y, double& z) {
    const auto* base = static_cast<const uint8_t*>(src);
    if (g_state.ue5DoubleLayout) {
        std::memcpy(&x, base + 0, 8);
        std::memcpy(&y, base + 8, 8);
        std::memcpy(&z, base + 16, 8);
    } else {
        float fx = 0, fy = 0, fz = 0;
        std::memcpy(&fx, base + 0, 4);
        std::memcpy(&fy, base + 4, 4);
        std::memcpy(&fz, base + 8, 4);
        x = fx; y = fy; z = fz;
    }
}

void WriteMockRot(void* dst, double p, double y, double r) {
    WriteMockVec(dst, p, y, r);
}

void ReadMockRot(const void* src, double& p, double& y, double& r) {
    ReadMockVec(src, p, y, r);
}

void* CurrentActiveWorld() {
    if (g_state.useWorld2) return &g_objWorld2;
    return g_state.world1Destroyed ? nullptr : static_cast<void*>(&g_objWorld1);
}

} // namespace

#pragma warning(push)
#pragma warning(disable: 4190)

extern "C" {

void __fastcall Mock_CppUserModBase_Ctor(void* self) {
    new (self) MockCppUserModBaseLayout();
    ++g_state.baseCtorCalls;
    InitMockSchemaOnce();
}

void __fastcall Mock_CppUserModBase_Dtor(void* self) {
    if (self) {
        reinterpret_cast<MockCppUserModBaseLayout*>(self)->~MockCppUserModBaseLayout();
    }
    ++g_state.baseDtorCalls;
}

void __fastcall Mock_CppUserModBase_OnUpdate(void*)     { g_slotAnchor = 1; }
void __fastcall Mock_CppUserModBase_OnUnrealInit(void*) { g_slotAnchor = 2; }
void __fastcall Mock_CppUserModBase_Slot3(void*)        { g_slotAnchor = 3; }
void __fastcall Mock_CppUserModBase_Slot4(void*)        { g_slotAnchor = 4; }
void __fastcall Mock_CppUserModBase_Slot5(void*)        { g_slotAnchor = 5; }
void __fastcall Mock_CppUserModBase_Slot6(void*)        { g_slotAnchor = 6; }
void __fastcall Mock_CppUserModBase_Slot7(void*)        { g_slotAnchor = 7; }
void __fastcall Mock_CppUserModBase_Slot8(void*)        { g_slotAnchor = 8; }
void __fastcall Mock_CppUserModBase_Slot9(void*)        { g_slotAnchor = 9; }
void __fastcall Mock_CppUserModBase_Slot10(void*)       { g_slotAnchor = 10; }
void __fastcall Mock_CppUserModBase_Slot11(void*)       { g_slotAnchor = 11; }
void __fastcall Mock_CppUserModBase_Slot12(void*)       { g_slotAnchor = 12; }
void __fastcall Mock_CppUserModBase_Slot13(void*)       { g_slotAnchor = 13; }
void __fastcall Mock_CppUserModBase_Slot14(void*)       { g_slotAnchor = 14; }
void __fastcall Mock_CppUserModBase_Slot15(void*)       { g_slotAnchor = 15; }

void __fastcall Mock_RegisterOnUnrealInit(void* /*self*/, void(*cb)(void*)) {
    ++g_state.regOnUnrealInitCalls;
    g_registeredUnrealInitCb = cb;
}

bool __cdecl Mock_IsUe4ssInitialized() {
    return g_state.ue4ssInitialized;
}

bool __cdecl Mock_IsEngineTickAvailable() {
    return g_state.engineTickAvailable;
}

bool __cdecl Mock_IsInGameThreadRaw() {
    if (g_state.gameThreadId == 0) return false;
    return GetCurrentThreadId() == g_state.gameThreadId;
}

bool __cdecl Mock_IsGameThreadInitialized() {
    return g_state.gameThreadInitialized && (g_state.gameThreadId != 0);
}

void __fastcall Mock_FCallbackOptions_Ctor(FCallbackOptionsAbi* self) {
    new (self) FCallbackOptionsAbi();
}

void __fastcall Mock_FCallbackOptions_Dtor(FCallbackOptionsAbi* self) {
    self->~FCallbackOptionsAbi();
}

uint64_t __cdecl Mock_RegEngineTickPre(uecap::abi::EngineTickFn cb, FCallbackOptionsAbi /*opts*/) {
    std::lock_guard lock(g_cbMu);
    uint64_t id = g_nextCbId++;
    auto entry = std::make_shared<EngEntry>();
    entry->fn = std::move(cb);
    g_engCbs[id] = std::move(entry);
    ++g_state.regCallbackCalls;
    UpdateCbCounters();
    return id;
}

uint64_t __cdecl Mock_RegViewportTickPre(uecap::abi::ViewportTickFn cb, FCallbackOptionsAbi /*opts*/) {
    std::lock_guard lock(g_cbMu);
    uint64_t id = g_nextCbId++;
    auto entry = std::make_shared<VpEntry>();
    entry->fn = std::move(cb);
    g_vpCbs[id] = std::move(entry);
    ++g_state.regCallbackCalls;
    UpdateCbCounters();
    return id;
}

uint64_t __cdecl Mock_RegProcessEventPre(uecap::abi::ProcessEventFn cb, FCallbackOptionsAbi /*opts*/) {
    std::lock_guard lock(g_cbMu);
    uint64_t id = g_nextCbId++;
    auto entry = std::make_shared<PeEntry>();
    entry->fn = std::move(cb);
    g_peCbs[id] = std::move(entry);
    ++g_state.regCallbackCalls;
    UpdateCbCounters();
    return id;
}

uint64_t __cdecl Mock_RegProcessEventPost(uecap::abi::ProcessEventFn cb, FCallbackOptionsAbi /*opts*/) {
    std::lock_guard lock(g_cbMu);
    if (g_state.failNextCamSeqRegCb) {
        g_state.failNextCamSeqRegCb = false;
        return 0;
    }
    uint64_t id = g_nextCbId++;
    auto entry = std::make_shared<PeEntry>();
    entry->fn = std::move(cb);
    g_pePostCbs[id] = std::move(entry);
    ++g_state.regCallbackCalls;
    UpdateCbCounters();
    return id;
}

bool __cdecl Mock_UnregisterCallback(uint64_t id) {
    ++g_state.unregisterCallbackCalls;
    if (tl_mockCallbackDepth > 0) {
        // Real UE4SS `UnregisterCallback` calls `WaitForExecutorsToFinish()`, which deadlocks if invoked on a callback stack!
        g_state.selfDeadlockDetected = true;
        return false;
    }
    if (g_state.failUnregisterCallback) {
        return false;
    }
    if (g_state.unregisterDelayMs > 0) {
        Sleep(g_state.unregisterDelayMs);
    }
    if (g_state.holdUnregisterCallbackEvt) {
        if (g_state.unregisterEnteredEvt) SetEvent(g_state.unregisterEnteredEvt);
        WaitForSingleObject(g_state.holdUnregisterCallbackEvt, 10000);
    }

    std::shared_ptr<EngEntry> removedEng;
    std::shared_ptr<VpEntry>  removedVp;
    std::shared_ptr<PeEntry>  removedPe;
    {
        std::lock_guard lock(g_cbMu);
        if (auto it = g_engCbs.find(id);    it != g_engCbs.end())    { removedEng = it->second; g_engCbs.erase(it); }
        if (auto it = g_vpCbs.find(id);     it != g_vpCbs.end())     { removedVp  = it->second; g_vpCbs.erase(it); }
        if (auto it = g_peCbs.find(id);     it != g_peCbs.end())     { removedPe  = it->second; g_peCbs.erase(it); }
        if (auto it = g_pePostCbs.find(id); it != g_pePostCbs.end()) { removedPe  = it->second; g_pePostCbs.erase(it); }
        UpdateCbCounters();
    }
    if (!removedEng && !removedVp && !removedPe) return false;

    // Mirror real UE4SS `WaitForExecutorsToFinish()` blocking wait for cross-thread callers!
    while ((removedEng && removedEng->activeExecutors.load(std::memory_order_acquire) > 0) ||
           (removedVp  && removedVp->activeExecutors.load(std::memory_order_acquire) > 0)  ||
           (removedPe  && removedPe->activeExecutors.load(std::memory_order_acquire) > 0))
    {
        Sleep(1);
    }
    return true;
}

void* __cdecl Mock_StaticFindObjectSlow(void*, void*, const wchar_t* name, bool) {
    SyncDynamicSchemas();
    ++g_state.staticFindSlowCalls;
    if (!name) return nullptr;
    if (std::wcsstr(name, L":")) {
        if (std::wcsstr(name, L"CreateLevelSequencePlayer"))    return &g_fnCreateSeqPlayer;
        if (std::wcsstr(name, L":GetSequence"))                 return g_state.seqPlayerOnlyGetSequence ? &g_fnGetSequence : nullptr;
        if (std::wcsstr(name, L"SetDisableCameraCuts"))         return &g_fnSetCamCutsDis;
        if (std::wcsstr(name, L"PlayLooping")) {
            ++g_state.loopingLookups;
            return g_objItems[kLoopSlot].obj;
        }
        if (std::wcsstr(name, L"PlayTo"))                       return &g_fnSeqPlayTo;
        if (std::wcsstr(name, L":Play")) { ++g_state.playLookups; return &g_fnSeqPlay; }
        if (std::wcsstr(name, L"StopAtCurrentTime"))            return &g_fnSeqStopCur;
        if (std::wcsstr(name, L":Stop"))                        return &g_fnSeqStop;
        if (std::wcsstr(name, L"SetViewTargetWithBlend"))       return &g_fnSetViewTarget;
        if (std::wcsstr(name, L"GetViewTarget"))                return &g_fnGetViewTarget;
        if (std::wcsstr(name, L"BeginDeferredActorSpawnFromClass")) return &g_fnBeginSpawnActor;
        if (std::wcsstr(name, L"FinishSpawningActor"))          return &g_fnFinishSpawnActor;
        if (std::wcsstr(name, L"K2_SetActorLocationAndRotation")) return &g_fnSetActorLocRot;
        if (std::wcsstr(name, L"K2_GetActorLocation"))          return &g_fnGetActorLoc;
        if (std::wcsstr(name, L"K2_GetActorRotation"))          return &g_fnGetActorRot;
        if (std::wcsstr(name, L"K2_DestroyActor"))              return &g_fnDestroyActor;
        if (std::wcsstr(name, L"GetCameraComponent"))           return &g_fnGetCamComp;
        if (std::wcsstr(name, L"SetFieldOfView"))               return &g_fnSetFov;
        if (std::wcsstr(name, L"DoesSocketExist"))              return &g_fnDoesSocketExist;
        if (std::wcsstr(name, L"GetSocketLocation"))            return &g_fnGetSocketLoc;
        if (std::wcsstr(name, L"SetFrameRange")) { ++g_state.rangeLookups; return &g_fnSetFrameRange; }
        if (std::wcsstr(name, L"GetStartTime"))                 return &g_fnGetStartTime;
        if (std::wcsstr(name, L"GetCurrentTime"))               return &g_fnGetCurrentTime;
        if (std::wcsstr(name, L"GetEndTime"))                   return &g_fnGetEndTime;
        if (std::wcsstr(name, L"SetPlaybackPosition"))          return &g_fnSetPlaybackPos;
        if (std::wcsstr(name, L"Conv_StringToName"))            return &g_fnConvStringToName;
    }
    if (std::wcscmp(name, L"/Script/Engine.CameraActor") == 0)     return &g_objCamActorCls;
    if (std::wcsstr(name, L"Default__KismetStringLibrary"))        return &g_objKismetStringCdo;
    if (std::wcsstr(name, L"Default__LevelSequencePlayer"))        return &g_objLevelSeqPlayerCdo;
    if (std::wcsstr(name, L"KismetSystemLibrary"))                 return g_state.kslDestroyed ? nullptr : &g_objKsl;
    if (std::wcsstr(name, L"GameplayStatics"))                     return &g_objGps;
    if (std::wcsstr(name, L"GameUserSettings"))                    return &g_objGusCdo;
    if (std::wcscmp(name, L"/Script/CoreUObject.IntPoint") == 0) {
        ++g_state.intPointStaticFindHits;
        return &g_structIntPoint;
    }
    if (std::wcscmp(name, L"/Script/CoreUObject.Vector") == 0) { ++g_state.vectorLookups; return &g_structVector; }
    if (std::wcscmp(name, L"/Script/CoreUObject.Rotator") == 0)            return &g_structRotator;
    if (std::wcscmp(name, L"/Script/CoreUObject.Quat") == 0)               return &g_structQuat;
    if (std::wcscmp(name, L"/Script/CoreUObject.Transform") == 0)          return &g_structTransform;
    if (std::wcscmp(name, L"/Script/CoreUObject.FrameNumber") == 0)        return &g_structFrameNumber;
    if (std::wcscmp(name, L"/Script/CoreUObject.FrameTime") == 0)          return &g_structFrameTime;
    if (std::wcscmp(name, L"/Script/CoreUObject.QualifiedFrameTime") == 0) return &g_structQualifiedFrameTime;
    if (std::wcscmp(name, L"/Script/MovieScene.MovieSceneSequencePlaybackParams") == 0) return &g_structPlaybackParams;
    if (std::wcscmp(name, L"/Script/Engine.TViewTarget") == 0) return &g_structTViewTarget;
    if (std::wcscmp(name, L"/Script/Engine.ViewTargetTransitionParams") == 0) return &g_structBlendParams;
    return nullptr;
}

void* __cdecl Mock_FindFirstOfW(const wchar_t* cls) {
    InitMockSchemaOnce();
    ++g_state.findFirstOfCalls;
    MaybeTriggerInCallbackSelfUninstall();
    if (cls && std::wcscmp(cls, L"GameEngine") == 0) return &g_objGe;
    return nullptr;
}

void __cdecl Mock_FindAllOfW(const wchar_t* cls, std::vector<void*>& out) {
    SyncDynamicSchemas();
    ++g_state.findAllOfCalls;
    out.clear();
    if (!cls) return;
    if (std::wcscmp(cls, L"GameInstance") == 0 && g_state.giValid) {
        out.push_back(&g_objGi);
    } else if (std::wcscmp(cls, L"PlayerController") == 0 && g_state.pcValid) {
        out.push_back(&g_objPc);
    } else if (std::wcscmp(cls, L"LevelSequenceActor") == 0 && g_state.hasSeqActor && !g_state.seqDestroyed) {
        out.push_back(&g_objSeqActor);
    } else if (std::wcscmp(cls, L"LevelSequencePlayer") == 0) {
        if (g_state.hasSeqActor && !g_state.seqDestroyed) out.push_back(&g_objSeqPlayer);
        if (g_state.createdSeqAlive) out.push_back(&g_objCreatedSeqPlayer);
    } else if (std::wcscmp(cls, L"MovieSceneSlomoTrack") == 0 && g_state.hasSlomoTrack) {
        out.push_back(&g_objSlomo);
    } else if (std::wcscmp(cls, L"SkeletalMeshComponent") == 0 && g_state.hasFollowActor) {
        out.push_back(&g_objFollowSkel);
    } else if (std::wcscmp(cls, L"BP_HeroCharacter_C") == 0 || std::wcscmp(cls, L"Actor") == 0) {
        if (std::wcscmp(cls, L"Actor") == 0) {
            ++g_state.actorLookups;
            if (g_state.manyActors) for (auto& actor : g_extraActors) out.push_back(&actor);
        }
        if (g_state.hasFollowActor) out.push_back(&g_objFollowActor);
        if (std::wcscmp(cls, L"Actor") == 0) {
            for (size_t i = 0; i < kMockSpawnedCamPoolSize; ++i) {
                if (g_spawnedCamAlive[i]) out.push_back(&g_objSpawnedCams[i]);
            }
        }
    }
}

int32_t __cdecl Mock_ObjArrayGetNumElements() {
    InitMockSchemaOnce();
    return static_cast<int32_t>(g_objItems.size());
}

void* __cdecl Mock_ObjArrayIndexToObject(int32_t idx) {
    if (idx < 0 || static_cast<size_t>(idx) >= g_objItems.size()) return nullptr;
    return &g_objItems[idx];
}

void* __fastcall Mock_ObjItemGetUObject(const void* item) {
    return item ? static_cast<const MockUObjectItem*>(item)->obj : nullptr;
}

bool __fastcall Mock_ObjItemIsUnreachable(const void* item) {
    return item ? static_cast<const MockUObjectItem*>(item)->unreachable : true;
}

void* __fastcall Mock_FWeakObjPtrCtor(FWeakObjectPtrAbi* self, const void* obj) {
    InitMockSchemaOnce();
    self->objectIndex        = -1;
    self->objectSerialNumber = 0;
    if (!obj) return self;
    for (size_t i = 0; i < g_objItems.size(); ++i) {
        if (g_objItems[i].obj == obj && !g_objItems[i].unreachable) {
            if (g_objItems[i].serial == 0) {
                g_state.zeroSerialWeakCtorCalled = true;
            }
            self->objectIndex        = static_cast<int32_t>(i);
            self->objectSerialNumber = g_objItems[i].serial;
            break;
        }
    }
    return self;
}

void* __fastcall Mock_FWeakObjPtrGet(const FWeakObjectPtrAbi* self) {
    if (!self || self->objectIndex < 0 || static_cast<size_t>(self->objectIndex) >= g_objItems.size()) {
        return nullptr;
    }
    const auto& it = g_objItems[static_cast<size_t>(self->objectIndex)];
    if (!it.obj || it.unreachable || it.serial == 0 || it.serial != self->objectSerialNumber) {
        return nullptr;
    }
    return it.obj;
}

int32_t __fastcall Mock_UObjectGetInternalIndex(const void* obj) {
    InitMockSchemaOnce();
    if (!obj) return -1;
    for (size_t i = 0; i < g_objItems.size(); ++i) {
        if (g_objItems[i].obj == obj && !g_objItems[i].unreachable) {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

int32_t* __fastcall Mock_ObjItemGetSerialNumber(void* item) {
    return item ? &static_cast<MockUObjectItem*>(item)->serial : nullptr;
}

uint8_t** __fastcall Mock_FFrameLocals(void* frame) {
    return frame ? &static_cast<MockFFrame*>(frame)->locals : nullptr;
}

std::pair<int32_t, int32_t> __cdecl Mock_UObjectGlobalsRegisterHook(
    void* uFn, uecap::abi::ScriptFunctionHookFn pre, uecap::abi::ScriptFunctionHookFn post, void* customData)
{
    if (g_state.gameThreadId == 0 || GetCurrentThreadId() != g_state.gameThreadId) {
        ++g_state.offGameThreadScriptHookCalls;
    }
    if (!uFn) return { 0, 0 };
    std::lock_guard lock(g_cbMu);
    auto ent = std::make_shared<ScriptHookEntry>();
    ent->preId      = g_nextScriptHookId++;
    ent->postId     = g_nextScriptHookId++;
    ent->preFn      = std::move(pre);
    ent->postFn     = std::move(post);
    ent->customData = customData;
    const std::pair<int32_t, int32_t> res{ ent->preId, ent->postId };
    g_scriptHooks[uFn].push_back(std::move(ent));
    ++g_state.regScriptHookCalls;
    UpdateCbCounters();
    return res;
}

void __cdecl Mock_UObjectGlobalsUnregisterHook(void* uFn, std::pair<int32_t, int32_t> ids) {
    if (g_state.gameThreadId == 0 || GetCurrentThreadId() != g_state.gameThreadId) {
        ++g_state.offGameThreadScriptHookCalls;
    }
    ++g_state.unregScriptHookCalls;
    if (!uFn) return;
    std::shared_ptr<ScriptHookEntry> removed;
    {
        std::lock_guard lock(g_cbMu);
        auto it = g_scriptHooks.find(uFn);
        if (it != g_scriptHooks.end()) {
            auto& vec = it->second;
            for (size_t i = 0; i < vec.size(); ++i) {
                if (vec[i]->preId == ids.first && vec[i]->postId == ids.second) {
                    removed = vec[i];
                    vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
                    break;
                }
            }
            if (vec.empty()) {
                g_scriptHooks.erase(it);
            }
        }
        UpdateCbCounters();
    }
    while (removed && removed->activeExecutors.load(std::memory_order_acquire) > 0) {
        Sleep(1);
    }
}

bool __fastcall Mock_UObjectIsUnreachable(void* obj) {
    if (!obj) return true;
    auto* o = static_cast<MockUObject*>(obj);
    if (o == &g_objPc && !g_state.pcValid) return true;
    if (o == &g_objGi && !g_state.giValid) return true;
    if (o == &g_objHud && (!g_state.hasHud || g_state.hudDestroyed)) return true;
    if (o == &g_objCam && !g_state.hasCameraMgr) return true;
    if (o == &g_objSeqActor && (!g_state.hasSeqActor || g_state.seqDestroyed)) return true;
    if (o == &g_objSeqPlayer && (!g_state.hasSeqActor || g_state.seqDestroyed)) return true;
    if (o == &g_objWorld1 && g_state.world1Destroyed) return true;
    if (o == &g_objKsl && g_state.kslDestroyed) return true;
    return false;
}

void* __fastcall Mock_UObjectGetWorld(const void* obj) {
    if (!obj) return nullptr;
    auto* o = static_cast<const MockUObject*>(obj);
    if (o == &g_objPc) return g_state.pcValid ? CurrentActiveWorld() : nullptr;
    if (o == &g_objGi) return (g_state.giValid && g_state.giHasWorld) ? CurrentActiveWorld() : nullptr;
    if (o == &g_objWorld1) return g_state.world1Destroyed ? nullptr : const_cast<void*>(obj);
    if (o == &g_objWorld2) return const_cast<void*>(obj);
    return CurrentActiveWorld();
}

std::wstring* __fastcall Mock_UObjectGetFullName(const void* obj, std::wstring* outUninit, void*) {
    ++g_state.fullNameCalls;
    if (obj == &g_fnSeqPlayLooping || obj == &g_reloadedPlayLooping)
        return new (outUninit) std::wstring(L"Function /Script/MovieScene.MovieSceneSequencePlayer:PlayLooping");
    if (obj == &g_structVector)
        return new (outUninit) std::wstring(L"ScriptStruct /Script/CoreUObject.Vector");
    auto* o = static_cast<const MockUObject*>(obj);
    if (o && o->fullName.starts_with(L"Actor /Game/Test:PersistentLevel.Other_")) ++g_state.extraActorNameCalls;
    return new (outUninit) std::wstring(o ? o->fullName : L"");
}

std::wstring* __fastcall Mock_UObjectGetName(const void* obj, std::wstring* outUninit) {
    auto* o = static_cast<const MockUObject*>(obj);
    return new (outUninit) std::wstring(o ? o->shortName : L"");
}

void* __fastcall Mock_UObjectGetPropByName(void* obj, const wchar_t* name) {
    SyncDynamicSchemas();
    if (!obj || !name) return nullptr;
    auto* o = static_cast<MockUObject*>(obj);
    if (o == &g_objGe) {
        if (std::wcscmp(name, L"bUseFixedFrameRate") == 0) return &g_propUseFixedFrameRate;
        if (std::wcscmp(name, L"FixedFrameRate") == 0)     return &g_propFixedFrameRate;
    } else if (o == &g_objHud) {
        if (std::wcscmp(name, L"bShowHUD") == 0) return &g_propShowHud;
    } else if (o == &g_objCam) {
        if (!g_state.camFadeNativeOnly) {
            if (!g_state.hideEnableFadingKeepFadeAmount && std::wcscmp(name, L"bEnableFading") == 0) {
                return &g_propEnableFading;
            }
            if (std::wcscmp(name, L"bHoldFadeWhenFinished") == 0) return &g_propHoldFade;
            if (std::wcscmp(name, L"FadeAmount") == 0) {
                if (g_state.stopCameraFadeCalls > 0) {
                    if (g_state.hideFadeAmountAfterStop) return nullptr;
                    if (g_state.fadeHideAfterStopLookups > 0) {
                        --g_state.fadeHideAfterStopLookups;
                        return nullptr;
                    }
                }
                return &g_propFadeAmount;
            }
            if (std::wcscmp(name, L"FadeTimeRemaining") == 0)     return &g_propFadeTimeRem;
        }
        if (std::wcscmp(name, L"ViewTarget") == 0)            return &g_propPcmViewTarget;
        if (std::wcscmp(name, L"PendingViewTarget") == 0)     return &g_propPcmPendingVt;
        if (std::wcscmp(name, L"BlendTimeToGo") == 0) {
            return g_state.blendPropsNativeOnly ? nullptr : &g_propPcmBlendTime;
        }
        if (std::wcscmp(name, L"BlendParams") == 0) {
            return g_state.blendPropsNativeOnly ? nullptr : &g_propPcmBlendParams;
        }
    } else if (o == &g_objPc) {
        if (std::wcscmp(name, L"PlayerCameraManager") == 0) return &g_propCamMgr;
        if (std::wcscmp(name, L"MyHUD") == 0)               return &g_propMyHud;
        if (std::wcscmp(name, L"Pawn") == 0)                return &g_propPcPawn;
        if (std::wcscmp(name, L"AcknowledgedPawn") == 0)    return &g_propPcAckPawn;
    } else if (o == &g_objSeqActor) {
        if (std::wcscmp(name, L"SequencePlayer") == 0)      return &g_propSeqPlayer;
        if (!g_state.seqPlayerOnlyGetSequence && std::wcscmp(name, L"LevelSequenceAsset") == 0) return &g_propSeqAsset;
    } else if (o == &g_objGi) {
        if (std::wcscmp(name, L"LocalPlayers") == 0) return &g_propLocalPlayers;
    } else if (o == &g_objLp0) {
        if (std::wcscmp(name, L"PlayerController") == 0) return &g_propLpPc;
    } else if (FindSpawnedCamIdx(o) >= 0) {
        if (std::wcscmp(name, L"CameraComponent") == 0) return &g_propCamComp;
    } else if (o == &g_objCamComp) {
        if (std::wcscmp(name, L"FieldOfView") == 0)           return &g_propCamFov;
        if (std::wcscmp(name, L"AspectRatio") == 0)           return &g_propCamAspect;
        if (std::wcscmp(name, L"bConstrainAspectRatio") == 0) return &g_propCamConstrain;
    } else if (o == &g_objFollowActor) {
        if (std::wcscmp(name, L"Mesh") == 0) return &g_propActorMesh;
    } else if (o == &g_objFollowSkel) {
        if (std::wcscmp(name, L"Owner") == 0) return &g_propCompOwner;
    } else if (o == &g_objGusInst) {
        if (std::wcscmp(name, L"ResolutionSizeX") == 0)                      return &g_propGusResX;
        if (std::wcscmp(name, L"ResolutionSizeY") == 0)                      return &g_propGusResY;
        if (std::wcscmp(name, L"PreferredFullscreenMode") == 0)              return &g_propGusPrefFs;
        if (std::wcscmp(name, L"DesiredScreenWidth") == 0)                   return &g_propGusDesW;
        if (std::wcscmp(name, L"DesiredScreenHeight") == 0)                  return &g_propGusDesH;
        if (std::wcscmp(name, L"LastUserConfirmedDesiredScreenWidth") == 0)  return &g_propGusLastConfDesW;
        if (std::wcscmp(name, L"LastUserConfirmedDesiredScreenHeight") == 0) return &g_propGusLastConfDesH;
    }
    return nullptr;
}

void* __fastcall Mock_UObjectGetValPtrByName(void* obj, const wchar_t* name) {
    auto* prop = static_cast<MockField*>(Mock_UObjectGetPropByName(obj, name));
    if (!prop) return nullptr;
    return reinterpret_cast<uint8_t*>(obj) + prop->offset;
}

void* __fastcall Mock_UObjectGetFuncByName(void* obj, const wchar_t* name) {
    ++g_state.getFuncCalls;
    SyncDynamicSchemas();
    if (!obj || !name) return nullptr;
    auto* o = static_cast<MockUObject*>(obj);
    if (o == &g_objKsl) {
        if (std::wcscmp(name, L"GetConsoleVariableFloatValue") == 0)  return &g_fnGetCvarFloat;
        if (std::wcscmp(name, L"GetConsoleVariableIntValue") == 0 && g_state.canReadFi) return &g_fnGetCvarInt;
        if (std::wcscmp(name, L"GetConsoleVariableStringValue") == 0) return &g_fnGetCvarStr;
        if (std::wcscmp(name, L"ExecuteConsoleCommand") == 0)         return &g_fnExecConsole;
        if (std::wcscmp(name, L"GetFrameCount") == 0 && g_state.hasGetFrameCount) return &g_fnGetFrameCount;
    } else if (o == &g_objGps) {
        if (std::wcscmp(name, L"GetWorldDeltaSeconds") == 0 && g_state.hasGetWorldDeltaSeconds) return &g_fnGetWorldDt;
        if (std::wcscmp(name, L"GetGlobalTimeDilation") == 0) return &g_fnGetDil;
        if (std::wcscmp(name, L"SetGlobalTimeDilation") == 0) return &g_fnSetDil;
        if (std::wcscmp(name, L"GetRealTimeSeconds") == 0 && g_state.hasGetRealTimeSeconds) return &g_fnGetRealTime;
        if (std::wcscmp(name, L"GetPlayerController") == 0)   return &g_fnGetPc0;
        if (std::wcscmp(name, L"BeginDeferredActorSpawnFromClass") == 0) return &g_fnBeginSpawnActor;
        if (std::wcscmp(name, L"FinishSpawningActor") == 0)   return &g_fnFinishSpawnActor;
    } else if (o == &g_objGusCdo) {
        if (std::wcscmp(name, L"GetGameUserSettings") == 0) return &g_fnGetGus;
    } else if (o == &g_objGusInst) {
        if (std::wcscmp(name, L"GetScreenResolution") == 0)             return &g_fnGetScreenRes;
        if (std::wcscmp(name, L"SetScreenResolution") == 0)             return &g_fnSetScreenRes;
        if (std::wcscmp(name, L"GetFullscreenMode") == 0)               return &g_fnGetFsMode;
        if (std::wcscmp(name, L"SetFullscreenMode") == 0)               return &g_fnSetFsMode;
        if (std::wcscmp(name, L"ApplyResolutionSettings") == 0)         return &g_fnApplyRes;
        if (std::wcscmp(name, L"IsVSyncEnabled") == 0)                  return &g_fnIsVsync;
        if (std::wcscmp(name, L"SetVSyncEnabled") == 0)                 return &g_fnSetVsync;
        if (std::wcscmp(name, L"GetFrameRateLimit") == 0)               return &g_fnGetFpsLim;
        if (std::wcscmp(name, L"SetFrameRateLimit") == 0)               return &g_fnSetFpsLim;
        if (std::wcscmp(name, L"IsHDRDisplayOutputEnabled") == 0)       return &g_fnIsHdrOut;
        if (std::wcscmp(name, L"ApplyNonResolutionSettings") == 0)      return &g_fnApplyNonRes;
        if (std::wcscmp(name, L"GetResolutionScaleInformationEx") == 0) return &g_fnGetResScaleInfo;
        if (std::wcscmp(name, L"SetResolutionScaleValueEx") == 0)       return &g_fnSetResScaleVal;
        for (int i = 0; i < 10; ++i) {
            if (std::wcscmp(name, kMockSgGetters[i]) == 0) return &g_fnSgGet[i];
            if (std::wcscmp(name, kMockSgSetters[i]) == 0) return &g_fnSgSet[i];
        }
    } else if (o == &g_objPc) {
        if (std::wcscmp(name, L"GetHUD") == 0)                 return &g_fnGetHud;
        if (std::wcscmp(name, L"SetViewTargetWithBlend") == 0) return &g_fnSetViewTarget;
        if (std::wcscmp(name, L"GetViewTarget") == 0)          return &g_fnGetViewTarget;
    } else if (o == &g_objCam) {
        if (!g_state.hideStopCameraFadeFn && std::wcscmp(name, L"StopCameraFade") == 0) return &g_fnStopCameraFade;
    } else if (o == &g_objSeqPlayer || o == &g_objCreatedSeqPlayer || o == &g_objLevelSeqPlayerCdo) {
        if (std::wcscmp(name, L"IsCameraCutsDisabled") == 0)      return &g_fnIsCamCutsDis;
        if (std::wcscmp(name, L"GetDisableCameraCuts") == 0)      return &g_fnIsCamCutsDis;
        if (std::wcscmp(name, L"SetDisableCameraCuts") == 0)      return &g_fnSetCamCutsDis;
        if (std::wcscmp(name, L"Play") == 0)                      return &g_fnSeqPlay;
        if (std::wcscmp(name, L"PlayLooping") == 0)               return &g_fnSeqPlayLooping;
        if (std::wcscmp(name, L"PlayTo") == 0)                    return &g_fnSeqPlayTo;
        if (std::wcscmp(name, L"Stop") == 0)                      return &g_fnSeqStop;
        if (std::wcscmp(name, L"StopAtCurrentTime") == 0)         return &g_fnSeqStopCur;
        if (std::wcscmp(name, L"SetFrameRange") == 0)             return &g_fnSetFrameRange;
        if (std::wcscmp(name, L"GetStartTime") == 0)              return &g_fnGetStartTime;
        if (std::wcscmp(name, L"GetCurrentTime") == 0)            return &g_fnGetCurrentTime;
        if (std::wcscmp(name, L"GetEndTime") == 0)                return &g_fnGetEndTime;
        if (std::wcscmp(name, L"SetPlaybackPosition") == 0)       return &g_fnSetPlaybackPos;
        if (std::wcscmp(name, L"CreateLevelSequencePlayer") == 0) return &g_fnCreateSeqPlayer;
        if (g_state.seqPlayerOnlyGetSequence && std::wcscmp(name, L"GetSequence") == 0) return &g_fnGetSequence;
        if (g_state.seqExposeIsPlaying && std::wcscmp(name, L"IsPlaying") == 0) return &g_fnGetIsPlaying;
    } else if (FindSpawnedCamIdx(o) >= 0 || o == &g_objFollowActor || o == &g_objExternalCutCam) {
        if (std::wcscmp(name, L"K2_SetActorLocationAndRotation") == 0) return &g_fnSetActorLocRot;
        if (std::wcscmp(name, L"K2_GetActorLocation") == 0)            return &g_fnGetActorLoc;
        if (std::wcscmp(name, L"K2_GetActorRotation") == 0)            return &g_fnGetActorRot;
        if (std::wcscmp(name, L"K2_DestroyActor") == 0)                return &g_fnDestroyActor;
        if (std::wcscmp(name, L"GetCameraComponent") == 0)             return &g_fnGetCamComp;
    } else if (o == &g_objCamComp) {
        if (std::wcscmp(name, L"SetFieldOfView") == 0) return &g_fnSetFov;
    } else if (o == &g_objFollowSkel) {
        if (std::wcscmp(name, L"DoesSocketExist") == 0)   return &g_fnDoesSocketExist;
        if (std::wcscmp(name, L"GetSocketLocation") == 0) return &g_fnGetSocketLoc;
    } else if (o == &g_objKismetStringCdo) {
        if (std::wcscmp(name, L"Conv_StringToName") == 0) return &g_fnConvStringToName;
    }
    return nullptr;
}

void** __fastcall Mock_UObjectGetClassPrivate(void* obj) {
    static void* s_null = nullptr;
    if (!obj) return &s_null;
    return &static_cast<MockUObject*>(obj)->classObj;
}
void** __fastcall Mock_UObjectGetOuterPrivate(void* obj) {
    static void* s_null = nullptr;
    if (!obj) return &s_null;
    return &static_cast<MockUObject*>(obj)->outerObj;
}
void** __fastcall Mock_UStructGetSuperStruct(void* st) {
    static void* s_null = nullptr;
    if (!st) return &s_null;
    return &static_cast<MockUObject*>(st)->superObj;
}

void* __fastcall Mock_UStructGetFirstProperty(void* st) {
    SyncDynamicSchemas();
    if (st == &g_structIntPoint)           return g_structIntPoint.firstProp;
    if (st == &g_structVector)             return g_structVector.firstProp;
    if (st == &g_structRotator)            return g_structRotator.firstProp;
    if (st == &g_structQuat)               return g_structQuat.firstProp;
    if (st == &g_structTransform)          return g_structTransform.firstProp;
    if (st == &g_structFrameNumber)        return g_structFrameNumber.firstProp;
    if (st == &g_structFrameTime)          return g_structFrameTime.firstProp;
    if (st == &g_structQualifiedFrameTime) return g_structQualifiedFrameTime.firstProp;
    if (st == &g_structPlaybackParams)     return g_structPlaybackParams.firstProp;
    if (st == &g_structTViewTarget)        return g_structTViewTarget.firstProp;
    if (st == &g_structBlendParams)        return g_structBlendParams.firstProp;
    auto* fn = static_cast<MockFunction*>(st);
    return fn ? fn->firstProp : nullptr;
}

uint16_t* __fastcall Mock_UFunctionGetParmsSize(void* uFn) {
    return uFn ? &static_cast<MockFunction*>(uFn)->parmsSize : nullptr;
}

void** __fastcall Mock_FFieldGetNext(void* field) {
    return field ? reinterpret_cast<void**>(&static_cast<MockField*>(field)->next) : nullptr;
}

std::wstring* __fastcall Mock_FFieldGetName(const void* field, std::wstring* outUninit) {
    auto* f = static_cast<const MockField*>(field);
    return new (outUninit) std::wstring(f ? f->name : L"");
}

FFieldClassVariantAbi* __fastcall Mock_FFieldGetClass(void* field, FFieldClassVariantAbi* outUninit) {
    outUninit->container  = field;
    outUninit->bIsUObject = false;
    return outUninit;
}

std::wstring* __fastcall Mock_FcvGetName(const FFieldClassVariantAbi* fcv, std::wstring* outUninit) {
    auto* f = fcv ? static_cast<const MockField*>(fcv->container) : nullptr;
    return new (outUninit) std::wstring(f ? f->clsName : L"");
}

int32_t* __fastcall Mock_FPropGetOffsetInternal(void* prop) {
    return prop ? &static_cast<MockField*>(prop)->offset : nullptr;
}
int32_t* __fastcall Mock_FPropGetArrayDim(void* prop) {
    return prop ? &static_cast<MockField*>(prop)->arrayDim : nullptr;
}
uint64_t* __fastcall Mock_FPropGetPropertyFlags(void* prop) {
    return prop ? &static_cast<MockField*>(prop)->flags : nullptr;
}
int32_t __fastcall Mock_FPropGetSize(const void* prop) {
    // Mirrors real UE4SS `FProperty::GetSize()` returning `ElementSize * ArrayDim`!
    return prop ? (static_cast<const MockField*>(prop)->size * static_cast<const MockField*>(prop)->arrayDim) : 0;
}

static inline void* MockReadObjSlotRaw(const void* propValAddr) {
    void* p = nullptr;
    std::memcpy(&p, propValAddr, sizeof(void*));
    return DecodeObjSlot(p);
}

static inline void MockWriteObjSlotRaw(void* propValAddr, void* objVal) {
    void* enc = EncodeObjSlot(objVal);
    std::memcpy(propValAddr, &enc, sizeof(void*));
}

bool __fastcall Mock_FBoolGetInContainer(void* boolProp, const void* containerBase, int32_t /*arrIdx*/) {
    if (g_state.throwOnBoolPropContainer) {
        ++g_state.boolPropContainerThrows;
        ThrowSimulatedRuntimeError("Simulated UE4SS FBoolProperty::GetPropertyValueInContainer error");
    }
    InitMockSchemaOnce();
    auto* f = static_cast<MockField*>(boolProp);
    const uint8_t* bytePtr = reinterpret_cast<const uint8_t*>(containerBase) + f->offset;
    return ((*bytePtr) & f->boolBitMask) != 0;
}

void __fastcall Mock_FBoolSetInContainer(void* boolProp, void* containerBase, bool value, int32_t /*arrIdx*/) {
    if (g_state.throwOnBoolPropContainer) {
        ++g_state.boolPropContainerThrows;
        ThrowSimulatedRuntimeError("Simulated UE4SS FBoolProperty::SetPropertyValueInContainer error");
    }
    auto* f = static_cast<MockField*>(boolProp);
    uint8_t* bytePtr = reinterpret_cast<uint8_t*>(containerBase) + f->offset;
    if (value) *bytePtr |= f->boolBitMask;
    else       *bytePtr &= static_cast<uint8_t>(~f->boolBitMask);
    SyncStateFromObjects();
}

void* __fastcall Mock_FObjGetPropVal(const void* /*objProp*/, const void* propValAddr) {
    if (g_state.throwOnGetObjPropVal) {
        ++g_state.getObjPropValThrows;
        ThrowSimulatedRuntimeError("Virtual FObjectPropertyBase::GetObjectPropertyValue is unavailable, possibly unsupported in engine version");
    }
    return MockReadObjSlotRaw(propValAddr);
}

void __fastcall Mock_FObjSetPropVal(const void* /*objProp*/, void* propValAddr, void* objVal) {
    if (g_state.throwOnSetObjPropVal) {
        ++g_state.setObjPropValThrows;
        ThrowSimulatedRuntimeError("Virtual FObjectPropertyBase::SetObjectPropertyValue is unavailable, possibly unsupported in engine version");
    }
    MockWriteObjSlotRaw(propValAddr, objVal);
}

void** __fastcall Mock_FArrayGetInner(void* arrProp) {
    return arrProp ? reinterpret_cast<void**>(&static_cast<MockField*>(arrProp)->innerProp) : nullptr;
}

void* __fastcall Mock_FStringCtorW(FStringAbi* self, const wchar_t* str) {
    ++g_state.fstringCtorCalls;
    if (g_state.throwOnFStringCtor) {
        ++g_state.fstringCtorThrows;
        ThrowSimulatedRuntimeError("Simulated UE4SS FString::FString(const wchar_t*) error");
    }
    if (str && str[0] != L'\0') {
        size_t len = std::wcslen(str);
        self->data     = new wchar_t[len + 1];
        std::memcpy(self->data, str, (len + 1) * sizeof(wchar_t));
        self->arrayNum = static_cast<int32_t>(len + 1);
        self->arrayMax = static_cast<int32_t>(len + 1);
    } else {
        self->data     = nullptr;
        self->arrayNum = 0;
        self->arrayMax = 0;
    }
    return self;
}

void* __fastcall Mock_FStringCtorEmpty(FStringAbi* self) {
    ++g_state.fstringCtorCalls;
    if (g_state.throwOnFStringCtor) {
        ++g_state.fstringCtorThrows;
        ThrowSimulatedRuntimeError("Simulated UE4SS FString::FString() error");
    }
    self->data     = nullptr;
    self->arrayNum = 0;
    self->arrayMax = 0;
    return self;
}

void* __fastcall Mock_FName_CtorW(void* self, const wchar_t* name, int32_t /*findType*/, void* /*unused*/) {
    std::lock_guard lock(g_fnameMu);
    int32_t found = 0;
    if (name && *name) {
        for (size_t i = 0; i < g_fnameTable.size(); ++i) {
            if (g_fnameTable[i] == name) { found = static_cast<int32_t>(i); break; }
        }
        if (found == 0 && std::wcscmp(name, L"None") != 0) {
            found = static_cast<int32_t>(g_fnameTable.size());
            g_fnameTable.push_back(name);
        }
    }
    int32_t num = 0;
    std::memcpy(static_cast<uint8_t*>(self) + 0, &found, 4);
    std::memcpy(static_cast<uint8_t*>(self) + 4, &num, 4);
    return self;
}

std::wstring* __fastcall Mock_FName_ToString(const void* self, std::wstring* outUninit) {
    int32_t idx = 0;
    if (self) std::memcpy(&idx, self, 4);
    std::lock_guard lock(g_fnameMu);
    std::wstring res = (idx >= 0 && static_cast<size_t>(idx) < g_fnameTable.size()) ? g_fnameTable[static_cast<size_t>(idx)] : L"None";
    return new (outUninit) std::wstring(std::move(res));
}

void* __fastcall Mock_FStringDtor(FStringAbi* self) {
    ++g_state.fstringDtorCalls;
    if (self && self->data) {
        delete[] self->data;
        self->data     = nullptr;
        self->arrayNum = 0;
        self->arrayMax = 0;
    }
    return self;
}

void __fastcall Mock_UObjectProcessEvent(void* obj, void* uFn, void* parms) {
    ++g_state.processEventCalls;
    SyncStateFromObjects();
    auto* fn  = static_cast<MockFunction*>(uFn);
    auto* buf = static_cast<uint8_t*>(parms);
    if (!obj || !fn || !buf) return;

    if (g_state.throwInProcessEventOnce && (fn == &g_fnGetCvarFloat || fn == &g_fnExecConsole)) {
        g_state.throwInProcessEventOnce = false;
        ThrowSimulatedPeException();
    }

    if (fn == &g_fnGetCvarFloat || fn == &g_fnGetCvarInt) {
        auto* fs = reinterpret_cast<const FStringAbi*>(buf + 0);
        std::wstring key = (fs && fs->data) ? std::wstring(fs->data) : L"";
        if (key == L"r.HDR.EnableHDROutput") ++g_state.hdrReads;
        double val = 0.0;
        bool hasVal = false;
        {
            std::lock_guard lock(g_cvarMu);
            auto it = g_cvars.find(key);
            if (it != g_cvars.end()) {
                val = it->second;
                hasVal = true;
            }
        }
        if (WEqualsIgnoreCase(key, L"r.FidelityFX.FI.Enabled") && !g_state.canReadFi) {
            float nanVal = std::numeric_limits<float>::quiet_NaN();
            if (fn == &g_fnGetCvarFloat) std::memcpy(buf + 16, &nanVal, 4);
            else { int32_t z = 0; std::memcpy(buf + 16, &z, 4); }
            return;
        }
        if (!hasVal && g_state.ue4MissingLumenMode) val = 0.0;
        if (fn == &g_fnGetCvarFloat) {
            float fv = hasVal ? static_cast<float>(val) : (g_state.ue4MissingLumenMode ? 0.0f : std::numeric_limits<float>::quiet_NaN());
            std::memcpy(buf + 16, &fv, 4);
        } else {
            int32_t iv = hasVal ? static_cast<int32_t>(std::llround(val)) : 0;
            std::memcpy(buf + 16, &iv, 4);
        }
    } else if (fn == &g_fnGetCvarStr) {
        auto* inFs  = reinterpret_cast<const FStringAbi*>(buf + 0);
        auto* outFs = reinterpret_cast<FStringAbi*>(buf + 16);
        std::wstring key = (inFs && inFs->data) ? std::wstring(inFs->data) : L"";
        std::wstring val;
        if (WEqualsIgnoreCase(key, L"r.SetRes")) {
            std::lock_guard lock(g_cvarMu);
            val = g_liveSetResCvar;
        }
        if (outFs && outFs->data) {
            delete[] outFs->data;
            outFs->data     = nullptr;
            outFs->arrayNum = 0;
            outFs->arrayMax = 0;
        }
        if (outFs && !val.empty()) {
            outFs->data     = new wchar_t[val.size() + 1];
            std::memcpy(outFs->data, val.c_str(), (val.size() + 1) * sizeof(wchar_t));
            outFs->arrayNum = static_cast<int32_t>(val.size() + 1);
            outFs->arrayMax = static_cast<int32_t>(val.size() + 1);
        }
    } else if (fn == &g_fnExecConsole) {
        void* worldCtx = MockReadObjSlotRaw(buf + 0);
        void* specPc   = MockReadObjSlotRaw(buf + 24);
        auto* fs = reinterpret_cast<const FStringAbi*>(buf + 8);
        std::wstring cmd = (fs && fs->data) ? std::wstring(fs->data) : L"";
        if (!worldCtx || Mock_UObjectIsUnreachable(worldCtx) || !Mock_UObjectGetWorld(worldCtx)) return;
        if (specPc && Mock_UObjectIsUnreachable(specPc)) return;
        ++g_state.execConsoleArgChecksOk;
        size_t sp = cmd.find(L' ');
        if (sp == std::wstring::npos) return;
        std::wstring key = cmd.substr(0, sp);
        // A retail allowlist can drop commands after ProcessEvent dispatch.
        // Keep the original CVars readable and the reflected setters available.
        if (WEqualsIgnoreCase(key, L"r.SetRes") || WEqualsIgnoreCase(key, L"r.Lumen.Reflections.DownsampleFactor")) {
            std::lock_guard lock(g_cvarMu);
            if (g_cvars.count(L"mock.RetailAllowlist")) {
                ++g_cvars[WEqualsIgnoreCase(key, L"r.SetRes") ? L"mock.DroppedRes" : L"mock.DroppedLumen"];
                return;
            }
        }
        if (WEqualsIgnoreCase(key, L"r.SetRes")) {
            std::string narrow;
            for (wchar_t ch : cmd) narrow.push_back(static_cast<char>(ch & 0x7F));
            std::snprintf(g_state.lastResCmdExecuted, sizeof(g_state.lastResCmdExecuted), "%s", narrow.c_str());
            std::wstring spec = cmd.substr(sp + 1);
            {
                std::lock_guard lock(g_cvarMu);
                g_liveSetResCvar = spec;
            }
            int32_t rw = 0, rh = 0, rm = -1;
            if (ParseMockSetResSpec(spec, rw, rh, rm)) {
                ApplyMockViewportResize(rw, rh, rm);
            }
            return;
        }
        if (WEqualsIgnoreCase(key, L"Scalability")) {
            int32_t lvl = static_cast<int32_t>(std::wcstol(cmd.substr(sp + 1).c_str(), nullptr, 10));
            std::lock_guard lock(g_cvarMu);
            ApplyMockScalabilityCommandLocked(lvl);
            return;
        }
        double num = std::wcstod(cmd.substr(sp + 1).c_str(), nullptr);
        if (g_state.ue4MissingLumenMode &&
            (key.rfind(L"r.Lumen", 0) == 0 || key == L"r.CustomLockedCvar"))
        {
            return;
        }
        if (g_state.lockFidelityFi && key == L"r.FidelityFX.FI.Enabled") return;
        if (!g_state.canWriteFi && key == L"r.FidelityFX.FI.Enabled" && std::fabs(num - 1.0) < 0.01) return;
        if (g_state.clampVendorUpscalers) {
            if (key == L"r.NGX.DLSS.Quality")                 num = std::clamp(num, 0.0, 3.0);
            else if (key == L"r.FidelityFX.FSR3.QualityMode") num = std::clamp(num, 1.0, 4.0);
            else if (key == L"r.XeSS.Quality")                num = std::clamp(num, 100.0, 103.0);
            else if (key == L"r.CustomOptPlugin")             num = std::min(5.0, num);
        }
        if (g_state.selfUninstallModOnConsoleCmd) {
            void* modPtr = g_state.selfUninstallModOnConsoleCmd;
            g_state.selfUninstallModOnConsoleCmd = nullptr;
            Mock_UninstallMod(modPtr);
        }
        std::lock_guard lock(g_cvarMu);
        g_cvars[key]        = num;
        g_cvarPriority[key] = 7; // ECVF_SetByConsole
    } else if (fn == &g_fnGetFrameCount) {
        ++g_state.getFrameCountCalls;
        if (g_state.getFrameCountEnteredEvt) {
            SetEvent(g_state.getFrameCountEnteredEvt);
            if (g_state.holdGetFrameCountEvt) {
                WaitForSingleObject(g_state.holdGetFrameCountEvt, 3000);
            }
        }
        std::memcpy(buf + 0, &g_state.frameCount, sizeof(int64_t));
    } else if (fn == &g_fnGetWorldDt) {
        ++g_state.dtCallCount;
        float dt = static_cast<float>(g_state.currentWorldDt);
        std::memcpy(buf + 8, &dt, 4);
    } else if (fn == &g_fnGetDil) {
        void* ctx = MockReadObjSlotRaw(buf + 0);
        void* w   = Mock_UObjectGetWorld(ctx);
        float d   = static_cast<float>((w == &g_objWorld2) ? g_state.world2TimeDilation : g_state.globalTimeDilation);
        std::memcpy(buf + 8, &d, 4);
    } else if (fn == &g_fnSetDil) {
        void* ctx = MockReadObjSlotRaw(buf + 0);
        void* w   = Mock_UObjectGetWorld(ctx);
        float d   = 1.0f;
        std::memcpy(&d, buf + 8, 4);
        if (w == &g_objWorld2) g_state.world2TimeDilation = static_cast<double>(d);
        else                   g_state.globalTimeDilation = static_cast<double>(d);
    } else if (fn == &g_fnGetRealTime) {
        void* ctx = MockReadObjSlotRaw(buf + 0);
        void* w   = Mock_UObjectGetWorld(ctx);
        float rt  = static_cast<float>((w == &g_objWorld2) ? g_state.world2RealTimeSeconds : g_state.realTimeSeconds);
        std::memcpy(buf + 8, &rt, 4);
    } else if (fn == &g_fnGetPc0) {
        void* ret = g_state.pcValid ? static_cast<void*>(&g_objPc) : nullptr;
        MockWriteObjSlotRaw(buf + 16, ret);
    } else if (fn == &g_fnGetGus) {
        MockWriteObjSlotRaw(buf + 0, &g_objGusInst);
    } else if (fn == &g_fnGetScreenRes) {
        std::memcpy(buf + g_propIntPointX.offset, &g_state.screenResX, 4);
        std::memcpy(buf + g_propIntPointY.offset, &g_state.screenResY, 4);
    } else if (fn == &g_fnSetScreenRes) {
        int32_t rx = 0, ry = 0;
        std::memcpy(&rx, buf + g_propIntPointX.offset, 4);
        std::memcpy(&ry, buf + g_propIntPointY.offset, 4);
        g_state.screenResX    = rx;
        g_state.screenResY    = ry;
        g_objGusInst.resSizeX = static_cast<uint32_t>(rx);
        g_objGusInst.resSizeY = static_cast<uint32_t>(ry);
    } else if (fn == &g_fnGetFsMode) {
        buf[0] = static_cast<uint8_t>(g_state.fullscreenMode);
    } else if (fn == &g_fnSetFsMode) {
        g_state.fullscreenMode = static_cast<int32_t>(buf[0]);
    } else if (fn == &g_fnApplyRes) {
        std::lock_guard lock(g_cvarMu);
        if (g_cvars.count(L"mock.RetailAllowlist")) {
            ++g_cvars[L"mock.AppliedResolution"];
            if (buf[0]) ++g_cvars[L"mock.CheckedOverrides"];
            // Emulate the cache changes made by resolution quality updates.
            g_state.gusResolutionQuality = 100.0f;
            g_objGusInst.desiredScreenWidth = g_state.screenResX;
            g_objGusInst.desiredScreenHeight = g_state.screenResY;
        }
        ApplyMockResolutionSettingsLocked();
    } else if (fn == &g_fnIsVsync) {
        buf[0] = g_state.gusVSyncEnabled ? 1u : 0u;
    } else if (fn == &g_fnSetVsync) {
        g_state.gusVSyncEnabled = (buf[0] != 0);
    } else if (fn == &g_fnGetFpsLim) {
        std::memcpy(buf + 0, &g_state.gusFrameRateLimit, sizeof(float));
    } else if (fn == &g_fnSetFpsLim) {
        float lim = 0.0f;
        std::memcpy(&lim, buf + 0, sizeof(float));
        g_state.gusFrameRateLimit = lim;
    } else if (fn == &g_fnIsHdrOut) {
        buf[0] = g_state.gusHdrDisplayEnabled ? 1u : 0u;
    } else if (fn == &g_fnGetResScaleInfo) {
        const float cur  = g_state.gusResolutionQuality;
        const float minV = 0.0f;
        const float maxV = 100.0f;
        const float norm = (cur - minV) / (maxV - minV);
        std::memcpy(buf + 0,  &norm, sizeof(float));
        std::memcpy(buf + 4,  &cur,  sizeof(float));
        std::memcpy(buf + 8,  &minV, sizeof(float));
        std::memcpy(buf + 12, &maxV, sizeof(float));
    } else if (fn == &g_fnSetResScaleVal) {
        float sv = 100.0f;
        std::memcpy(&sv, buf + 0, sizeof(float));
        g_state.gusResolutionQuality      = std::clamp(sv, 0.0f, 100.0f);
        g_objGusInst.desiredScreenWidth   = static_cast<int32_t>(g_state.screenResX * g_state.gusResolutionQuality / 100.0f);
        g_objGusInst.desiredScreenHeight  = static_cast<int32_t>(g_state.screenResY * g_state.gusResolutionQuality / 100.0f);
    } else if (fn == &g_fnApplyNonRes) {
        ++g_state.gusApplyNonResCalls;
        std::lock_guard lock(g_cvarMu);
        if (auto it = g_cvars.find(L"r.VSync"); it != g_cvars.end()) {
            const int prio = g_cvarPriority[L"r.VSync"];
            if (prio <= 3) {
                it->second                 = g_state.gusVSyncEnabled ? 1.0 : 0.0;
                g_cvarPriority[L"r.VSync"] = 3; // ECVF_SetByGameSetting
            } else {
                ++g_state.cvarPriorityBlockedWrites;
            }
        }
        if (auto it = g_cvars.find(L"t.MaxFPS"); it != g_cvars.end()) {
            it->second = static_cast<double>(g_state.gusFrameRateLimit);
            if (g_cvarPriority[L"t.MaxFPS"] < 3) g_cvarPriority[L"t.MaxFPS"] = 3;
        }
        bool scalabilityDiffers = false;
        if (auto it = g_cvars.find(L"sg.ResolutionQuality"); it != g_cvars.end()) {
            if (std::fabs(it->second - static_cast<double>(g_state.gusResolutionQuality)) > 0.001) {
                scalabilityDiffers = true;
            }
        }
        for (int i = 0; i < 10 && !scalabilityDiffers; ++i) {
            if (auto it = g_cvars.find(kMockSgCvars[i]); it != g_cvars.end()) {
                if (std::llround(it->second) != static_cast<long long>(g_state.gusScalabilityLevels[i])) {
                    scalabilityDiffers = true;
                }
            }
        }
        if (scalabilityDiffers) {
            if (auto it = g_cvars.find(L"sg.ResolutionQuality"); it != g_cvars.end()) {
                if (g_cvarPriority[L"sg.ResolutionQuality"] <= 2) {
                    it->second                              = static_cast<double>(g_state.gusResolutionQuality);
                    g_cvarPriority[L"sg.ResolutionQuality"] = 2;
                } else {
                    ++g_state.cvarPriorityBlockedWrites;
                }
            }
            for (int i = 0; i < 10; ++i) {
                if (auto it = g_cvars.find(kMockSgCvars[i]); it != g_cvars.end()) {
                    if (g_cvarPriority[kMockSgCvars[i]] <= 2) {
                        it->second                      = static_cast<double>(g_state.gusScalabilityLevels[i]);
                        g_cvarPriority[kMockSgCvars[i]] = 2;
                    } else {
                        ++g_state.cvarPriorityBlockedWrites;
                    }
                }
            }
        }
        if (g_state.gusHdrDisplayEnabled) {
            g_state.preferredFullscreenMode      = 0;
            g_objGusInst.preferredFullscreenMode = 0;
            if (g_cvarPriority[L"r.FullScreenMode"] <= 3) {
                g_cvars[L"r.FullScreenMode"]        = 0.0;
                g_cvarPriority[L"r.FullScreenMode"] = 3;
            } else {
                ++g_state.cvarPriorityBlockedWrites;
            }
            g_state.fullscreenMode               = 0;
            ApplyMockResolutionSettingsLocked();
        }
    } else if (fn == &g_fnGetHud) {
        void* ret = (g_state.hasHud && !g_state.hudDestroyed) ? static_cast<void*>(&g_objHud) : nullptr;
        MockWriteObjSlotRaw(buf + 0, ret);
    } else if (fn == &g_fnIsCamCutsDis) {
        buf[0] = g_state.cameraCutsDisabled ? 1u : 0u;
    } else if (fn == &g_fnSetCamCutsDis) {
        ++g_state.setDisableCameraCutsCalls;
        g_state.cameraCutsDisabled = (buf[0] != 0);
    } else if (fn == &g_fnStopCameraFade) {
        ++g_state.stopCameraFadeCalls;
        g_state.bEnableFading     = false;
        g_state.fadeTimeRemaining = 0.0;
        g_objCam.bitfieldFlags &= ~0x10u;
        g_objCam.scalar1 = 0.0;
        if (g_state.leaveFadeNonZeroAfterStopOnce) {
            g_state.leaveFadeNonZeroAfterStopOnce = false;
            g_state.fadeAmount                    = 0.75;
            g_objCam.scalar0                      = 0.75;
            g_state.fadeHideAfterStopLookups      = 1;
        } else {
            g_state.fadeAmount = 0.0;
            g_objCam.scalar0   = 0.0;
        }
    } else if (fn == &g_fnBeginSpawnActor) {
        ++g_state.beginSpawnActorCalls;
        void* ctx = MockReadObjSlotRaw(buf + g_pBeginSp_Ctx.offset);
        void* cls = MockReadObjSlotRaw(buf + g_pBeginSp_Cls.offset);
        if (!ctx || !cls || Mock_UObjectIsUnreachable(ctx) || Mock_UObjectIsUnreachable(cls)) {
            MockWriteObjSlotRaw(buf + g_pBeginSp_Ret.offset, nullptr);
            return;
        }
        ++g_state.spawnedCameraCount;
        int chosen = 0;
        for (size_t i = 0; i < kMockSpawnedCamPoolSize; ++i) {
            if (!g_spawnedCamAlive[i]) {
                chosen = static_cast<int>(i);
                break;
            }
        }
        g_spawnedCamAlive[chosen] = true;
        g_lastSpawnedCam          = &g_objSpawnedCams[chosen];
        g_state.spawnedCameraAlive = AnySpawnedCamAlive();
        const size_t itemIdx      = ItemIdxForSpawnedCam(chosen);
        g_objItems[itemIdx].unreachable = false;
        g_objItems[itemIdx].obj         = &g_objSpawnedCams[chosen];
        const int32_t transOff = g_state.ue5DoubleLayout ? 32 : 16;
        ReadMockVec(buf + g_pBeginSp_Tf.offset + transOff, g_objSpawnedCams[chosen].vecX, g_objSpawnedCams[chosen].vecY, g_objSpawnedCams[chosen].vecZ);
        MockWriteObjSlotRaw(buf + g_pBeginSp_Ret.offset, &g_objSpawnedCams[chosen]);
        SyncStateFromObjects();
    } else if (fn == &g_fnFinishSpawnActor) {
        ++g_state.finishSpawningActorCalls;
        void* act = MockReadObjSlotRaw(buf + g_pFinSp_Actor.offset);
        if (!act || Mock_UObjectIsUnreachable(act)) {
            MockWriteObjSlotRaw(buf + g_pFinSp_Ret.offset, nullptr);
            return;
        }
        MockWriteObjSlotRaw(buf + g_pFinSp_Ret.offset, act);
    } else if (fn == &g_fnSetActorLocRot) {
        auto* target = static_cast<MockUObject*>(obj);
        ReadMockVec(buf + g_pSetLocRot_Loc.offset, target->vecX, target->vecY, target->vecZ);
        ReadMockRot(buf + g_pSetLocRot_Rot.offset, target->rotPitch, target->rotYaw, target->rotRoll);
        SyncStateFromObjects();
    } else if (fn == &g_fnGetActorLoc) {
        const auto* target = static_cast<const MockUObject*>(obj);
        WriteMockVec(buf + g_pGetLoc_Ret.offset, target->vecX, target->vecY, target->vecZ);
    } else if (fn == &g_fnGetActorRot) {
        const auto* target = static_cast<const MockUObject*>(obj);
        WriteMockRot(buf + g_pGetRot_Ret.offset, target->rotPitch, target->rotYaw, target->rotRoll);
    } else if (fn == &g_fnDestroyActor) {
        const int camIdx = FindSpawnedCamIdx(obj);
        if (camIdx >= 0) {
            ++g_state.destroyedCameraCount;
            g_spawnedCamAlive[camIdx]  = false;
            g_state.spawnedCameraAlive = AnySpawnedCamAlive();
            const size_t itemIdx       = ItemIdxForSpawnedCam(camIdx);
            g_objItems[itemIdx].unreachable = true;
            g_objItems[itemIdx].obj         = nullptr;
            ++g_objItems[itemIdx].serial;
        }
    } else if (fn == &g_fnGetCamComp) {
        MockWriteObjSlotRaw(buf + g_pGetCamComp_Ret.offset, &g_objCamComp);
    } else if (fn == &g_fnSetFov) {
        float fov = 90.0f;
        std::memcpy(&fov, buf + g_pSetFov_Val.offset, 4);
        g_objCamComp.scalar0 = fov;
        SyncStateFromObjects();
    } else if (fn == &g_fnConvStringToName) {
        auto* fs = reinterpret_cast<const FStringAbi*>(buf + g_pConvStrName_In.offset);
        Mock_FName_CtorW(buf + g_pConvStrName_Ret.offset, (fs && fs->data) ? fs->data : L"", 1, nullptr);
    } else if (fn == &g_fnDoesSocketExist) {
        int32_t idx = 0;
        std::memcpy(&idx, buf + g_pDoesSock_Name.offset, 4);
        bool exists = false;
        {
            std::lock_guard lock(g_fnameMu);
            if (idx >= 0 && static_cast<size_t>(idx) < g_fnameTable.size() &&
                g_state.hasSocketHead && g_fnameTable[static_cast<size_t>(idx)] == L"head")
            {
                exists = true;
            }
        }
        buf[g_pDoesSock_Ret.offset] = exists ? 1u : 0u;
    } else if (fn == &g_fnGetSocketLoc) {
        int32_t idx = 0;
        std::memcpy(&idx, buf + g_pGetSockLoc_Name.offset, 4);
        std::wstring sname;
        {
            std::lock_guard lock(g_fnameMu);
            if (idx >= 0 && static_cast<size_t>(idx) < g_fnameTable.size()) sname = g_fnameTable[static_cast<size_t>(idx)];
        }
        if (sname == L"head" && g_state.hasSocketHead) {
            WriteMockVec(buf + g_pGetSockLoc_Ret.offset, g_state.socketHeadX, g_state.socketHeadY, g_state.socketHeadZ);
        } else {
            WriteMockVec(buf + g_pGetSockLoc_Ret.offset, g_objFollowActor.vecX, g_objFollowActor.vecY, g_objFollowActor.vecZ);
        }
    } else if (fn == &g_fnSetViewTarget) {
        ++g_state.setViewTargetCalls;
        void* tgt = MockReadObjSlotRaw(buf + g_pSetVt_Target.offset);
        float blendT = 0.0f;
        std::memcpy(&blendT, buf + g_pSetVt_Time.offset, 4);
        uint8_t blendFn = buf[g_pSetVt_Func.offset];
        float blendExp = 0.0f;
        std::memcpy(&blendExp, buf + g_pSetVt_Exp.offset, 4);
        bool lockOut = (buf[g_pSetVt_Lock.offset] & g_pSetVt_Lock.boolBitMask) != 0;
        if (g_state.noopSetVtOnRestore && FindSpawnedCamIdx(tgt) < 0) {
            void* stranded = ActiveSpawnedCam();
            g_currentViewTarget     = stranded;
            g_objCam.objRef0        = EncodeObjSlot(stranded);
            g_objCam.objRef2        = EncodeObjSlot(stranded);
            g_objCam.blendTimeToGoF = 0.35f;
        } else if (!g_state.disableSetVtBlendClear) {
            if (blendT > 1e-6f) {
                g_objCam.objRef2              = EncodeObjSlot(tgt);
                g_objCam.blendTimeToGoF       = blendT;
                g_objCam.blendParams.timeF    = blendT;
                g_objCam.blendParams.funcB    = blendFn;
                g_objCam.blendParams.expF     = blendExp;
                g_objCam.blendParams.lockFlag = lockOut ? 1u : 0u;
            } else {
                g_currentViewTarget           = tgt;
                g_objCam.objRef0              = EncodeObjSlot(tgt);
                g_objCam.objRef2              = nullptr;
                g_objCam.blendTimeToGoF       = 0.0f;
                g_objCam.blendParams.timeF    = 0.0f;
                g_objCam.blendParams.funcB    = 0;
                g_objCam.blendParams.expF     = 0.0f;
                g_objCam.blendParams.lockFlag = 0u;
            }
        } else {
            g_currentViewTarget = tgt;
            g_objCam.objRef0    = EncodeObjSlot(tgt);
        }
        if (g_state.combatOverrideOnSetVtRestore && FindSpawnedCamIdx(tgt) < 0) {
            g_currentViewTarget           = &g_objExternalCutCam;
            g_objCam.objRef0              = EncodeObjSlot(&g_objExternalCutCam);
            g_objCam.objRef2              = EncodeObjSlot(&g_objFollowActor);
            g_objCam.blendTimeToGoF       = 0.22f;
            g_objCam.blendParams.timeF    = 0.6f;
            g_objCam.blendParams.funcB    = 2;
            g_objCam.blendParams.expF     = 1.5f;
            g_objCam.blendParams.lockFlag = 0u;
        }
        SyncStateFromObjects();
        if (g_state.selfUninstallOnSetVtMod) {
            void* m = g_state.selfUninstallOnSetVtMod;
            g_state.selfUninstallOnSetVtMod = nullptr;
            Mock_UninstallMod(m);
        }
    } else if (fn == &g_fnGetViewTarget) {
        // Real UE `APlayerCameraManager::GetViewTarget()` returns `PendingViewTarget.Target` whenever an A->B blend is active!
        void* pvt = DecodeObjSlot(g_objCam.objRef2);
        void* vt  = DecodeObjSlot(g_objCam.objRef0);
        MockWriteObjSlotRaw(buf + g_pGetVt_Ret.offset, pvt ? pvt : vt);
    } else if (fn == &g_fnCreateSeqPlayer) {
        g_state.createdSeqAlive    = true;
        g_objItems[20].unreachable = false;
        g_objItems[20].obj         = &g_objCreatedSeqPlayer;
        MockWriteObjSlotRaw(buf + g_pCreateSeq_Ret.offset, &g_objCreatedSeqPlayer);
    } else if (fn == &g_fnGetSequence) {
        MockWriteObjSlotRaw(buf + g_pGetSeq_Ret.offset, g_state.seqUnbound ? nullptr : &g_objSeqAsset);
    } else if (fn == &g_fnGetIsPlaying) {
        buf[0] = g_state.seqIsPlaying ? 1u : 0u;
    } else if (fn == &g_fnSeqPlay || fn == &g_fnSeqPlayLooping || fn == &g_fnSeqPlayTo) {
        ++g_state.seqPlayCalls;
        g_state.seqIsPlaying = true;
    } else if (fn == &g_fnSeqStop || fn == &g_fnSeqStopCur) {
        g_state.seqIsPlaying = false;
    } else if (fn == &g_fnSetFrameRange) {
        ++g_state.seqSetFrameRangeCalls;
        g_state.seqSetFrameRangeLastArgs = g_state.ue5DoubleLayout ? 3 : 2;
        int32_t sf = 0, dur = 0;
        float subf = 0.0f;
        std::memcpy(&sf, buf + 0, 4);
        std::memcpy(&dur, buf + 4, 4);
        if (g_state.ue5DoubleLayout) {
            std::memcpy(&subf, buf + 8, 4);
        }
        g_state.seqStartFrame      = sf;
        g_state.seqEndFrame        = sf + dur;
        g_state.seqEndSubFrame     = subf;
        g_state.seqLastSubFramesArg= subf;
        if (g_state.selfUninstallOnSeqSetFrameRangeMod) {
            void* m = g_state.selfUninstallOnSeqSetFrameRangeMod;
            g_state.selfUninstallOnSeqSetFrameRangeMod = nullptr;
            Mock_UninstallMod(m);
        }
    } else if (fn == &g_fnGetStartTime) {
        std::memcpy(buf + 0, &g_state.seqStartFrame, 4);
        float z = 0.0f;
        std::memcpy(buf + 4, &z, 4);
    } else if (fn == &g_fnGetCurrentTime) {
        std::memcpy(buf + 0, &g_state.seqCurrentFrame, 4);
        std::memcpy(buf + 4, &g_state.seqCurSubFrame, 4);
    } else if (fn == &g_fnGetEndTime) {
        std::memcpy(buf + 0, &g_state.seqEndFrame, 4);
        std::memcpy(buf + 4, &g_state.seqEndSubFrame, 4);
    } else if (fn == &g_fnSetPlaybackPos) {
        ++g_state.seqSetPlaybackPosCalls;
        g_state.seqLastPosType      = static_cast<int32_t>(buf[8]);
        g_state.seqLastUpdateMethod = static_cast<int32_t>(buf[9]);
        g_state.seqLastHasJumped    = ((buf[16] & 0x01u) != 0);
        if (!g_state.seqSetPlaybackPosNoop) {
            int32_t f = 0;
            float subf = 0.0f;
            std::memcpy(&f, buf + 0, 4);
            std::memcpy(&subf, buf + 4, 4);
            g_state.seqCurrentFrame = f;
            g_state.seqCurSubFrame  = subf;
        }
    } else {
        for (int i = 0; i < 10; ++i) {
            if (fn == &g_fnSgGet[i]) {
                std::memcpy(buf + 0, &g_state.gusScalabilityLevels[i], sizeof(int32_t));
                break;
            }
            if (fn == &g_fnSgSet[i]) {
                int32_t v = 0;
                std::memcpy(&v, buf + 0, sizeof(int32_t));
                g_state.gusScalabilityLevels[i] = v;
                break;
            }
        }
    }
}

void RunProcessEventWithHooks(void* obj, void* uFn, void* parms) {
    std::vector<std::shared_ptr<PeEntry>> preSnap, postSnap;
    {
        std::lock_guard lock(g_cbMu);
        for (const auto& [id, ent] : g_peCbs) {
            ent->activeExecutors.fetch_add(1, std::memory_order_acq_rel);
            preSnap.push_back(ent);
        }
        for (const auto& [id, ent] : g_pePostCbs) {
            ent->activeExecutors.fetch_add(1, std::memory_order_acq_rel);
            postSnap.push_back(ent);
        }
    }
    RC::Unreal::Hook::TCallbackIterationData<void> iterData{};
    ++tl_mockCallbackDepth;
    for (auto& ent : preSnap) {
        try {
            ent->fn(iterData, reinterpret_cast<RC::Unreal::UObject*>(obj), reinterpret_cast<RC::Unreal::UFunction*>(uFn), parms);
        } catch (...) {
            ++g_state.escapedHookExceptions;
        }
        ent->activeExecutors.fetch_sub(1, std::memory_order_acq_rel);
    }
    Mock_UObjectProcessEvent(obj, uFn, parms);
    for (auto& ent : postSnap) {
        try {
            ent->fn(iterData, reinterpret_cast<RC::Unreal::UObject*>(obj), reinterpret_cast<RC::Unreal::UFunction*>(uFn), parms);
        } catch (...) {
            ++g_state.escapedHookExceptions;
        }
        ent->activeExecutors.fetch_sub(1, std::memory_order_acq_rel);
    }
    --tl_mockCallbackDepth;
}

// --- Test Harness Control Functions ---

MockEngineState* __cdecl Mock_GetState() {
    SyncStateFromObjects();
    return &g_state;
}

void __cdecl Mock_ResetState() {
    SyncDynamicSchemas();
    {
        std::lock_guard lock(g_cbMu);
        g_engCbs.clear();
        g_vpCbs.clear();
        g_peCbs.clear();
        g_pePostCbs.clear();
        g_scriptHooks.clear();
        g_nextCbId = 1;
        g_nextScriptHookId = 1;
    }
    {
        std::lock_guard lock(g_cvarMu);
        g_cvars.clear();
        g_cvarPriority.clear();
        g_liveSetResCvar.clear();
        g_cvars[L"r.FullScreenMode"]            = 1.0;
        g_cvarPriority[L"r.FullScreenMode"]     = 3; // ECVF_SetByGameSetting
        g_cvars[L"sg.ResolutionQuality"]        = 100.0;
        g_cvarPriority[L"sg.ResolutionQuality"] = 2; // ECVF_SetByScalability
        for (int i = 0; i < 10; ++i) {
            g_cvars[kMockSgCvars[i]]        = 3.0;
            g_cvarPriority[kMockSgCvars[i]] = 2;
        }
    }
    {
        std::lock_guard lock(g_fnameMu);
        g_fnameTable.assign(1, L"None");
    }
    g_registeredUnrealInitCb = nullptr;
    g_state = MockEngineState{};
    g_state.gameThreadId = GetCurrentThreadId();
    g_prevHudDestroyed = g_prevSeqDestroyed = g_prevWorld1Destroyed = g_prevKslDestroyed = false;
    for (size_t i = 0; i < kMockSpawnedCamPoolSize; ++i) {
        g_spawnedCamAlive[i] = false;
        g_objSpawnedCams[i].vecX = g_objSpawnedCams[i].vecY = g_objSpawnedCams[i].vecZ = 0.0;
        g_objSpawnedCams[i].rotPitch = g_objSpawnedCams[i].rotYaw = g_objSpawnedCams[i].rotRoll = 0.0;
        const size_t itemIdx = ItemIdxForSpawnedCam(static_cast<int>(i));
        g_objItems[itemIdx]  = { nullptr, true, static_cast<int32_t>(115 + i * 7) };
    }
    g_lastSpawnedCam    = nullptr;
    g_currentViewTarget = nullptr;
    g_objItems[5]  = { &g_objKsl, false, 105 };
    g_objItems[3]  = { &g_objWorld1, false, 103 };
    g_objItems[9]  = { &g_objHud, false, 109 };
    g_objItems[11] = { &g_objSeqActor, false, 111 };
    g_objItems[12] = { &g_objSeqPlayer, false, 112 };
    g_objItems[17] = { &g_objFollowActor, false, 117 };
    g_objItems[18] = { &g_objFollowSkel, false, 118 };
    g_objItems[20] = { nullptr, true, 120 };
    SyncObjectsFromState();
    UpdateCbCounters();
}

void __cdecl Mock_SetCvar(const wchar_t* name, double value, bool exists) {
    std::lock_guard lock(g_cvarMu);
    if (exists) {
        g_cvars[name]        = value;
        g_cvarPriority[name] = 0; // ECVF_SetByConstructor
        if (WEqualsIgnoreCase(name, L"r.VSync")) {
            g_state.gusVSyncEnabled = (std::fabs(value) > 0.5);
        } else if (WEqualsIgnoreCase(name, L"t.MaxFPS")) {
            g_state.gusFrameRateLimit = static_cast<float>(value);
        }
    } else {
        g_cvars.erase(name);
        g_cvarPriority.erase(name);
    }
}

void __cdecl Mock_SetCvarConsole(const wchar_t* name, double value) {
    std::lock_guard lock(g_cvarMu);
    g_cvars[name]        = value;
    g_cvarPriority[name] = 7; // ECVF_SetByConsole
}

void __cdecl Mock_ExecConsoleCmd(const wchar_t* cmdRaw) {
    if (!cmdRaw) return;
    std::wstring cmd(cmdRaw);
    size_t sp = cmd.find(L' ');
    if (sp == std::wstring::npos) return;
    std::wstring key = cmd.substr(0, sp);
    std::wstring arg = cmd.substr(sp + 1);
    std::lock_guard lock(g_cvarMu);
    if (WEqualsIgnoreCase(key, L"r.SetRes")) {
        g_liveSetResCvar = arg;
        if (!arg.empty()) {
            std::string narrow;
            for (wchar_t ch : cmd) narrow.push_back(static_cast<char>(ch & 0x7F));
            std::snprintf(g_state.lastResCmdExecuted, sizeof(g_state.lastResCmdExecuted), "%s", narrow.c_str());
            int32_t rw = 0, rh = 0, rm = -1;
            if (ParseMockSetResSpec(arg, rw, rh, rm)) {
                ApplyMockViewportResize(rw, rh, rm);
            }
        } else {
            g_state.lastResCmdExecuted[0] = '\0';
        }
        return;
    }
    if (WEqualsIgnoreCase(key, L"Scalability")) {
        int32_t lvl = static_cast<int32_t>(std::wcstol(arg.c_str(), nullptr, 10));
        ApplyMockScalabilityCommandLocked(lvl);
        return;
    }
    double num = std::wcstod(arg.c_str(), nullptr);
    g_cvars[key]        = num;
    g_cvarPriority[key] = 7; // ECVF_SetByConsole
}

void __cdecl Mock_ApplyGameMenuSettings(bool vsyncEnabled, float frameRateLimit) {
    g_state.gusVSyncEnabled   = vsyncEnabled;
    g_state.gusFrameRateLimit = frameRateLimit;
    ++g_state.gusApplyNonResCalls;
    std::lock_guard lock(g_cvarMu);
    if (auto it = g_cvars.find(L"r.VSync"); it != g_cvars.end()) {
        const int prio = g_cvarPriority[L"r.VSync"];
        if (prio <= 3) {
            it->second                 = vsyncEnabled ? 1.0 : 0.0;
            g_cvarPriority[L"r.VSync"] = 3; // ECVF_SetByGameSetting
        } else {
            ++g_state.cvarPriorityBlockedWrites;
        }
    }
    if (auto it = g_cvars.find(L"t.MaxFPS"); it != g_cvars.end()) {
        it->second = static_cast<double>(frameRateLimit);
        if (g_cvarPriority[L"t.MaxFPS"] < 3) g_cvarPriority[L"t.MaxFPS"] = 3;
    }
}

bool __cdecl Mock_GetCvar(const wchar_t* name, double* outVal) {
    std::lock_guard lock(g_cvarMu);
    auto it = g_cvars.find(name);
    if (it == g_cvars.end()) return false;
    if (outVal) *outVal = it->second;
    return true;
}

void* __cdecl Mock_LoadAndStartMod(const wchar_t* modDllPath) {
    InitMockSchemaOnce();
    if (!g_loadedModDll) {
        g_loadedModDll = LoadLibraryW(modDllPath);
    }
    if (!g_loadedModDll) return nullptr;
    using PFN_StartMod = void*(__cdecl*)();
    auto fnStart = reinterpret_cast<PFN_StartMod>(GetProcAddress(g_loadedModDll, "start_mod"));
    if (!fnStart) return nullptr;
    void* mod = fnStart();
    g_lastStartedMod.store(mod, std::memory_order_seq_cst);
    return mod;
}

void __cdecl Mock_FireUnrealInit(void* modPtr) {
    g_state.ue4ssInitialized = true;
    if (g_registeredUnrealInitCb) {
        g_registeredUnrealInitCb(modPtr);
    }
    if (modPtr) {
        void** vt = *reinterpret_cast<void***>(modPtr);
        if (vt && vt[kSlotOnUnrealInit]) {
            using PFN_OnUnrealInit = void(__fastcall*)(void*);
            reinterpret_cast<PFN_OnUnrealInit>(vt[kSlotOnUnrealInit])(modPtr);
        }
    }
}

void __cdecl Mock_UninstallMod(void* modPtr) {
    if (!g_loadedModDll || !modPtr) return;
    using PFN_UninstallMod = void(__cdecl*)(void*);
    auto fnUn = reinterpret_cast<PFN_UninstallMod>(GetProcAddress(g_loadedModDll, "uninstall_mod"));
    if (fnUn) fnUn(modPtr);
    g_registeredUnrealInitCb = nullptr;
}

int __cdecl Mock_PumpEngineTick(float deltaSec) {
    g_state.gameThreadId = GetCurrentThreadId();
    SyncObjectsFromState();
    std::vector<std::shared_ptr<EngEntry>> snapshot;
    {
        std::lock_guard lock(g_cbMu);
        for (const auto& [id, ent] : g_engCbs) {
            ent->activeExecutors.fetch_add(1, std::memory_order_acq_rel);
            snapshot.push_back(ent);
        }
    }
    RC::Unreal::Hook::TCallbackIterationData<void> iterData{};
    ++tl_mockCallbackDepth;
    for (auto& ent : snapshot) {
        try {
            ent->fn(iterData, reinterpret_cast<RC::Unreal::UEngine*>(&g_objGe), deltaSec, false);
        } catch (...) {
            ++g_state.escapedHookExceptions;
        }
        if (g_state.callbackHoldMs > 0) Sleep(g_state.callbackHoldMs);
        ent->activeExecutors.fetch_sub(1, std::memory_order_acq_rel);
    }
    --tl_mockCallbackDepth;
    SyncStateFromObjects();
    return static_cast<int>(snapshot.size());
}

int __cdecl Mock_PumpViewportTick(float deltaSec) {
    g_state.gameThreadId = GetCurrentThreadId();
    SyncObjectsFromState();
    std::vector<std::shared_ptr<VpEntry>> snapshot;
    {
        std::lock_guard lock(g_cbMu);
        for (const auto& [id, ent] : g_vpCbs) {
            ent->activeExecutors.fetch_add(1, std::memory_order_acq_rel);
            snapshot.push_back(ent);
        }
    }
    RC::Unreal::Hook::TCallbackIterationData<void> iterData{};
    ++tl_mockCallbackDepth;
    for (auto& ent : snapshot) {
        try {
            ent->fn(iterData, nullptr, deltaSec);
        } catch (...) {
            ++g_state.escapedHookExceptions;
        }
        if (g_state.callbackHoldMs > 0) Sleep(g_state.callbackHoldMs);
        ent->activeExecutors.fetch_sub(1, std::memory_order_acq_rel);
    }
    --tl_mockCallbackDepth;
    SyncStateFromObjects();
    return static_cast<int>(snapshot.size());
}

int __cdecl Mock_PumpProcessEventCurThread() {
    SyncObjectsFromState();
    std::vector<std::shared_ptr<PeEntry>> snapshot;
    {
        std::lock_guard lock(g_cbMu);
        for (const auto& [id, ent] : g_peCbs) {
            ent->activeExecutors.fetch_add(1, std::memory_order_acq_rel);
            snapshot.push_back(ent);
        }
    }
    RC::Unreal::Hook::TCallbackIterationData<void> iterData{};
    ++tl_mockCallbackDepth;
    for (auto& ent : snapshot) {
        try {
            ent->fn(iterData,
                    reinterpret_cast<RC::Unreal::UObject*>(&g_objPc),
                    reinterpret_cast<RC::Unreal::UFunction*>(&g_fnGetFrameCount),
                    nullptr);
        } catch (...) {
            ++g_state.escapedHookExceptions;
        }
        if (g_state.callbackHoldMs > 0) Sleep(g_state.callbackHoldMs);
        ent->activeExecutors.fetch_sub(1, std::memory_order_acq_rel);
    }
    --tl_mockCallbackDepth;
    SyncStateFromObjects();
    return static_cast<int>(snapshot.size());
}

int __cdecl Mock_PumpProcessEvent() {
    g_state.gameThreadId = GetCurrentThreadId();
    return Mock_PumpProcessEventCurThread();
}

HMODULE __cdecl Mock_GetLoadedModHandle() {
    return g_loadedModDll;
}

void __cdecl Mock_TriggerExternalCameraCut() {
    g_state.gameThreadId = GetCurrentThreadId();
    SyncObjectsFromState();
    ++g_state.externalCutAttemptCount;
    // Simulate a LevelSequence trying to restore camera cuts and switch PlayerController ViewTarget to an external cut camera.
    uint8_t cutBuf[16]{};
    cutBuf[0] = 0; // SetDisableCameraCuts(false)
    RunProcessEventWithHooks(&g_objSeqPlayer, &g_fnSetCamCutsDis, cutBuf);

    uint8_t vtBuf[32]{};
    MockWriteObjSlotRaw(vtBuf + g_pSetVt_Target.offset, &g_objExternalCutCam);
    float blendT = 0.5f;
    std::memcpy(vtBuf + g_pSetVt_Time.offset, &blendT, 4);
    RunProcessEventWithHooks(&g_objPc, &g_fnSetViewTarget, vtBuf);
    SyncStateFromObjects();
}

void __cdecl Mock_SimulateNativePcmCut() {
    g_state.gameThreadId = GetCurrentThreadId();
    ++g_state.externalCutAttemptCount;
    g_currentViewTarget         = &g_objExternalCutCam;
    g_state.viewTargetKind      = 2;
    g_state.pendingViewTargetKind = 2;
    g_state.blendTimeToGo       = 0.5;
    SyncObjectsFromState();
}

void __cdecl Mock_SimulateSequenceCreateAndPlay(bool alsoPlay) {
    g_state.gameThreadId = GetCurrentThreadId();
    SyncObjectsFromState();
    if (!g_state.seqSkipCreateHook) {
        uint8_t createBuf[32]{};
        MockWriteObjSlotRaw(createBuf + g_pCreateSeq_Ctx.offset, &g_objWorld1);
        MockWriteObjSlotRaw(createBuf + g_pCreateSeq_Asset.offset, &g_objSeqAsset);
        RunProcessEventWithHooks(&g_objLevelSeqPlayerCdo, &g_fnCreateSeqPlayer, createBuf);
    } else {
        g_state.createdSeqAlive    = true;
        g_objItems[20].unreachable = false;
        g_objItems[20].obj         = &g_objCreatedSeqPlayer;
    }
    if (alsoPlay) {
        uint8_t playBuf[16]{};
        RunProcessEventWithHooks(&g_objCreatedSeqPlayer, &g_fnSeqPlay, playBuf);
    }
    SyncStateFromObjects();
}

void __cdecl Mock_SimulateBlueprintVmSequenceAndCut(bool triggerSetVtCut) {
    g_state.gameThreadId = GetCurrentThreadId();
    SyncObjectsFromState();

    auto runScriptHooks = [](void* contextObj, void* uFn, uint8_t* parms, void* resultPtr, const std::function<void()>& nativeExec) {
        std::vector<std::shared_ptr<ScriptHookEntry>> snap;
        {
            std::lock_guard lock(g_cbMu);
            auto it = g_scriptHooks.find(uFn);
            if (it != g_scriptHooks.end()) {
                for (const auto& e : it->second) {
                    e->activeExecutors.fetch_add(1, std::memory_order_acq_rel);
                    snap.push_back(e);
                }
            }
        }
        MockFFrame frame{ parms };
        RC::Unreal::UnrealScriptFunctionCallableContext ctx{};
        ctx.context  = contextObj;
        ctx.theStack = &frame;
        ctx.result   = resultPtr;
        ++tl_mockCallbackDepth;
        for (const auto& e : snap) {
            ctx.hookId = e->preId;
            if (e->preFn) {
                try {
                    e->preFn(ctx, e->customData);
                } catch (...) {
                    ++g_state.escapedHookExceptions;
                }
            }
        }
        if (nativeExec) nativeExec();
        for (const auto& e : snap) {
            ctx.hookId = e->postId;
            if (e->postFn) {
                try {
                    e->postFn(ctx, e->customData);
                } catch (...) {
                    ++g_state.escapedHookExceptions;
                }
            }
            e->activeExecutors.fetch_sub(1, std::memory_order_acq_rel);
        }
        --tl_mockCallbackDepth;
    };

    // 1. Blueprint VM CreateLevelSequencePlayer: `parms + offRet` left 0 while `ctx.result` receives the new player!
    uint8_t createParms[32]{};
    uint8_t retSlot[16]{};
    MockWriteObjSlotRaw(createParms + g_pCreateSeq_Ctx.offset, &g_objWorld1);
    MockWriteObjSlotRaw(createParms + g_pCreateSeq_Asset.offset, &g_objSeqAsset);
    runScriptHooks(&g_objLevelSeqPlayerCdo, &g_fnCreateSeqPlayer, createParms, retSlot, [&]() {
        g_state.createdSeqAlive    = true;
        g_objItems[20].unreachable = false;
        g_objItems[20].obj         = &g_objCreatedSeqPlayer;
        g_objItems[20].serial      = g_state.zeroSerialCreatedSeq ? 0 : 120;
        MockWriteObjSlotRaw(retSlot, &g_objCreatedSeqPlayer);
    });

    // 2. Blueprint VM MovieSceneSequencePlayer:Play (direct native VM dispatch, zero ProcessEvent!)
    uint8_t playParms[16]{};
    runScriptHooks(&g_objCreatedSeqPlayer, &g_fnSeqPlay, playParms, nullptr, [&]() {
        Mock_UObjectProcessEvent(&g_objCreatedSeqPlayer, &g_fnSeqPlay, playParms);
    });

    // 3. Optional Blueprint VM PlayerController:SetViewTargetWithBlend external camera cut attempt!
    if (triggerSetVtCut) {
        ++g_state.externalCutAttemptCount;
        uint8_t vtParms[32]{};
        MockWriteObjSlotRaw(vtParms + g_pSetVt_Target.offset, &g_objExternalCutCam);
        float blendT = 0.5f;
        std::memcpy(vtParms + g_pSetVt_Time.offset, &blendT, 4);
        runScriptHooks(&g_objPc, &g_fnSetViewTarget, vtParms, nullptr, [&]() {
            Mock_UObjectProcessEvent(&g_objPc, &g_fnSetViewTarget, vtParms);
        });
    }
    SyncStateFromObjects();
}

} // extern "C"

#pragma warning(pop)

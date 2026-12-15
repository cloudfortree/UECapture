#pragma once

#include <windows.h>
#include <cstdint>

namespace mock_ue4ss {

// Shared C-ABI control block exposed by `mock_ue4ss_*.dll` so `verify_game_thread_cpp.exe` can
// mutate mock Unreal Engine state, drive real `start_mod`/`uninstall_mod` + GameThread callbacks,
// and inspect readbacks/rollbacks across the real compiled `Mods/UECapture/dlls/main.dll` boundary!
struct MockEngineState {
    // UEngine fixed-frame-rate state
    bool     bUseFixedFrameRate        = false;
    float    fixedFrameRate            = 37.0f;

    // World/Controller availability & GC destruction simulation (for FWeakObjectPtr safety!)
    bool     pcValid                   = true;
    bool     giValid                   = false;
    bool     giHasWorld                = true;
    bool     useWorld2                 = false;
    bool     hudDestroyed              = false;
    bool     seqDestroyed              = false;
    bool     world1Destroyed           = false;
    bool     kslDestroyed              = false;

    // GameplayStatics / KismetSystemLibrary simulation
    bool     hasGetWorldDeltaSeconds   = true;
    double   currentWorldDt            = 1.0 / 37.0;
    int      dtCallCount               = 0;
    double   globalTimeDilation        = 1.0;
    double   world2TimeDilation        = 1.0;

    bool     hasGetFrameCount          = false;
    int64_t  frameCount                = 100;
    bool     hasGetRealTimeSeconds     = false;
    double   realTimeSeconds           = 10.0;
    double   world2RealTimeSeconds     = 0.0;

    // HUD / CameraFade / CameraCuts / Slomo / Display Mode
    bool     hasHud                    = true;
    bool     bShowHUD                  = true;
    bool     hasCameraMgr              = true;
    bool     camFadeNativeOnly         = false; // True simulates standard UE Shipping where fade properties are native non-UPROPERTY members
    bool     blendPropsNativeOnly      = false; // True simulates native non-UPROPERTY ViewTarget BlendTimeToGo/BlendParams
    bool     hideStopCameraFadeFn      = false;
    bool     hideEnableFadingKeepFadeAmount = false;
    bool     bEnableFading             = false;
    double   fadeAmount                = 0.0;
    double   fadeTimeRemaining         = 0.0;
    bool     bHoldFadeWhenFinished     = false;
    int      stopCameraFadeCalls       = 0;
    bool     hasSeqActor               = false;
    bool     cameraCutsDisabled        = false;
    bool     hasSlomoTrack             = false;
    int32_t  screenResX                = 1920;
    int32_t  screenResY                = 1080;
    int32_t  fullscreenMode            = 2; // "w"
    int32_t  preferredFullscreenMode   = 0;
    HWND     mockGameHwnd              = nullptr;
    int32_t  liveViewportW             = 1920;
    int32_t  liveViewportH             = 1080;
    int32_t  liveViewportMode          = 2;
    bool     swapIntPointOffsets       = false;
    bool     gusVSyncEnabled           = false;
    bool     gusHdrDisplayEnabled      = false;
    float    gusFrameRateLimit         = 0.0f;
    float    gusResolutionQuality      = 100.0f;
    int32_t  gusScalabilityLevels[10]  = { 3, 3, 3, 3, 3, 3, 3, 3, 3, 3 };
    int      gusApplyNonResCalls       = 0;
    int      cvarPriorityBlockedWrites = 0;

    // Layer-1 Dynamic UE4 Float vs UE5 Double & Camera/Sequencer Simulation State
    bool     ue5DoubleLayout           = false;
    bool     hasFollowActor            = true;
    double   followActorX              = 100.0;
    double   followActorY              = 200.0;
    double   followActorZ              = 50.0;
    double   followActorYaw            = 0.0;
    bool     hasSocketHead             = true;
    double   socketHeadX               = 110.0;
    double   socketHeadY               = 205.0;
    double   socketHeadZ               = 180.0;
    double   lastCameraX               = 0.0;
    double   lastCameraY               = 0.0;
    double   lastCameraZ               = 0.0;
    double   lastCameraPitch           = 0.0;
    double   lastCameraYaw             = 0.0;
    double   lastCameraRoll            = 0.0;
    double   lastCameraFov             = 90.0;
    double   lastCameraAspectRatio     = 1.7777777778;
    bool     lastCameraConstrainAspect = false;
    int      spawnedCameraCount        = 0;
    int      destroyedCameraCount      = 0;
    bool     spawnedCameraAlive        = false;
    int      viewTargetKind            = 0; // 0 = FollowActor/Pawn, 1 = SpawnedCamera, 2 = ExternalCutCam
    int      pendingViewTargetKind     = 0; // 0 = nullptr, 1 = SpawnedCamera, 2 = ExternalCutCam, 3 = FollowActor
    double   blendTimeToGo             = 0.0;
    double   blendTotalTime            = 0.0;
    uint8_t  blendFunc                 = 0;
    double   blendExp                  = 0.0;
    bool     lockOutgoing              = false;
    bool     disableSetVtBlendClear    = false;
    bool     leaveFadeNonZeroAfterStopOnce = false;
    bool     hideFadeAmountAfterStop       = false;
    int      fadeHideAfterStopLookups      = 0;
    int      externalCutAttemptCount   = 0;
    int      beginSpawnActorCalls      = 0;
    int      finishSpawningActorCalls  = 0;
    int      setViewTargetCalls        = 0;
    int      setDisableCameraCutsCalls = 0;
    bool     combatOverrideOnSetVtRestore = false;
    bool     noopSetVtOnRestore           = false;
    bool     seqPlayerOnlyGetSequence     = false;
    bool     seqSkipCreateHook            = false;
    bool     seqUnbound                   = false;
    bool     seqExposeIsPlaying           = false;

    int32_t  seqStartFrame             = 0;
    int32_t  seqEndFrame               = 300;
    float    seqEndSubFrame            = 0.0f;
    int32_t  seqCurrentFrame           = 25;
    float    seqCurSubFrame            = 0.0f;
    bool     seqIsPlaying              = false;
    int      seqSetFrameRangeCalls     = 0;
    int      seqSetFrameRangeLastArgs  = 0;
    float    seqLastSubFramesArg       = 0.0f;
    int      seqSetPlaybackPosCalls    = 0;
    int32_t  seqLastUpdateMethod       = -1;
    int32_t  seqLastPosType            = -1;
    bool     seqLastHasJumped          = false;
    int      seqPlayCalls              = 0;
    bool     createdSeqAlive           = false;
    bool     failNextCamSeqRegCb       = false;
    bool     badSeqSetFrameRangeSchema = false;
    bool     seqSetPlaybackPosNoop     = false;
    void*    selfUninstallOnSetVtMod   = nullptr;
    void*    selfUninstallOnSeqSetFrameRangeMod = nullptr;
    int      activePrePeCallbacks      = 0;
    int      activePostPeCallbacks     = 0;

    // Reflection edge-case fault/encoding toggles
    bool     useObjectPtrEncoding      = false; // Encodes ObjectProperty slots as `(ptr ^ 5)` to catch raw-ptr reads!
    bool     throwInProcessEventOnce   = false; // Throws C++ exception once inside ProcessEvent to test FString RAII!

    // CVar simulation controls
    bool     ue4MissingLumenMode       = false;
    bool     lockFidelityFi            = false;
    bool     clampVendorUpscalers      = false;
    bool     canReadFi                 = true;
    bool     canWriteFi                = true;
    int      hdrReads                  = 0;

    // Thread identity & blocking UnregisterCallback / deadlock / quarantine simulation
    DWORD    gameThreadId              = 0;
    bool     gameThreadInitialized     = true;
    bool     failUnregisterCallback    = false;
    bool     selfDeadlockDetected      = false;
    uint32_t callbackHoldMs            = 0;
    uint32_t unregisterDelayMs         = 0;
    void*    selfUninstallModOnNextReflectionCall = nullptr;
    void*    selfUninstallModOnConsoleCmd         = nullptr;
    bool     directShutdownOnNextReflectionCall   = false;
    HANDLE   callbackEnteredHoldEvt               = nullptr;
    HANDLE   holdCallbackExitEvt                  = nullptr;
    HANDLE   unregisterEnteredEvt                 = nullptr;
    HANDLE   holdUnregisterCallbackEvt            = nullptr;

    // Lifecycle diagnostics
    bool     ue4ssInitialized          = false;
    bool     engineTickAvailable       = true;
    int      baseCtorCalls             = 0;
    int      baseDtorCalls             = 0;
    int      regOnUnrealInitCalls      = 0;
    int      regCallbackCalls          = 0;
    int      unregisterCallbackCalls   = 0;
    int      activeCallbackCount       = 0;
    int      fstringCtorCalls          = 0;
    int      fstringDtorCalls          = 0;
    int      execConsoleArgChecksOk    = 0;
    int      intPointStaticFindHits    = 0;
    int      staticFindSlowCalls       = 0;
    int      findFirstOfCalls          = 0;
    int      findAllOfCalls            = 0;
    int      fullNameCalls             = 0;
    int      processEventCalls         = 0;
    int      getFrameCountCalls        = 0;
    int      getFuncCalls              = 0;
    int      playLookups               = 0;
    int      loopingLookups            = 0;
    int      vectorLookups             = 0;
    int      rangeLookups              = 0;
    bool     replaceHookFunctions      = false;
    bool     manyActors                = false;
    int      actorLookups              = 0;
    int      extraActorNameCalls       = 0;
    char     lastResCmdExecuted[64]{};

    // Reflection exception & hook-firewall simulation controls (D-08 / D-09)
    bool     throwOnSetObjPropVal      = false;
    bool     throwOnGetObjPropVal      = false;
    bool     throwOnBoolPropContainer  = false;
    bool     throwOnFStringCtor        = false;
    int      setObjPropValThrows       = 0;
    int      getObjPropValThrows       = 0;
    int      boolPropContainerThrows   = 0;
    int      fstringCtorThrows         = 0;
    int      escapedHookExceptions     = 0;

    // Zero-serial weak ptr & Blueprint VM ScriptHook simulation/telemetry (D-10 / D-03 / D-02)
    bool     zeroSerialKsl             = false;
    bool     zeroSerialFollowActor     = false;
    bool     zeroSerialCreatedSeq      = false;
    bool     zeroSerialWeakCtorCalled  = false;
    int      regScriptHookCalls           = 0;
    int      unregScriptHookCalls         = 0;
    int      activeScriptHookCount        = 0;
    int      offGameThreadScriptHookCalls = 0;
    HANDLE   getFrameCountEnteredEvt      = nullptr;
    HANDLE   holdGetFrameCountEvt         = nullptr;
};

using PFN_MockGetState                  = MockEngineState*(__cdecl*)();
using PFN_MockResetState                = void(__cdecl*)();
using PFN_MockSetCvar                   = void(__cdecl*)(const wchar_t* name, double value, bool exists);
using PFN_MockSetCvarConsole            = void(__cdecl*)(const wchar_t* name, double value);
using PFN_MockExecConsoleCmd            = void(__cdecl*)(const wchar_t* cmd);
using PFN_MockApplyGameMenuSettings     = void(__cdecl*)(bool vsyncEnabled, float frameRateLimit);
using PFN_MockGetCvar                   = bool(__cdecl*)(const wchar_t* name, double* outVal);
using PFN_MockLoadAndStartMod           = void*(__cdecl*)(const wchar_t* modDllPath);
using PFN_MockFireUnrealInit            = void(__cdecl*)(void* modPtr);
using PFN_MockUninstallMod              = void(__cdecl*)(void* modPtr);
using PFN_MockPumpEngineTick            = int(__cdecl*)(float deltaSec);
using PFN_MockPumpViewportTick          = int(__cdecl*)(float deltaSec);
using PFN_MockPumpProcessEvent          = int(__cdecl*)();
using PFN_MockPumpProcessEventCurThread = int(__cdecl*)();
using PFN_MockGetLoadedModHandle        = HMODULE(__cdecl*)();
using PFN_MockTriggerExternalCameraCut  = void(__cdecl*)();
using PFN_MockSimulateNativePcmCut      = void(__cdecl*)();
using PFN_MockSimSeqCreateAndPlay       = void(__cdecl*)(bool alsoPlay);
using PFN_MockSimBlueprintSeqAndCut     = void(__cdecl*)(bool triggerSetVtCut);

} // namespace mock_ue4ss

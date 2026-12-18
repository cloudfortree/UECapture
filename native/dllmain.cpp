#define UECAP_EXPORTS
#include "ue_capture_api.h"
#include "capture_manager.h"
#include "gpu_caps.h"
#include "ue4ss_bridge.h"

#include <intrin.h>
#include <cstring>
#include <sstream>

#pragma intrinsic(_ReturnAddress)

namespace {

std::string EscapeJsonStr(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return out;
}

int CopyUtf8Reply(const std::string& resp, char* outBuf, int outBufCap) {
    if (outBuf && outBufCap > 0) {
        const size_t copyLen = (resp.size() < static_cast<size_t>(outBufCap - 1))
            ? resp.size()
            : static_cast<size_t>(outBufCap - 1);
        std::memcpy(outBuf, resp.data(), copyLen);
        outBuf[copyLen] = '\0';
    }
    return static_cast<int>(resp.size());
}

} // namespace

extern "C" {

UECAP_API void* start_mod(void) {
    uecap::LaunchWindowScope launch;
    return uecap::Ue4ssBridge::Instance().StartMod(_ReturnAddress());
}

UECAP_API void uninstall_mod(void* mod_ptr) {
    uecap::Ue4ssBridge::Instance().UninstallMod(mod_ptr);
}

UECAP_API int uecap_initialize(const wchar_t* mod_root_dir) {
    return uecap::CaptureManager::Instance().Initialize(mod_root_dir) ? 1 : 0;
}

UECAP_API void uecap_shutdown(void) {
    uecap::CaptureManager::Instance().Shutdown();
}

UECAP_API int uecap_command_json(const char* request_utf8, char* out_buf, int out_buf_cap) {
    if (!uecap::CaptureManager::Instance().IsInitialized()) {
        uecap::CaptureManager::Instance().Initialize(nullptr);
    }
    std::string resp = uecap::CaptureManager::Instance().HandleJsonCommand(request_utf8 ? request_utf8 : "{\"op\":\"status\"}");
    return CopyUtf8Reply(resp, out_buf, out_buf_cap);
}

UECAP_API void uecap_notify_game_tick(void) {
    uecap::CaptureManager::Instance().NotifyGameTick();
}

UECAP_API void uecap_set_gt_bridge_active_for_test(int active) {
    uecap::CaptureManager::Instance().SetGameThreadBridgeActive(active != 0);
}

UECAP_API void uecap_set_external_engine_ack_for_test(int allow) {
    uecap::CaptureManager::Instance().SetAllowExternalEngineAckForTest(allow != 0);
}

UECAP_API int uecap_verify_ue4ss_pe_abi(const wchar_t* ue4ss_dll_path, char* out_buf, int out_buf_cap) {
    const auto res = uecap::VerifyUe4ssPeFileOffline(ue4ss_dll_path);
    std::ostringstream oss;
    oss << "{\"load_abi_ok\":" << (res.loadAbiOk ? "true" : "false")
        << ",\"level2_reflection_ok\":" << (res.level2ReflectionOk ? "true" : "false")
        << ",\"has_register_on_unreal_init\":" << (res.hasRegisterOnUnrealInit ? "true" : "false")
        << ",\"has_is_ue4ss_initialized\":" << (res.hasIsUe4ssInitialized ? "true" : "false")
        << ",\"verified_vtable_slots\":" << res.verifiedVtableSlots
        << ",\"bridge_level\":" << res.bridgeLevel
        << ",\"abi_profile\":\"" << EscapeJsonStr(res.abiProfile) << "\""
        << ",\"detail\":\"" << EscapeJsonStr(res.detail) << "\"}";
    CopyUtf8Reply(oss.str(), out_buf, out_buf_cap);
    return res.bridgeLevel;
}

UECAP_API int uecap_wait_deferred_teardowns_for_test(uint32_t timeout_ms) {
    return uecap::Ue4ssBridge::Instance().WaitForDeferredTeardowns(timeout_ms) ? 1 : 0;
}

UECAP_API uint32_t uecap_get_quarantined_runtime_count_for_test(void) {
    return uecap::Ue4ssBridge::Instance().GetQuarantinedRuntimeCount();
}

UECAP_API void uecap_set_fail_deferred_teardown_thread_for_test(int fail_once) {
    uecap::Ue4ssBridge::Instance().SetTestFailDeferredTeardownThread(fail_once != 0);
}

UECAP_API void uecap_set_teardown_wait_timeout_ms_for_test(uint32_t timeout_ms) {
    uecap::Ue4ssBridge::Instance().SetTestTeardownWaitTimeoutMs(timeout_ms);
}

UECAP_API void uecap_set_late_probe_delay_ms_for_test(uint32_t delay_ms) {
    uecap::EarlyObserver::Instance().SetTestLateProbeDelayMs(delay_ms);
}

UECAP_API void uecap_set_late_probe_barriers_for_test(
    void* pre_reg_reached, void* pre_reg_hold, void* in_bind_com_reached, void* in_bind_com_hold)
{
    uecap::EarlyObserver::Instance().SetTestLateProbeBarriers(
        static_cast<HANDLE>(pre_reg_reached),
        static_cast<HANDLE>(pre_reg_hold),
        static_cast<HANDLE>(in_bind_com_reached),
        static_cast<HANDLE>(in_bind_com_hold));
}

UECAP_API int uecap_run_late_probe_for_test(int mark_audio_unproven, uint32_t timeout_ms) {
    std::string diag;
    return uecap::EarlyObserver::Instance().RunIsolatedLateAttachFallback(
        &uecap::CaptureManager::Instance(),
        mark_audio_unproven != 0,
        diag,
        timeout_ms > 0 ? timeout_ms : 15000u) ? 1 : 0;
}

UECAP_API void uecap_set_shutdown_probe_drain_timeout_ms_for_test(uint32_t timeout_ms) {
    uecap::CaptureManager::Instance().SetTestShutdownProbeDrainTimeoutMs(timeout_ms);
}

UECAP_API void uecap_set_post_init_late_fallback_delay_ms_for_test(uint32_t delay_ms) {
    uecap::CaptureManager::Instance().SetTestPostInitLateFallbackDelayMs(delay_ms);
}

UECAP_API int uecap_initialize_early_for_test(const wchar_t* mod_root_dir) {
    return uecap::CaptureManager::Instance().InitializeEarlyFromMod(mod_root_dir, false) ? 1 : 0;
}

UECAP_API void uecap_notify_unreal_init_for_test(void) {
    uecap::CaptureManager::Instance().OnUe4ssUnrealInit();
}

UECAP_API void uecap_set_start_audio_barriers_for_test(void* entered_evt, void* hold_evt) {
    uecap::CaptureManager::Instance().SetTestStartAudioBarriers(entered_evt, hold_evt);
}

UECAP_API int uecap_wait_worker_idle_hook_sweep_for_test(uint32_t timeout_ms) {
    return uecap::CaptureManager::Instance().WaitWorkerIdleHookSweepForTest(timeout_ms) ? 1 : 0;
}

UECAP_API void uecap_arm_transient_detour_fault_once_for_test(void) {
    uecap::hook::SetTestFaultInjection(nullptr, nullptr, true);
}

UECAP_API void uecap_set_d3d12_slot0_hold_for_test(void* entered_evt, void* hold_evt) {
    uecap::EarlyObserver::Instance().SetTestD3d12Slot0HoldBarriers(
        static_cast<HANDLE>(entered_evt),
        static_cast<HANDLE>(hold_evt));
}

UECAP_API int uecap_query_d3d12_export_slots_for_test(
    uint32_t* out_count, int* out_slot0_retired, int* out_slot1_installed, void** out_orig0, void** out_orig1)
{
    uint32_t cnt = 0;
    bool s0Ret = false, s1Inst = false;
    void* o0 = nullptr;
    void* o1 = nullptr;
    uecap::EarlyObserver::Instance().QueryD3d12CreateSlotTestInfo(cnt, s0Ret, s1Inst, o0, o1);
    if (out_count)           *out_count           = cnt;
    if (out_slot0_retired)   *out_slot0_retired   = s0Ret ? 1 : 0;
    if (out_slot1_installed) *out_slot1_installed = s1Inst ? 1 : 0;
    if (out_orig0)           *out_orig0           = o0;
    if (out_orig1)           *out_orig1           = o1;
    return 1;
}

UECAP_API long uecap_invoke_d3d12_create_slot0_for_test(void* adapter, uint32_t min_fl, const void* riid, void** pp_device) {
    if (!riid) return static_cast<long>(E_POINTER);
    return static_cast<long>(uecap::EarlyObserver::Instance().InvokeD3d12CreateSlot0ForTest(
        static_cast<IUnknown*>(adapter),
        static_cast<D3D_FEATURE_LEVEL>(min_fl),
        *static_cast<const IID*>(riid),
        pp_device));
}

UECAP_API void uecap_set_short_circuit_excluded_audio_async_for_test(int enable) {
    uecap::EarlyObserver::Instance().SetTestShortCircuitExcludedAudioAsync(enable != 0);
}

UECAP_API uint32_t uecap_get_excluded_audio_async_count_for_test(void) {
    return uecap::EarlyObserver::Instance().GetExcludedAudioAsyncCount();
}

UECAP_API void uecap_set_test_activate_audio_async_backend_for_test(void* fn) {
    uecap::EarlyObserver::Instance().SetTestActivateAudioAsyncBackend(fn);
}

UECAP_API void uecap_bind_mmdevice_enumerator_for_test(void* enumerator) {
    uecap::EarlyObserver::Instance().BindMMDeviceEnumeratorVtable(
        static_cast<IMMDeviceEnumerator*>(enumerator));
}

UECAP_API void uecap_bind_audio_client_for_test(void* audio_client) {
    uecap::EarlyObserver::Instance().BindAudioClientVtable(
        static_cast<IAudioClient*>(audio_client));
}

UECAP_API void uecap_set_observed_session_mute_for_test(int muted) {
    uecap::DeterministicAudioManager::Instance().SetTestObservedSessionMute(muted != 0);
}

UECAP_API void uecap_set_one_frame_lag_verified_for_test(int verified) {
    uecap::CaptureManager::Instance().SetTestOneFrameThreadLagVerified(verified != 0);
}

UECAP_API void uecap_set_system_memory_override_for_test(int enabled, uint64_t avail_phys_bytes, uint64_t avail_commit_bytes) {
    uecap::SetTestSystemMemoryOverride(enabled != 0, avail_phys_bytes, avail_commit_bytes);
}

UECAP_API uint32_t uecap_get_quarantined_audio_provider_count_for_test(void) {
    return uecap::DeterministicAudioManager::Instance().GetQuarantinedProviderCount();
}

// Pure-C POD Audio Provider ABI (Groups 1-3 exports)
UECAP_API int32_t uecap_audio_register_provider(
    const uecap_audio_provider_desc_t* desc, uint64_t* out_provider_id)
{
    return uecap::DeterministicAudioManager::Instance().RegisterProvider(desc, out_provider_id);
}

UECAP_API int32_t uecap_audio_unregister_provider(uint64_t provider_id, uint32_t drain_timeout_ms) {
    return uecap::DeterministicAudioManager::Instance().UnregisterProvider(provider_id, drain_timeout_ms);
}

UECAP_API int32_t uecap_audio_open_stream(
    uint64_t provider_id, uint64_t session_id, const uecap_audio_stream_format_t* fmt, uint64_t* out_stream_handle)
{
    return uecap::DeterministicAudioManager::Instance().OpenProviderStream(provider_id, session_id, fmt, out_stream_handle);
}

UECAP_API int32_t uecap_audio_close_stream(uint64_t provider_id, uint64_t session_id, uint64_t stream_handle) {
    return uecap::DeterministicAudioManager::Instance().CloseProviderStream(provider_id, session_id, stream_handle);
}

UECAP_API int32_t uecap_audio_bind_step_frame(
    uint64_t provider_id, uint64_t session_id, uint64_t step_index, uint64_t source_tick_or_present_seq, uint64_t frame_bind_token)
{
    return uecap::DeterministicAudioManager::Instance().BindProviderStepFrame(
        provider_id, session_id, step_index, source_tick_or_present_seq, frame_bind_token);
}

UECAP_API int32_t uecap_audio_submit_pcm(uint64_t provider_id, const uecap_audio_pcm_packet_t* pkt) {
    return uecap::DeterministicAudioManager::Instance().SubmitProviderPcm(provider_id, pkt);
}

} // extern "C"

BOOL APIENTRY DllMain(HMODULE /*hModule*/, DWORD reason, LPVOID lpReserved) {
    // Strictly minimal DllMain (zero COM, zero LoadLibrary, zero device creation under Loader Lock!).
    if (reason == DLL_PROCESS_DETACH && lpReserved != nullptr) {
        return TRUE;
    }
    return TRUE;
}

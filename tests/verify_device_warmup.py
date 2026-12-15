"""Targeted Windows DXGI regressions. No game window, input, output movie or encode."""
import ctypes as c
from ctypes import byref, c_void_p as ptr, c_uint as u
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import threading
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "host"))
from uecap_agent import pipe_rpc

DLL = str(ROOT / "Mods/UECapture/dlls/main.dll")
MOCK = str(ROOT / "build/bin/mock_ue4ss_exp.dll")
PIPE = rf"\\.\pipe\ue4ss_capture_{os.getpid()}"
clock = time.perf_counter


def guid(s):
    return c.create_string_buffer(uuid.UUID(s).bytes_le)


def method(obj, slot, *args, result=c.c_long):
    table = c.cast(obj, c.POINTER(c.POINTER(ptr)))[0]
    return c.WINFUNCTYPE(result, ptr, *args)(table[slot])


def check(hr):
    if hr < 0:
        raise OSError(f"HRESULT 0x{hr & 0xffffffff:08x}")


def release(obj):
    if obj.value:
        method(obj, 2, result=u)(obj)


def rpc(op, **fields):
    return pipe_rpc(PIPE, dict(op=op, **fields), timeout_s=10)


def start(**opts):
    req = dict(output_path=str(ROOT / "build" / f"{uuid.uuid4().hex}.mp4"),
               output_width=3840, output_height=2160, downscale_factor=1,
               encoder="auto", codec="av1", allow_10bit=True, zero_copy=False,
               pacing="every_present", trigger_on_motion=True, skip_initial_frames=10000,
               source_color_space="bt709", window_mode="keep")
    req.update(opts)
    return rpc("start", **req)


def timed(f):
    begin = clock()
    answer = f()
    return (clock() - begin) * 1000, answer


def run(kind):
    mock = mod = dll = None
    rhi = 11 if kind.endswith("11") else 12
    dx = c.WinDLL("dxgi")
    d3d = c.WinDLL(f"d3d{rhi}")
    fac, dev, queue, primary, secondary = (ptr() for _ in range(5))

    def initialize():
        assert dll.uecap_initialize(str(ROOT)) == 1

    def create(sc, w, h):
        desc = (u * 12)(w, h, 24, 0, 1, 0, 32, 3, 0, 3, 3, 0)
        check(method(fac, 24, ptr, ptr, ptr, ptr)(
            fac, queue if rhi == 12 else dev, desc, None, byref(sc)))

    def resize():
        sc3 = ptr()
        check(method(primary, 0, ptr, ptr)(
            primary, guid("94d99bdb-f1f8-4ab0-b236-7da0170edab1"), byref(sc3)))
        try:
            check(method(sc3, 39, u, u, u, u, u, ptr, ptr)(
                sc3, 3, 3840, 2160, 24, 0, (u * 3)(1, 1, 1), (ptr * 3)(*[queue.value] * 3)))
        finally:
            release(sc3)

    def mount():
        p = mock.Mock_LoadAndStartMod(DLL)
        assert p
        mock.Mock_FireUnrealInit(p)
        return p

    def drain():
        for _ in range(20):
            check(present(primary, 0, 0))
            time.sleep(.006)
        result = rpc("stop", timeout_ms=5000)
        assert result["stop_reason"] == "zero_frames_captured" and result["host_restored"], result
        assert result["harvested_frames"] == result["submitted_frames"] > 0
        assert not result["encoded_frames"] and not result["active_encoder"]
        print("harvested", result["harvested_frames"], "semiplanar", result["gpu_semiplanar_used"])

    try:
        if kind in ("reload", "r3_guard"):
            mock = c.WinDLL(MOCK)
            mock.Mock_LoadAndStartMod.restype = ptr
            mock.Mock_FireUnrealInit.argtypes = mock.Mock_UninstallMod.argtypes = [ptr]
            mock.Mock_ResetState()
            mod = mount()
            mock.Mock_PumpEngineTick(c.c_float(1 / 60))
        if not kind.startswith("baseline"):
            dll = c.WinDLL(DLL)
            if kind == "reinit":
                initialize()
            elif not mock:
                assert dll.uecap_initialize_early_for_test(str(ROOT))
        check(dx.CreateDXGIFactory1(guid("50c83a1c-e072-4c48-87b0-3630fa36a6d0"), byref(fac)))
        if rhi == 12:
            check(d3d.D3D12CreateDevice(None, 0xb000, guid("189819f1-1db6-4b57-be54-1821339b85f7"), byref(dev)))
            check(method(dev, 8, ptr, ptr, ptr)(
                dev, (u * 4)(), guid("0ec870a6-5d7e-4c22-8cfc-5baae07616ed"), byref(queue)))
        else:
            check(d3d.D3D11CreateDevice(None, 1, None, 0, None, 0, 7, byref(dev), None, byref(queue)))
        create(primary, 3840, 2160)
        present = method(primary, 8, u, u)
        for _ in range(20):
            check(present(primary, 0, 0))
        if dll:
            s = rpc("status")
            assert s["capture_ready"] and s["swapchain_width"] == 3840 and s["rhi"] == f"D3D{rhi}", s
            print(s["gpu_name"], s["queue_proof_mode"], s["occluded_presents"])

        if kind.startswith(("dual", "baseline")):
            create(secondary, 1280, 720)
            other = method(secondary, 8, u, u)
            for alt in [False, True, True, False]:
                samples = []
                for i in range(340):
                    t = clock()
                    check(present(primary, 0, 0))
                    check(other(secondary, 0, 0) if alt else present(primary, 0, 0))
                    if i >= 20:
                        samples.append((clock() - t) * 500000)
                print("dual" if alt else "single", "mean/median us",
                      round(statistics.mean(samples), 2), round(statistics.median(samples), 2))
            if dll:
                assert rpc("status")["total_presents"] == 2740
                assert start()["ok"]
                check(present(primary, 0, 0))
                check(other(secondary, 0, 0))
                assert rpc("status")["swapchain_width"] == 3840
                drain()
        elif kind == "status":
            buf = c.create_string_buffer(65536)

            def direct():
                dll.uecap_command_json(b'{"op":"status"}', buf, len(buf))

            for _ in range(3):
                time.sleep(.55)
                cold, _ = timed(direct)
                hits = [timed(direct)[0] for _ in range(160)]
                assert json.loads(buf.value)["gpu_capabilities"]["vram_budget_mib"]
                print("refresh / median cached us", round(cold * 1000, 2), round(statistics.median(hits) * 1000, 2))
        elif kind == "reinit":
            dll.uecap_shutdown()
            initialize()
            assert not rpc("status")["capture_ready"]
            resize()
            for _ in range(10):
                check(present(primary, 0, 0))
            assert rpc("status")["capture_ready"]
            dt, result = timed(start)
            assert result["ok"], result
            first, hr = timed(lambda: present(primary, 0, 0))
            check(hr)
            print("start / first present ms", round(dt, 3), round(first, 3), rpc("status")["present_hook_cost_us"])
            assert first < 250, "cold initialization on first Present"
            drain()
        elif kind == "r3_guard":
            # Deterministic R3-1 (pre-warmup static rejection) & R3-3 (sealed capture_ready=false) checks.
            for label, opts, needle in [
                ("fg_bool", {"disable_frame_gen": True, "cvars": {"r.Streamline.DLSSG.Enable": 1}},
                 "conflicting_frame_gen_cvar:r.Streamline.DLSSG.Enable"),
                ("fg_prof", {"profile": "agent_fast", "cvars": {"r.NGX.DLSSG.Enable": 1}},
                 "conflicting_frame_gen_cvar:r.NGX.DLSSG.Enable"),
                ("det_sr", {"_det_audio": True, "super_realtime": "on"},
                 "deterministic_audio_conflicts_with_super_realtime_dilation"),
            ]:
                ms, res = timed(lambda o=opts: start(engine_capture_options=o))
                print("r3_guard reject", label, round(ms, 3), "ms", res.get("error"))
                assert not res.get("ok") and res.get("error") == needle and ms < 200, (label, ms, res)
            idle_st = rpc("status")
            assert idle_st["state"] == "idle" and idle_st["capture_ready"] and idle_st["observer_stage"] == "capture_ready", idle_st
            mock.Mock_UninstallMod(mod)
            mod = None
            un_st = rpc("status")
            print("r3_guard after_uninstall", {k: un_st.get(k) for k in ("state", "service_ok", "capture_ready", "observer_stage")})
            assert not un_st["capture_ready"] and un_st["observer_stage"] != "capture_ready" and un_st["service_ok"], un_st
            rej_ms, rej = timed(lambda: start(request_id="sealed_idle"))
            print("r3_guard sealed_start", round(rej_ms, 3), "ms", rej)
            assert not rej.get("ok"), rej
            mod = mount()
            mock.Mock_PumpEngineTick(c.c_float(1 / 60))
            re_st = rpc("status")
            print("r3_guard after_remount", {k: re_st.get(k) for k in ("state", "service_ok", "capture_ready", "observer_stage")})
            assert re_st["capture_ready"] and re_st["observer_stage"] == "capture_ready", re_st
            dll.uecap_shutdown()
            buf = c.create_string_buffer(65536)
            dll.uecap_command_json(b'{"op":"status"}', buf, len(buf))
            sh_st = json.loads(buf.value)
            print("r3_guard after_shutdown", {k: sh_st.get(k) for k in ("service_ok", "capture_ready", "observer_stage")})
            assert not sh_st["capture_ready"] and sh_st["observer_stage"] != "capture_ready", sh_st
            dll = None
            mod = None
        else:
            if kind == "resize":
                print("idle resize ms", round(timed(resize)[0], 3))
                check(present(primary, 0, 0))
                bad, result = timed(lambda: start(output_width=10000))
                print("invalid start ms", round(bad, 3), result)
                assert "8K" in result["error"] and bad < 200
                assert not start(camera_ctl={"mode": "invalid"})["ok"]
                fg_ms, fg_res = timed(lambda: start(engine_capture_options={"disable_frame_gen": True, "cvars": {"r.Streamline.DLSSG.Enable": 1}}))
                print("invalid fg start ms", round(fg_ms, 3), fg_res)
                assert "conflicting_frame_gen_cvar" in fg_res.get("error", "") and fg_ms < 200
                prof_ms, prof_res = timed(lambda: start(engine_capture_options={"profile": "agent_fast", "cvars": {"r.NGX.DLSSG.Enable": 1}}))
                assert "conflicting_frame_gen_cvar" in prof_res.get("error", "") and prof_ms < 200
            if kind == "reload":
                fg_ms, fg_res = timed(lambda: start(engine_capture_options={"disable_frame_gen": True, "cvars": {"r.Streamline.DLSSG.Enable": 1}}))
                assert "conflicting_frame_gen_cvar" in fg_res.get("error", "") and fg_ms < 200, (fg_ms, fg_res)
            result = []
            worker = threading.Thread(target=lambda: result.append(timed(lambda: start(request_id="pending"))))
            worker.start()
            try:
                time.sleep(.05)
                assert worker.is_alive(), "driver cache hit, no overlap to test"
                if kind == "reload":
                    mock.Mock_UninstallMod(mod)
                    mod = None
                    buf = c.create_string_buffer(65536)
                    dll.uecap_command_json(b'{"op":"status"}', buf, len(buf))
                    un_st = json.loads(buf.value)
                    assert not un_st["capture_ready"] and un_st["observer_stage"] != "capture_ready", un_st
                    mod = mount()
                    mock.Mock_PumpEngineTick(c.c_float(1 / 60))
                elif kind == "resize":
                    dt, _ = timed(resize)
                    print("overlapping resize ms", round(dt, 3))
                    assert dt < 250
                elif kind == "shutdown":
                    dll.uecap_shutdown()
            finally:
                worker.join()
            dt, response = result[0]
            print("pending start ms", round(dt, 3), response)
            if kind == "reload":
                assert response.get("error") == "lifecycle_changed" and rpc("status")["session_id"] == 0
                assert start(request_id="retry")["ok"]
                drain()
            elif kind == "shutdown":
                assert response.get("error") in ("lifecycle_changed", "capture is shutting down")
            else:
                assert response["ok"]
                assert start(request_id="pending")["session_id"] == response["session_id"]
                drain()
    finally:
        if mod:
            mock.Mock_UninstallMod(mod)
        if dll:
            dll.uecap_shutdown()
        for obj in [secondary, primary, queue, dev, fac]:
            release(obj)


if __name__ == "__main__":
    if len(sys.argv) == 2:
        run(sys.argv[1])
    else:
        for case in ("reload", "reinit", "resize", "shutdown", "baseline12", "dual12", "baseline11", "dual11", "status", "r3_guard"):
            print("==", case, flush=True)
            child = subprocess.run([sys.executable, "-B", "-X", "utf8", __file__, case],
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                   encoding="utf-8", creationflags=subprocess.CREATE_NO_WINDOW)
            print(child.stdout, end="", flush=True)
            child.check_returncode()

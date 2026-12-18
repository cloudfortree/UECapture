"""Exercise connected pipe deadlines and WASAPI hardware timestamps on Windows."""
import contextlib
import ctypes
from ctypes import wintypes
import io
import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import threading
import time
import uuid
import wave
import winsound

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import uecap_agent as host


def blocked_rpc(size):
    pipe = rf"\\.\pipe\uecap_bench_{uuid.uuid4().hex}"
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateNamedPipeW.restype = wintypes.HANDLE
    handle = wintypes.HANDLE(k32.CreateNamedPipeW(pipe, 3, 6, 1, 1024, 1024, 0, None))
    assert handle.value != host.INVALID_HANDLE_VALUE
    connected, release = threading.Event(), threading.Event()

    def server():
        if k32.ConnectNamedPipe(handle, None) or ctypes.get_last_error() == 535:
            connected.set()
            release.wait(4)
        k32.DisconnectNamedPipe(handle)
        k32.CloseHandle(handle)

    thread = threading.Thread(target=server)
    thread.start()
    start = time.monotonic()
    try:
        host.pipe_rpc(pipe, {"payload": "x" * size}, timeout_s=.2)
        raise AssertionError("wedged server returned a reply")
    except host.CaptureError as exc:
        elapsed = time.monotonic() - start
        assert connected.is_set() and "deadline expired" in str(exc) and .15 <= elapsed < 1.0, (elapsed, exc)
        assert getattr(exc, "rpc_sent", None) is True, (exc, getattr(exc, "rpc_sent", None))
        return round(elapsed * 1000, 1)
    finally:
        release.set()
        thread.join()


def process_tree():
    code = ("import subprocess,sys,time; p=subprocess.Popen([sys.executable,'-c','import time;time.sleep(30)'],creationflags=subprocess.CREATE_NO_WINDOW);"
            "print(p.pid,flush=True);sys.stdin.readline();p.terminate();p.wait()")
    with subprocess.Popen([sys.executable, "-c", code], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, creationflags=subprocess.CREATE_NO_WINDOW) as root:
        child = int(root.stdout.readline())
        try:
            discovered = set(host._process_tree(root.pid))
            # CREATE_NO_WINDOW may also create conhost.exe descendants. Check every
            # returned PID against an independent OS parent snapshot while the tree is alive.
            snapshot = json.loads(subprocess.check_output(["powershell", "-NoProfile", "-NonInteractive", "-Command",
                "Get-CimInstance Win32_Process | Select-Object ProcessId,ParentProcessId,Name | ConvertTo-Json -Compress"],
                creationflags=subprocess.CREATE_NO_WINDOW, timeout=12))
            parents = {p["ProcessId"]: p for p in snapshot}
            assert {root.pid, child} <= discovered, (root.pid, child, discovered)
            for pid in discovered:
                chain = set()
                while pid != root.pid:
                    assert pid in parents and pid not in chain, (pid, discovered, chain)
                    chain.add(pid)
                    pid = parents[pid]["ParentProcessId"]
            assert os.getpid() not in host._process_tree(child)
            return [parents[pid]["Name"] for pid in sorted(discovered) if pid in parents]
        finally:
            root.stdin.write("\n")
            root.stdin.flush()


def check_audio(out):
    root = Path(__file__).resolve().parents[1]
    dll = ctypes.WinDLL(str(root / "Mods/UECapture/dlls/main.dll"))
    dll.uecap_initialize.argtypes = [wintypes.LPCWSTR]
    assert dll.uecap_initialize(str(out))
    pipe = rf"\\.\pipe\ue4ss_capture_{os.getpid()}"
    destination = out / "nested" / "process_audio.wav"
    stimulus = out / "silent_stimulus.wav"
    has_wave_out = ctypes.windll.winmm.waveOutGetNumDevs() > 0
    try:
        if not has_wave_out:
            # Headless CI runners (e.g. GitHub windows-2022) expose zero physical/virtual audio render endpoints;
            # match verify_deterministic_audio_cpp Case 5A by skipping hardware PlaySound loopback while still
            # exercising the live Named Pipe session ownership & stop-guard contract against main.dll.
            stats = {
                "ok": True,
                "skipped_headless_no_audio_endpoint": True,
                "wave_out_devices": 0,
            }
        else:
            with wave.open(str(stimulus), "wb") as wav:
                wav.setparams((2, 2, 48000, 48000, "NONE", "PCM"))
                tone_frames = [int(260 * math.sin(2.0 * math.pi * 1000.0 * i / 48000.0)) for i in range(48000)]
                wav.writeframes(b"".join(struct.pack("<hh", s, s) for s in tone_frames))
            winsound.PlaySound(str(stimulus), winsound.SND_FILENAME | winsound.SND_ASYNC | winsound.SND_LOOP)
            time.sleep(.25)
            start = host.pipe_rpc(pipe, {"op": "audio_start", "output_path": str(destination), "target_pid": os.getpid(), "duration_sec": 0})
            assert start["ok"], start
            time.sleep(.5)
            stats = host.pipe_rpc(pipe, {"op": "audio_stop"})
            assert stats["ok"] and stats["frames_written"] > 0 and destination.is_file(), stats
            assert 0 < stats["first_packet_qpc_us"] == stats["start_qpc_us"] < stats["end_qpc_us"], stats
            # Verify the 80-byte RIFF+JUNK (RF64-ready) WAV header probes cleanly with exact sample count!
            ffprobe = host._find_ffmpeg_tool("ffprobe.exe")
            if ffprobe:
                wav_probe = json.loads(subprocess.check_output([
                    ffprobe, "-v", "error", "-select_streams", "a:0",
                    "-show_entries", "stream=sample_rate,duration_ts", "-of", "json", str(destination),
                ], timeout=15, creationflags=subprocess.CREATE_NO_WINDOW))
                wst = (wav_probe.get("streams") or [{}])[0]
                assert int(wst.get("sample_rate") or 0) == 48000 and int(wst.get("duration_ts") or 0) == int(stats["frames_written"]), (wst, stats)
                stats["wav_header_verified"] = True
            # `UC-1`: In-process WASAPI Process-Tree Loopback (`target_pid == os.getpid()`) MUST capture real non-silent
            # waveform samples rather than dropping packets with `devicePosition == 0` and padding `-120 dB` silence!
            assert stats["peak_db"] > -52.0 and stats["first_nonzero_qpc_us"] >= stats["start_qpc_us"], stats

            # Verify WAV write/flush failure (`LockFileEx` byte-range lock) sets `audio_stop.ok == False`!
            bad_wav = out / "nested" / "locked_audio.wav"
            start2 = host.pipe_rpc(pipe, {"op": "audio_start", "output_path": str(bad_wav), "target_pid": os.getpid()})
            assert start2["ok"], start2
            k32 = ctypes.WinDLL("kernel32", use_last_error=True)
            k32.CreateFileW.restype = wintypes.HANDLE
            lock_h = wintypes.HANDLE(k32.CreateFileW(str(bad_wav), 0x80000000 | 0x40000000, 1 | 2, None, 3, 0x80, None))
            assert lock_h.value != host.INVALID_HANDLE_VALUE
            try:
                class OVERLAPPED(ctypes.Structure):
                    _fields_ = [("Internal", ctypes.c_void_p), ("InternalHigh", ctypes.c_void_p),
                                ("Offset", wintypes.DWORD), ("OffsetHigh", wintypes.DWORD), ("hEvent", wintypes.HANDLE)]
                ov = OVERLAPPED()
                assert k32.LockFileEx(lock_h, 2 | 1, 0, 0xFFFFFFFF, 0, ctypes.byref(ov))
                time.sleep(.15)
                bad_stats = host.pipe_rpc(pipe, {"op": "audio_stop"})
                assert not bad_stats["ok"] and "WAV" in bad_stats.get("last_error", ""), bad_stats
                stats["write_fault_rejected"] = True
            finally:
                k32.CloseHandle(lock_h)

            # F-P1-02: failed video-only `start` rollback MUST NOT stop an active independent `audio_start`,
            # while a failed video `start` that owns a `mux` temp WAV MUST remove its temp WAV.
            indep_wav = out / "nested" / "indep_survives_video_fail.wav"
            st_ind = host.pipe_rpc(pipe, {"op": "audio_start", "output_path": str(indep_wav), "target_pid": os.getpid(), "duration_sec": 0})
            assert st_ind.get("ok"), st_ind
            time.sleep(.2)
            mid_ind = host.pipe_rpc(pipe, {"op": "audio_status"})
            assert mid_ind.get("active") is True, mid_ind
            f_before = int(mid_ind.get("frames_written") or 0)
            bad_vid = out / "nested" / "fail_m9_video.mp4"
            bad_sr = host.pipe_rpc(pipe, {"op": "start", "output_path": str(bad_vid), "monitor": "m99", "source_size": "1280x720"})
            assert bad_sr.get("ok") is False, bad_sr
            time.sleep(.25)
            after_ind = host.pipe_rpc(pipe, {"op": "audio_status"})
            assert after_ind.get("active") is True and int(after_ind.get("frames_written") or 0) >= f_before, (mid_ind, after_ind)
            stop_ind = host.pipe_rpc(pipe, {"op": "audio_stop"})
            assert stop_ind.get("ok") is True and int(stop_ind.get("frames_written") or 0) > f_before and indep_wav.is_file(), (f_before, stop_ind)
            mux_vid = out / "nested" / "fail_m9_mux.mp4"
            mux_wav = Path(str(mux_vid) + ".proc_audio.wav")
            mux_sr = host.pipe_rpc(pipe, {
                "op": "start", "output_path": str(mux_vid), "monitor": "m99", "source_size": "1280x720",
                "pacing": "realtime", "capture_audio": True, "audio_mode": "realtime",
                "audio_delivery": "mux", "allow_unverified_audio_mux": True,
            })
            assert mux_sr.get("ok") is False and not mux_wav.exists(), (mux_sr, mux_wav.exists())
            stats["fp1_02_audio_ownership_verified"] = True
        stats["start_ownership_guard"] = check_native_start_ownership_and_stop_guard(out, pipe)
        return stats
    finally:
        if has_wave_out:
            winsound.PlaySound(None, 0)
        dll.uecap_shutdown()


def check_native_start_ownership_and_stop_guard(out: Path, pipe: str) -> dict:
    """Verify real main.dll request_id status echo, active-session isolation, and atomic owner-guarded stop."""
    assert host._default_rpc_timeout_s({"op": "start"}) >= 60.0
    assert host._default_rpc_timeout_s({"op": "start", "engine_ack_timeout_ms": 30000}) >= 75.0
    assert host._default_start_reconcile_timeout_s({"op": "start"}) >= 60.0
    assert host._default_start_reconcile_timeout_s({"op": "start", "engine_ack_timeout_ms": 30000}) >= 75.0
    assert host._default_rpc_timeout_s({"op": "audio_start"}) == 30.0
    assert host._default_rpc_timeout_s({"op": "stop", "timeout_ms": 30000}) >= 55.0

    unused_pipe = rf"\\.\pipe\uecap_nonexistent_{uuid.uuid4().hex}"
    try:
        host.pipe_rpc(unused_pipe, {"op": "start"}, timeout_s=0.05)
        raise AssertionError("nonexistent pipe unexpectedly succeeded")
    except host.CaptureError as exc:
        assert getattr(exc, "rpc_sent", None) is False, (exc, getattr(exc, "rpc_sent", None))

    req_a = f"req_a_{uuid.uuid4().hex}"
    req_b = f"req_b_{uuid.uuid4().hex}"
    req_c = f"req_c_{uuid.uuid4().hex}"
    out_a = out / "nested" / "native_owner_a.mp4"
    out_b = out / "nested" / "native_owner_b.mp4"
    out_c = out / "nested" / "native_owner_c.mp4"

    start_a = host.pipe_rpc(pipe, {"op": "start", "request_id": req_a, "output_path": str(out_a), "duration_sec": 30.0})
    assert start_a.get("ok") is True and start_a.get("request_id") == req_a, start_a
    sid_a = int(start_a["session_id"])

    try:
        # 1. `status` echoes active session's `request_id`, and active duplicate `request_id` remains idempotent
        st_a = host.pipe_rpc(pipe, {"op": "status"})
        assert st_a.get("recording") is True and st_a.get("session_id") == sid_a and st_a.get("request_id") == req_a, st_a
        dup_a = host.pipe_rpc(pipe, {"op": "start", "request_id": req_a, "output_path": str(out_a), "duration_sec": 30.0})
        assert dup_a == start_a, (dup_a, start_a)

        # 2. Competing `start` is rejected WITHOUT overwriting active session's `request_id`
        start_b = host.pipe_rpc(pipe, {"op": "start", "request_id": req_b, "output_path": str(out_b), "duration_sec": 30.0})
        assert start_b.get("ok") is False and "still active" in str(start_b.get("error", "")).lower(), start_b
        st_after_b = host.pipe_rpc(pipe, {"op": "status"})
        assert st_after_b.get("recording") is True and st_after_b.get("session_id") == sid_a and st_after_b.get("request_id") == req_a, st_after_b

        # 3. Owner-mismatched / zero / invalid `stop` constraints MUST NOT stop active Session A (fail-closed!)
        for bad_stop_payload in (
            {"op": "stop", "timeout_ms": 5000, "expected_request_id": req_b},
            {"op": "stop", "timeout_ms": 5000, "expected_request_id": req_a, "expected_session_id": sid_a + 999},
            {"op": "stop", "timeout_ms": 5000, "expected_session_id": 0},
            {"op": "stop", "timeout_ms": 5000, "session_id": 0},
            {"op": "stop", "timeout_ms": 5000, "expected_session_id": -1},
            {"op": "stop", "timeout_ms": 5000, "expected_session_id": 1.5},
            {"op": "stop", "timeout_ms": 5000, "expected_session_id": "1"},
            {"op": "stop", "timeout_ms": 5000, "expected_request_id": ""},
            {"op": "stop", "timeout_ms": 5000, "expected_request_id": None},
            {"op": "stop", "timeout_ms": 5000, "expected_request_id": req_a, "request_id": req_b},
            {"op": "stop", "timeout_ms": 5000, "expected_session_id": sid_a, "session_id": 0},
        ):
            bad_res = host.pipe_rpc(pipe, bad_stop_payload)
            assert bad_res.get("ok") is False and bad_res.get("owner_mismatch") is True and bad_res.get("recording") is True, (
                bad_stop_payload,
                bad_res,
            )
            assert bad_res.get("session_id") == sid_a and bad_res.get("request_id") == req_a, (bad_stop_payload, bad_res)
        st_still_a = host.pipe_rpc(pipe, {"op": "status"})
        assert st_still_a.get("recording") is True and st_still_a.get("session_id") == sid_a and st_still_a.get("request_id") == req_a, st_still_a

        # 4. Owner-matched `stop` stops Session A cleanly
        stop_a = host.pipe_rpc(
            pipe, {"op": "stop", "timeout_ms": 5000, "expected_request_id": req_a, "expected_session_id": sid_a}
        )
        assert stop_a.get("recording") is False and not stop_a.get("owner_mismatch"), stop_a
        assert stop_a.get("session_id") == sid_a and stop_a.get("request_id") == req_a, stop_a

        # 5. Next `start` using `client_request_id` alias succeeds immediately and owner-matched stop cleans it up
        start_c = host.pipe_rpc(pipe, {"op": "start", "client_request_id": req_c, "output_path": str(out_c), "duration_sec": 30.0})
        assert start_c.get("ok") is True and start_c.get("request_id") == req_c and int(start_c["session_id"]) > sid_a, start_c
        st_c = host.pipe_rpc(pipe, {"op": "status"})
        assert st_c.get("recording") is True and st_c.get("request_id") == req_c, st_c
        stop_c = host.pipe_rpc(pipe, {"op": "stop", "timeout_ms": 5000, "client_request_id": req_c})
        assert stop_c.get("recording") is False and stop_c.get("request_id") == req_c, stop_c
    finally:
        # Ensure clean idle state even on assertion failure
        try:
            host.pipe_rpc(pipe, {"op": "stop", "timeout_ms": 3000}, timeout_s=8.0)
        except Exception:
            pass
        for p in (out_a, out_b, out_c):
            p.unlink(missing_ok=True)

    return {
        "start_rpc_default_s": host._default_rpc_timeout_s({"op": "start"}),
        "audio_start_rpc_default_s": host._default_rpc_timeout_s({"op": "audio_start"}),
        "status_echoes_request_id": True,
        "competing_start_preserves_owner": True,
        "owner_mismatch_stop_blocked": True,
        "zero_and_invalid_owner_stop_blocked": True,
        "owner_matched_stop_ok": True,
        "client_request_id_alias_ok": True,
    }


def check_host_long_probe_and_stop_budget(out):
    ffmpeg = host._find_ffmpeg_tool("ffmpeg.exe")
    ffprobe = host._find_ffmpeg_tool("ffprobe.exe")
    assert ffmpeg and ffprobe, "ffmpeg.exe and ffprobe.exe required for long-clip host probe verification"
    long_mp4 = out / "nested" / "host_long_120f.mp4"
    corrupt_mp4 = out / "nested" / "host_long_120f_corrupt_tail.mp4"
    lowfps_mp4 = out / "nested" / "host_lowfps_2fps_96f.mp4"
    lowfps_corrupt_mp4 = out / "nested" / "host_lowfps_2fps_96f_corrupt_tail.mp4"
    long_mp4.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=60",
            "-frames:v", "120", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-g", "30",
            "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(long_mp4),
        ],
        check=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    orig_check_output = subprocess.check_output
    saw_count_frames = False

    def spy_check_output(cmd, *args, **kwargs):
        nonlocal saw_count_frames
        if any(str(a) == "-count_frames" for a in cmd):
            saw_count_frames = True
        return orig_check_output(cmd, *args, **kwargs)

    subprocess.check_output = spy_check_output
    try:
        info = host.probe_video_file(str(long_mp4))
    finally:
        subprocess.check_output = orig_check_output

    assert not saw_count_frames, "probe_video_file invoked slow -count_frames on a >90-frame clip!"
    st0 = (info.get("streams") or [{}])[0]
    assert int(st0.get("nb_read_frames") or 0) == 120 and st0.get("frame_count_mode") == "packets_plus_final_gop_decode", st0
    ok_v, err_v = host._verify_completed_session(
        {
            "session_id": 7,
            "recording": False,
            "state": "completed",
            "ok": True,
            "encoded_frames": 120,
            "expected_frames": 120,
            "output_path": str(long_mp4),
            "ffprobe": info,
        },
        7,
        str(long_mp4),
    )
    assert ok_v and err_v == "", err_v
    sheet = host.generate_contact_sheet(str(long_mp4), probe_info=info)
    assert sheet and Path(sheet).is_file(), sheet

    # Corrupt ONLY the final packet (`pkt #119`) of the 120-frame MP4 and verify `probe_video_file` + `_verify_completed_session` REJECT it!
    pkts_120 = json.loads(
        subprocess.check_output(
            [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_packets", "-show_entries", "packet=pos,size", "-of", "json", str(long_mp4)],
            text=True, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW,
        )
    )["packets"]
    raw_120 = bytearray(long_mp4.read_bytes())
    p_pos, p_sz = int(pkts_120[-1]["pos"]), int(pkts_120[-1]["size"])
    raw_120[p_pos : p_pos + p_sz] = b"\x00" * p_sz
    corrupt_mp4.write_bytes(raw_120)
    bad_info = host.probe_video_file(str(corrupt_mp4))
    bad_st0 = (bad_info.get("streams") or [{}])[0]
    assert not bad_st0.get("nb_read_frames"), f"Corrupt final packet was falsely accepted: {bad_st0}"
    ok_bad, _ = host._verify_completed_session(
        {
            "session_id": 8,
            "recording": False,
            "state": "completed",
            "ok": True,
            "encoded_frames": 120,
            "expected_frames": 120,
            "output_path": str(corrupt_mp4),
            "ffprobe": bad_info,
        },
        8,
        str(corrupt_mp4),
    )
    assert not ok_bad, "Corrupt final packet session was falsely verified!"

    # Low-FPS (`2 fps`, `96` frames = `48.0s`, B-frames enabled) valid & corrupt-final-packet checks:
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=2",
            "-frames:v", "96", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-g", "15",
            "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(lowfps_mp4),
        ],
        check=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    low_info = host.probe_video_file(str(lowfps_mp4))
    low_st0 = (low_info.get("streams") or [{}])[0]
    assert int(low_st0.get("nb_read_frames") or 0) == 96 and low_st0.get("frame_count_mode") == "packets_plus_final_gop_decode", low_st0

    pkts_2f = json.loads(
        subprocess.check_output(
            [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_packets", "-show_entries", "packet=pos,size", "-of", "json", str(lowfps_mp4)],
            text=True, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW,
        )
    )["packets"]
    raw_2f = bytearray(lowfps_mp4.read_bytes())
    p2_pos, p2_sz = int(pkts_2f[-1]["pos"]), int(pkts_2f[-1]["size"])
    raw_2f[p2_pos : p2_pos + p2_sz] = b"\x00" * p2_sz
    lowfps_corrupt_mp4.write_bytes(raw_2f)
    low_bad_st0 = (host.probe_video_file(str(lowfps_corrupt_mp4)).get("streams") or [{}])[0]
    assert not low_bad_st0.get("nb_read_frames"), f"Corrupt 2fps final B-frame was falsely accepted: {low_bad_st0}"

    # Open-GOP (`CRA` / recovery-point leading RASL/MMCO B-pictures) valid & corrupt-final-packet checks across HEVC (2 fps, 96f) & H.264 (60 fps, 120f):
    open_hevc = out / "nested" / "host_open_gop_2fps_96f_hevc.mp4"
    open_hevc_bad = out / "nested" / "host_open_gop_2fps_96f_hevc_bad.mp4"
    open_h264 = out / "nested" / "host_open_gop_60fps_120f_h264.mp4"
    open_h264_bad = out / "nested" / "host_open_gop_60fps_120f_h264_bad.mp4"
    pir_92 = out / "nested" / "host_pir_60fps_92f_h264.mp4"
    pir_92_bad = out / "nested" / "host_pir_60fps_92f_h264_bad.mp4"
    pir_95 = out / "nested" / "host_pir_60fps_95f_h264.mp4"
    pir_95_bad = out / "nested" / "host_pir_60fps_95f_h264_bad.mp4"
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=2",
            "-frames:v", "96", "-c:v", "libx265", "-pix_fmt", "yuv420p",
            "-x265-params", "open-gop=1:keyint=16:min-keyint=16:bframes=4:scenecut=0",
            "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(open_hevc),
        ],
        check=True, timeout=45, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=60",
            "-frames:v", "120", "-c:v", "libx264", "-pix_fmt", "yuv420p",
            "-x264-params", "open-gop=1:keyint=30:min-keyint=30:bframes=4:scenecut=0",
            "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(open_h264),
        ],
        check=True, timeout=45, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    for pir_p, pir_n in ((pir_92, 92), (pir_95, 95)):
        subprocess.run(
            [
                ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=60",
                "-frames:v", str(pir_n), "-c:v", "libx264", "-pix_fmt", "yuv420p",
                "-x264-params", "intra-refresh=1:keyint=30:min-keyint=30:ref=3:bframes=0:scenecut=0",
                "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(pir_p),
            ],
            check=True, timeout=45, creationflags=subprocess.CREATE_NO_WINDOW,
        )
    for valid_p, bad_p, exp_n in (
        (open_hevc, open_hevc_bad, 96),
        (open_h264, open_h264_bad, 120),
        (pir_92, pir_92_bad, 92),
        (pir_95, pir_95_bad, 95),
    ):
        op_st0 = (host.probe_video_file(str(valid_p)).get("streams") or [{}])[0]
        assert int(op_st0.get("nb_read_frames") or 0) == exp_n and op_st0.get("frame_count_mode") == "packets_plus_final_gop_decode", (valid_p.name, op_st0)
        op_pkts = json.loads(
            subprocess.check_output(
                [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_packets", "-show_entries", "packet=pos,size", "-of", "json", str(valid_p)],
                text=True, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW,
            )
        )["packets"]
        op_raw = bytearray(valid_p.read_bytes())
        op_pos, op_sz = int(op_pkts[-1]["pos"]), int(op_pkts[-1]["size"])
        op_raw[op_pos : op_pos + op_sz] = b"\x00" * op_sz
        bad_p.write_bytes(op_raw)
        op_bad_st0 = (host.probe_video_file(str(bad_p)).get("streams") or [{}])[0]
        assert not op_bad_st0.get("nb_read_frames"), f"Corrupt Open-GOP/PIR {valid_p.name} was falsely accepted: {op_bad_st0}"

    # Verify CLI `stop` and `wait` recognize an already-muxed AAC audio track even after standalone WAV cleanup!
    muxed_mp4 = out / "nested" / "host_already_muxed.mp4"
    tmp_wav = out / "nested" / "host_already_muxed.wav"
    shutil.copyfile(long_mp4, muxed_mp4)
    with wave.open(str(tmp_wav), "wb") as wav:
        wav.setparams((1, 2, 48000, 0, "NONE", "not compressed"))
        wav.writeframes(b"\x00\x10" * 96000)
    assert host.mux_qpc_aligned_audio(
        str(muxed_mp4),
        {"ok": True, "active": False, "output_path": str(tmp_wav), "frames_written": 96000, "start_qpc_us": 1_000_000},
        1_000_000,
    ), "Initial mux for already-muxed CLI stop/wait test failed"
    tmp_wav.unlink()
    assert host._file_has_audio_stream(str(muxed_mp4)), "_file_has_audio_stream failed on muxed AAC MP4"

    completed_status = {
        "session_id": 99,
        "recording": False,
        "state": "completed",
        "ok": True,
        "encoded_frames": 120,
        "expected_frames": 120,
        "output_path": str(muxed_mp4),
        "session_audio": True,
        "pacing_mode": "realtime",
        "first_video_qpc_us": 1_000_000,
        "audio": {
            "ok": True,
            "active": False,
            "output_path": str(tmp_wav),
            "frames_written": 96000,
            "start_qpc_us": 1_000_000,
        },
    }
    orig_pipe_rpc = host.pipe_rpc
    host.pipe_rpc = lambda _pipe, _req, timeout_s=5.0: dict(completed_status)
    try:
        for cli_args in (
            ["--pipe", r"\\.\pipe\uecap_dummy_muxed", "stop"],
            ["--pipe", r"\\.\pipe\uecap_dummy_muxed", "wait", "--timeout", "5"],
        ):
            out_buf = io.StringIO()
            err_buf = io.StringIO()
            with contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
                rc = host.main(cli_args)
            assert rc == 0, (cli_args, rc, err_buf.getvalue())
            parsed = json.loads(out_buf.getvalue())
            assert parsed.get("audio_muxed") is True, (cli_args, parsed)
    finally:
        host.pipe_rpc = orig_pipe_rpc

    # Also verify `pipe_rpc` default stop timeout exceeds native `30s + 15s = 45s` post-mux grace window (`>= 55s`):
    unused_pipe = rf"\\.\pipe\uecap_nonexistent_{uuid.uuid4().hex}"
    t0 = time.monotonic()
    try:
        host.pipe_rpc(unused_pipe, {"op": "stop", "timeout_ms": 30000}, timeout_s=0.05)
    except host.CaptureError:
        pass
    assert (time.monotonic() - t0) < 0.5
    for f in (
        long_mp4, corrupt_mp4, lowfps_mp4, lowfps_corrupt_mp4,
        open_hevc, open_hevc_bad, open_h264, open_h264_bad,
        pir_92, pir_92_bad, pir_95, pir_95_bad, muxed_mp4, tmp_wav, Path(sheet),
    ):
        f.unlink(missing_ok=True)
    return {
        "long_frames_verified": 120,
        "lowfps_2fps_96f_verified": True,
        "open_gop_hevc_h264_verified": True,
        "intra_refresh_92f_95f_verified": True,
        "corrupt_final_packet_rejected": True,
        "already_muxed_stop_wait_ok": True,
        "used_count_frames": saw_count_frames,
        "stop_rpc_default_s": 55.0,
    }


def check_sticky_bottom_real_dll(out: Path) -> dict:
    """Check real DWM visibility independently of Z order, including late raises and restore."""
    root = Path(__file__).resolve().parents[1]
    dll_path = root / "Mods/UECapture/dlls/main.dll"
    u = ctypes.WinDLL("user32", use_last_error=True)
    u.CreateWindowExW.argtypes = [
        wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
        ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
        wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID,
    ]
    u.CreateWindowExW.restype = wintypes.HWND
    u.DestroyWindow.argtypes = [wintypes.HWND]
    u.SetLayeredWindowAttributes.argtypes = [wintypes.HWND, wintypes.DWORD, ctypes.c_ubyte, wintypes.DWORD]
    u.GetWindow.argtypes = [wintypes.HWND, wintypes.UINT]
    u.GetWindow.restype = wintypes.HWND
    u.GetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int]
    u.GetWindowLongW.restype = ctypes.c_long
    u.IsWindowVisible.argtypes = [wintypes.HWND]

    def is_below(target_hwnd: int, ref_hwnd: int) -> bool:
        seen = set()
        prev = u.GetWindow(target_hwnd, 3)  # GW_HWNDPREV
        while prev and prev not in seen:
            if prev == ref_hwnd:
                return True
            seen.add(prev)
            prev = u.GetWindow(prev, 3)
        return False

    dwm = ctypes.WinDLL("dwmapi")
    dwm.DwmGetWindowAttribute.argtypes = [wintypes.HWND, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD]
    u.GetLayeredWindowAttributes.argtypes = [wintypes.HWND, wintypes.LPVOID, wintypes.LPVOID, wintypes.LPVOID]
    u.GetPropW.argtypes = [wintypes.HWND, wintypes.LPCWSTR]

    def cloaked(hwnd: int) -> bool:
        flags = wintypes.DWORD()
        assert dwm.DwmGetWindowAttribute(hwnd, 14, ctypes.byref(flags), 4) == 0
        return bool(flags.value & 1)

    def assert_clean(hwnd: int) -> None:
        assert not cloaked(hwnd) and not u.GetPropW(hwnd, "UECapture.BackgroundMask")
        assert not u.GetPropW(hwnd, "UECapture.TaskbarStyle")
        assert not u.GetPropW(hwnd, "UECapture.TaskbarRemoved")
        assert u.GetWindowLongW(hwnd, -20) & 0x08040000 == 0x40000
        alpha = ctypes.c_ubyte()
        assert u.GetLayeredWindowAttributes(hwnd, None, ctypes.byref(alpha), None)
        assert alpha.value == 1 and u.IsWindowVisible(hwnd)

    def wait_until(pred, timeout_s: float = 2.0) -> bool:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if pred():
                return True
            time.sleep(0.03)
        return pred()

    # On-monitor, alpha=1 normal external reference window (visually invisible, passes IsNormalExternalWindow).
    WS_POPUP = 0x80000000
    WS_VISIBLE = 0x10000000
    WS_EX_LAYERED = 0x00080000
    LWA_ALPHA = 0x2
    ref_hwnd = u.CreateWindowExW(
        WS_EX_LAYERED, "Static", "UECapStickyRef", WS_POPUP | WS_VISIBLE,
        40, 40, 120, 80, None, None, None, None,
    )
    assert ref_hwnd, "Failed to create sticky-bottom reference window"
    u.SetLayeredWindowAttributes(ref_hwnd, 0, 1, LWA_ALPHA)

    child_code = r'''
import ctypes, json, os, sys, threading, time
from ctypes import wintypes

dll_path, out_dir = sys.argv[1], sys.argv[2]
u = ctypes.WinDLL("user32", use_last_error=True)
k = ctypes.WinDLL("kernel32", use_last_error=True)

WNDPROC = ctypes.WINFUNCTYPE(ctypes.c_ssize_t, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
u.DefWindowProcW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
u.DefWindowProcW.restype = ctypes.c_ssize_t

class WNDCLASSEXW(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.UINT), ("style", wintypes.UINT), ("lpfnWndProc", WNDPROC),
        ("cbClsExtra", ctypes.c_int), ("cbWndExtra", ctypes.c_int), ("hInstance", wintypes.HINSTANCE),
        ("hIcon", wintypes.HICON), ("hCursor", wintypes.HANDLE), ("hbrBackground", wintypes.HBRUSH),
        ("lpszMenuName", wintypes.LPCWSTR), ("lpszClassName", wintypes.LPCWSTR), ("hIconSm", wintypes.HICON),
    ]

@WNDPROC
def wndproc(hwnd, msg, wp, lp):
    return u.DefWindowProcW(hwnd, msg, wp, lp)

k.GetModuleHandleW.restype = wintypes.HINSTANCE
hinst = k.GetModuleHandleW(None)
u.RegisterClassExW.argtypes = [ctypes.POINTER(WNDCLASSEXW)]
for cname in ("UnrealWindow", "UECapTestSibling"):
    wc = WNDCLASSEXW()
    wc.cbSize = ctypes.sizeof(WNDCLASSEXW)
    wc.lpfnWndProc = wndproc
    wc.hInstance = hinst
    wc.lpszClassName = cname
    u.RegisterClassExW(ctypes.byref(wc))

u.CreateWindowExW.argtypes = [
    wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
    ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID,
]
u.CreateWindowExW.restype = wintypes.HWND
u.SetLayeredWindowAttributes.argtypes = [wintypes.HWND, wintypes.DWORD, ctypes.c_ubyte, wintypes.DWORD]
u.SetWindowPos.argtypes = [wintypes.HWND, wintypes.HWND, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, wintypes.UINT]
u.PeekMessageW.argtypes = [ctypes.POINTER(wintypes.MSG), wintypes.HWND, wintypes.UINT, wintypes.UINT, wintypes.UINT]
u.TranslateMessage.argtypes = [ctypes.POINTER(wintypes.MSG)]
u.DispatchMessageW.argtypes = [ctypes.POINTER(wintypes.MSG)]
u.DestroyWindow.argtypes = [wintypes.HWND]

WS_POPUP = 0x80000000
WS_VISIBLE = 0x10000000
WS_EX_LAYERED = 0x00080000
WS_EX_APPWINDOW = 0x40000
os.environ["UECAP_BACKGROUND"] = "1"
dll = ctypes.WinDLL(dll_path)
dll.uecap_initialize.argtypes = [wintypes.LPCWSTR]
dll.uecap_initialize.restype = ctypes.c_bool
assert dll.uecap_initialize(out_dir)
u.ShowWindow.argtypes = [wintypes.HWND, ctypes.c_int]
u.GetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int]
u.SetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int, ctypes.c_long]
def new_window(cls, title):
    hwnd = u.CreateWindowExW(WS_EX_LAYERED | WS_EX_APPWINDOW, cls, title, WS_POPUP, 60, 60, 120, 80, None, None, hinst, None)
    assert hwnd
    u.SetLayeredWindowAttributes(hwnd, 0, 1, 2)
    u.ShowWindow(hwnd, 4)
    assert u.GetWindowLongW(hwnd, -20) & 0x08040000 == 0x08000000
    # Rewrite style as a game would during a borderless mode transition.
    u.SetWindowLongW(hwnd, -20, WS_EX_LAYERED | WS_EX_APPWINDOW | 0x20)
    assert u.GetWindowLongW(hwnd, -20) & 0x08040020 == 0x08000020
    return hwnd
sib_hwnd = new_window("UECapTestSibling", "SimSibling")
main_hwnd = new_window("UnrealWindow", "SimGame")

cmds = []
cmds_lock = threading.Lock()
stop_flag = [False]

def reader():
    for line in sys.stdin:
        c = line.strip()
        with cmds_lock:
            cmds.append(c)
        if c == "quit":
            break
    stop_flag[0] = True

threading.Thread(target=reader, daemon=True).start()
print(json.dumps({"pid": os.getpid(), "main_hwnd": int(main_hwnd), "sib_hwnd": int(sib_hwnd)}), flush=True)

msg = wintypes.MSG()
SWP_NOACTIVATE = 0x0010
SWP_NOMOVE = 0x0002
SWP_NOSIZE = 0x0001
HWND_TOPMOST = ctypes.c_void_p(-1)
HWND_TOP = ctypes.c_void_p(0)
try:
    while not stop_flag[0]:
        while u.PeekMessageW(ctypes.byref(msg), None, 0, 0, 1):
            u.TranslateMessage(ctypes.byref(msg))
            u.DispatchMessageW(ctypes.byref(msg))
        batch = []
        with cmds_lock:
            if cmds:
                batch, cmds[:] = list(cmds), []
        for c in batch:
            if c == "raise_topmost":
                u.SetWindowPos(main_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE)
                print("ack:raise_topmost", flush=True)
            elif c == "raise_top":
                u.SetWindowPos(main_hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE)
                print("ack:raise_top", flush=True)
            elif c == "raise_sibling":
                u.SetWindowPos(sib_hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE)
                print("ack:raise_sibling", flush=True)
            elif c == "pin_sibling":
                u.SetWindowPos(sib_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE)
                print("ack:pin_sibling", flush=True)
            elif c == "quit":
                stop_flag[0] = True
                break
        time.sleep(0.01)
finally:
    dll.uecap_shutdown()
    u.DestroyWindow(sib_hwnd)
    u.DestroyWindow(main_hwnd)
'''
    child_dir = out / "sticky_child"
    child_dir.mkdir(exist_ok=True, parents=True)
    proc = subprocess.Popen(
        [sys.executable, "-c", child_code, str(dll_path), str(child_dir)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    try:
        ready_line = proc.stdout.readline()
        assert ready_line, f"Sticky child failed to start: {proc.stderr.read()}"
        info = json.loads(ready_line)
        cpid, main_hwnd, sib_hwnd = int(info["pid"]), int(info["main_hwnd"]), int(info["sib_hwnd"])
        pipe = rf"\\.\pipe\ue4ss_capture_{cpid}"
        assert cloaked(main_hwnd) and cloaked(sib_hwnd), "cold start exposed a window before the first RPC"

        def send_cmd(cmd: str) -> None:
            proc.stdin.write(cmd + "\n")
            proc.stdin.flush()
            if cmd != "quit":
                ack = proc.stdout.readline().strip()
                assert ack == f"ack:{cmd}", (cmd, ack)

        # 1. Arm sticky-bottom with include_siblings=True and reference restore target
        res_arm = host.pipe_rpc(pipe, {
            "op": "window_ctl",
            "mode": "unocclude_bottom",
            "force_if_foreground": True,
            "sticky": True,
            "include_siblings": True,
            "restore_fg_hwnd": int(ref_hwnd),
        }, timeout_s=5.0)
        assert res_arm.get("ok") and res_arm.get("sticky_bottom") is True and res_arm.get("hwnd") == main_hwnd, res_arm
        assert res_arm["cloaked"] and cloaked(main_hwnd) and cloaked(sib_hwnd), res_arm
        assert u.IsWindowVisible(main_hwnd) and not u.IsIconic(main_hwnd)
        assert wait_until(lambda: is_below(main_hwnd, ref_hwnd) and not (u.GetWindowLongW(main_hwnd, -20) & 8)), \
            "Initial sticky unocclude_bottom failed to place UnrealWindow below reference"

        # 2. Simulate late game self-raise (e.g. WindowedFullscreen / HDR ApplySettings -> HWND_TOPMOST)
        send_cmd("raise_topmost")
        assert cloaked(main_hwnd)
        assert wait_until(lambda: is_below(main_hwnd, ref_hwnd) and not (u.GetWindowLongW(main_hwnd, -20) & 8)), \
            "In-process sticky-bottom failed to suppress late HWND_TOPMOST self-raise"

        # Background launch lowers a raised peer while both windows stay cloaked.
        send_cmd("raise_sibling")
        for _ in range(24):
            assert cloaked(main_hwnd) and cloaked(sib_hwnd)
            time.sleep(0.01)
        assert wait_until(lambda: is_below(sib_hwnd, ref_hwnd))

        # 4. Explicit keep disarm + re-arm + restore disarm
        res_keep = host.pipe_rpc(pipe, {"op": "window_ctl", "mode": "keep", "sticky": False}, timeout_s=5.0)
        assert res_keep.get("ok") and res_keep.get("sticky_bottom") is False, res_keep
        assert_clean(main_hwnd)
        assert_clean(sib_hwnd)
        assert all(u.GetWindowLongW(h, -20) & 0x20 for h in (main_hwnd, sib_hwnd))
        res_rearm = host.pipe_rpc(pipe, {
            "op": "window_ctl", "mode": "unocclude_bottom", "force_if_foreground": True, "sticky": True,
        }, timeout_s=5.0)
        assert res_rearm.get("ok") and res_rearm.get("sticky_bottom") is True, res_rearm
        assert cloaked(main_hwnd) and not cloaked(sib_hwnd)
        if u.FindWindowW("Shell_TrayWnd", None):
            assert wait_until(lambda: u.GetPropW(main_hwnd, "UECapture.TaskbarRemoved"))
        res_restore = host.pipe_rpc(pipe, {"op": "window_ctl", "mode": "restore"}, timeout_s=5.0)
        assert res_restore.get("ok") and res_restore.get("sticky_bottom") is False, res_restore
        assert_clean(main_hwnd)
        assert_clean(sib_hwnd)
        # Let restore's cross-thread SWP_ASYNCWINDOWPOS finish delivering on child's GUI thread first.
        time.sleep(0.1)
        assert is_below(main_hwnd, ref_hwnd), "keep/re-arm lost the background origin of the saved placement"

        # 5. After restore disarm, identical self-raise (HWND_TOPMOST) MUST NOT be suppressed anymore
        send_cmd("raise_topmost")
        assert (u.GetWindowLongW(main_hwnd, -20) & 8) and not is_below(main_hwnd, ref_hwnd), \
            "raise_topmost itself failed to move main_hwnd above ref_hwnd"
        time.sleep(0.35)
        assert (u.GetWindowLongW(main_hwnd, -20) & 8) and not is_below(main_hwnd, ref_hwnd), \
            "Sticky-bottom continued suppressing window after restore disarm!"

        # A fresh forced attachment restores the main window's TOPMOST band.
        # A cloaked peer retains its own TOPMOST band throughout the attachment.
        send_cmd("pin_sibling")
        attached = host.pipe_rpc(pipe, {
            "op": "window_ctl", "mode": "unocclude_bottom", "force_if_foreground": True,
            "sticky": True, "include_siblings": True,
        }, timeout_s=5.0)
        assert attached["ok"] and cloaked(sib_hwnd), attached
        assert wait_until(lambda: is_below(main_hwnd, ref_hwnd))
        time.sleep(.35)
        assert u.GetWindowLongW(sib_hwnd, -20) & 8, "ordinary attachment demoted a masked sibling"
        restored = host.pipe_rpc(pipe, {"op": "window_ctl", "mode": "restore"}, timeout_s=5.0)
        assert restored["ok"] and wait_until(lambda: u.GetWindowLongW(main_hwnd, -20) & 8), restored
        assert u.GetWindowLongW(sib_hwnd, -20) & 8
        assert_clean(main_hwnd)
        assert_clean(sib_hwnd)
        send_cmd("quit")
        assert proc.wait(timeout=8) == 0, proc.stderr.read()
        return {
            "sticky_armed": True,
            "late_topmost_suppressed": True,
            "late_sibling_suppressed": True,
            "taskbar_boot_attach_restore": True,
            "keep_disarm_ok": True,
            "background_keep_rearm_stays_below": True,
            "attached_sibling_topmost_preserved": True,
            "attached_main_topmost_restored": True,
            "restore_disarm_non_interference_ok": True,
        }
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
        u.DestroyWindow(ref_hwnd)


if __name__ == "__main__":
    target = Path(sys.argv[1]).resolve()
    target.mkdir(exist_ok=True, parents=True)
    main_dll = Path(__file__).resolve().parents[1] / "Mods/UECapture/dlls/main.dll"
    dll_size = main_dll.stat().st_size if main_dll.is_file() else 0
    if sys.argv[2:] == ["--sticky-only"]:
        print(json.dumps({"dll_size": dll_size, "sticky_bottom": check_sticky_bottom_real_dll(target)}))
        raise SystemExit(0)
    descendants = process_tree()
    long_probe = check_host_long_probe_and_stop_budget(target)
    sticky_probe = check_sticky_bottom_real_dll(target)
    data = {"dll_path": str(main_dll), "dll_size": dll_size,
            "blocked_read_ms": blocked_rpc(16), "blocked_write_ms": blocked_rpc(2**20),
            "descendant_filter": True, "observed_descendants": descendants,
            "host_long_probe": long_probe, "sticky_bottom": sticky_probe, "audio": check_audio(target)}
    (target / "control.verification.json").write_text(json.dumps(data, indent=2), encoding="utf-8")
    print(json.dumps(data, ensure_ascii=False))

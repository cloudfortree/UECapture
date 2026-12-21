#!/usr/bin/env python3
"""Layer-1 host controller regression suite for uecap_agent.py.

Covers:
  - Native CreateToolhelp32Snapshot + NtQueryInformationProcess + \\\\.\\pipe\\ue4ss_capture_<PID> discovery
    (including non-standard directory layouts outside *\\Binaries\\Win64\\*.exe);
  - Steam appmanifest_*.acf installdir auto-detection and --steam-app-id override;
  - mode='background' cold-start HWND_BOTTOM push, focus preservation, and window_ctl(force_if_foreground=True);
  - Process-tree WASAPI ISimpleAudioVolume (eRender-only) mute/restore + anti-fake-silence guardrails;
  - Zero physical eCapture microphone access and zero foreground desktop disruption.
"""
from __future__ import annotations

import ctypes
from ctypes import wintypes
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import textwrap
import threading
import time
import unittest
from unittest import mock
import uuid

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "host"))

import uecap_agent as host  # noqa: E402


_PIPE_CHILD_SCRIPT = textwrap.dedent(r"""
    import ctypes, json, os, sys, threading, time
    from ctypes import wintypes
    out_env_file = sys.argv[1]
    ready_file = sys.argv[2]
    Path_ready = ready_file
    with open(out_env_file, "w", encoding="utf-8") as f:
        json.dump({
            "pid": os.getpid(),
            "SteamAppId": os.environ.get("SteamAppId"),
            "SteamGameId": os.environ.get("SteamGameId"),
            "SteamOverlayGameId": os.environ.get("SteamOverlayGameId"),
        }, f)

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    u32 = ctypes.WinDLL("user32", use_last_error=True)
    u32.CreateWindowExW.argtypes = [
        wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
        ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
        wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID,
    ]
    u32.CreateWindowExW.restype = wintypes.HWND
    u32.ShowWindow.argtypes = [wintypes.HWND, ctypes.c_int]
    u32.ShowWindow.restype = wintypes.BOOL
    u32.IsWindowVisible.argtypes = [wintypes.HWND]
    u32.IsWindowVisible.restype = wintypes.BOOL
    u32.IsIconic.argtypes = [wintypes.HWND]
    u32.IsIconic.restype = wintypes.BOOL
    u32.GetForegroundWindow.restype = wintypes.HWND
    u32.GetMessageW.argtypes = [ctypes.POINTER(wintypes.MSG), wintypes.HWND, wintypes.UINT, wintypes.UINT]
    u32.GetMessageW.restype = wintypes.BOOL
    u32.TranslateMessage.argtypes = [ctypes.POINTER(wintypes.MSG)]
    u32.DispatchMessageW.argtypes = [ctypes.POINTER(wintypes.MSG)]
    u32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]

    child_hwnd = [0]
    siblings = []
    with_siblings = sys.argv[3:] == ["--siblings"]
    saved_predecessor = None
    u32.GetWindow.argtypes = [wintypes.HWND, wintypes.UINT]
    u32.GetWindow.restype = wintypes.HWND
    u32.SetWindowPos.argtypes = [wintypes.HWND, wintypes.HWND, ctypes.c_int, ctypes.c_int,
                                 ctypes.c_int, ctypes.c_int, wintypes.UINT]
    win_ready = threading.Event()

    def _pump_test_window():
        WS_POPUP = 0x80000000
        WS_EX_TOOLWINDOW = 0x00000080
        WS_EX_NOACTIVATE = 0x08000000
        SW_SHOWNOACTIVATE = 4
        hwnd = u32.CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            "Static",
            "UECapLayer1HostTestWnd",
            WS_POPUP,
            -32000, -32000, 64, 64,
            None, None, None, None,
        )
        if hwnd:
            u32.ShowWindow(hwnd, SW_SHOWNOACTIVATE)
            child_hwnd[0] = int(hwnd)
        if with_siblings:
            for title in ("A", "B"):
                extra = u32.CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, "Static", title,
                                            WS_POPUP, -32000, -32000, 32, 32, None, None, None, None)
                u32.ShowWindow(extra, SW_SHOWNOACTIVATE)
                siblings.append(extra)
        win_ready.set()
        msg = wintypes.MSG()
        while u32.GetMessageW(ctypes.byref(msg), None, 0, 0) > 0:
            u32.TranslateMessage(ctypes.byref(msg))
            u32.DispatchMessageW(ctypes.byref(msg))

    threading.Thread(target=_pump_test_window, daemon=True).start()
    win_ready.wait(2.0)

    if len(sys.argv) > 3 and not with_siblings:
        k32.GetConsoleWindow.restype = wintypes.HWND
        alloc_ok = bool(k32.AllocConsole())
        alloc_error = ctypes.get_last_error() if not alloc_ok else 0
        con = k32.GetConsoleWindow()
        cls = ctypes.create_unicode_buffer(256)
        u32.GetClassNameW(wintypes.HWND(con), cls, len(cls))
        with open(sys.argv[3], "w", encoding="utf-8") as f:
            json.dump({"gui_hwnd": child_hwnd[0], "alloc_ok": alloc_ok, "alloc_error": alloc_error,
                       "con_hwnd": con, "con_class": cls.value,
                       "con_visible_initial": bool(con and u32.IsWindowVisible(con))}, f)
        # The launcher hides AllocConsole at creation. Simulate a legacy
        # host explicitly reopening it, preserving the visible-console test.
        if con:
            u32.ShowWindow(con, 4)

    k32.CreateNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID]
    k32.CreateNamedPipeW.restype = wintypes.HANDLE
    k32.ConnectNamedPipe.argtypes = [wintypes.HANDLE, wintypes.LPVOID]
    k32.ConnectNamedPipe.restype = wintypes.BOOL
    k32.ReadFile.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
    k32.WriteFile.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
    k32.WriteFile.restype = wintypes.BOOL
    k32.FlushFileBuffers.argtypes = [wintypes.HANDLE]
    k32.FlushFileBuffers.restype = wintypes.BOOL
    k32.DisconnectNamedPipe.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.argtypes = [wintypes.HANDLE]

    pipe_name = rf"\\.\pipe\ue4ss_capture_{os.getpid()}"
    PIPE_ACCESS_DUPLEX = 3
    PIPE_TYPE_MESSAGE = 4
    PIPE_READMODE_MESSAGE = 2
    PIPE_WAIT = 0
    INVALID_HANDLE = ctypes.c_void_p(-1).value
    received_rpcs = []

    h = k32.CreateNamedPipeW(pipe_name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 4, 65536, 65536, 0, None)
    if h == INVALID_HANDLE:
        sys.exit(11)
    with open(Path_ready, "w", encoding="utf-8") as rf:
        rf.write(pipe_name)

    deadline = time.monotonic() + 12.0
    buf = ctypes.create_string_buffer(65536)
    try:
        while time.monotonic() < deadline:
            connected = bool(k32.ConnectNamedPipe(h, None)) or ctypes.get_last_error() == 535
            if not connected:
                time.sleep(0.02)
                continue
            nread = wintypes.DWORD(0)
            if k32.ReadFile(h, buf, len(buf), ctypes.byref(nread), None) and nread.value > 0:
                req = json.loads(buf.raw[:nread.value].decode("utf-8"))
                received_rpcs.append(req)
                if req.get("op") == "status":
                    resp = {
                        "ok": True,
                        "pid": os.getpid(),
                        "rhi": "D3D12",
                        "swapchain_width": 1920,
                        "swapchain_height": 1080,
                        "hooks_installed": True,
                        "project": "NonStdTestGame",
                    }
                elif req.get("op") == "window_ctl":
                    hwnd_val = child_hwnd[0]
                    same_thread = bool(
                        hwnd_val and u32.GetWindowThreadProcessId(wintypes.HWND(hwnd_val), None) == k32.GetCurrentThreadId()
                    )
                    is_vis = bool(hwnd_val and u32.IsWindowVisible(wintypes.HWND(hwnd_val)))
                    is_ico = bool(hwnd_val and u32.IsIconic(wintypes.HWND(hwnd_val)))
                    is_fg = bool(hwnd_val and int(u32.GetForegroundWindow() or 0) == hwnd_val)
                    if with_siblings:
                        # Reproduce a completed native main-window change before the pipe reply.
                        if req.get("mode") == "unocclude_bottom" and not is_fg:
                            if saved_predecessor is None:
                                saved_predecessor = u32.GetWindow(hwnd_val, 3) or 0
                                while saved_predecessor and u32.GetWindow(saved_predecessor, 4) == hwnd_val:
                                    saved_predecessor = u32.GetWindow(saved_predecessor, 3) or 0
                            if not u32.SetWindowPos(hwnd_val, 1, 0, 0, 0, 0, 0x0053):
                                raise ctypes.WinError(ctypes.get_last_error())
                        elif req.get("mode") == "restore" and saved_predecessor is not None:
                            if not u32.SetWindowPos(hwnd_val, saved_predecessor, 0, 0, 0, 0, 0x0013):
                                raise ctypes.WinError(ctypes.get_last_error())
                            saved_predecessor = None
                    resp = {
                        "ok": True,
                        "mode": req.get("mode"),
                        "visible": is_vis,
                        "iconic": is_ico,
                        "foreground": is_fg,
                        "force_if_foreground": bool(req.get("force_if_foreground")),
                        "zorder_applied": same_thread and is_vis and not is_ico,
                        "hwnd": hwnd_val or 1,
                        "siblings": siblings,
                    }
                else:
                    resp = {"ok": True}
                payload = json.dumps(resp).encode("utf-8")
                nwr = wintypes.DWORD(0)
                if k32.WriteFile(h, payload, len(payload), ctypes.byref(nwr), None):
                    k32.FlushFileBuffers(h)
                k32.DisconnectNamedPipe(h)
                if req.get("op") == "quit_test":
                    if child_hwnd[0]:
                        u32.PostMessageW(wintypes.HWND(child_hwnd[0]), 0x0012, 0, 0)
                    break
            else:
                k32.DisconnectNamedPipe(h)
    finally:
        with open(out_env_file + ".rpcs.json", "w", encoding="utf-8") as f:
            json.dump(received_rpcs, f)
        k32.CloseHandle(h)
""")


class _FakeWasapiBackend:
    """In-memory eRender-only WASAPI backend mock matching `_ComWasapiBackend` contract."""

    def __init__(self, initial_sessions: list[dict], *, fail_on_restore: bool = False, fail_on_mute_after: int | None = None):
        # Each session: {"device_id": str, "session_instance_id": str, "pid": int, "muted": bool, ...}
        self.sessions = [dict(s) for s in initial_sessions]
        self.data_flow_queries: list[str] = []
        self.fail_on_restore = fail_on_restore
        self.fail_on_mute_after = fail_on_mute_after
        self.mute_calls = 0

    def iter_sessions(self, target_pids: set[int]) -> list[dict]:
        self.data_flow_queries.append("eRender")
        out = []
        for s in self.sessions:
            if (s["pid"] in target_pids) or s.get("creator_is_ancestor"):
                item = dict(s)
                item.setdefault("cross_process", bool(s.get("creator_is_ancestor")))
                item.setdefault("creator_is_ancestor", bool(s.get("creator_is_ancestor")))
                out.append(item)
        return out

    def apply_mute(self, target_pids: set[int], mute: bool, snapshot: dict) -> list[dict]:
        self.data_flow_queries.append("eRender")
        changed = []
        for s in self.sessions:
            if s["pid"] in target_pids and not s.get("creator_is_ancestor"):
                key = (s["device_id"], s["session_instance_id"], s["pid"])
                snapshot.setdefault(key, bool(s["muted"]))
                if self.fail_on_mute_after is not None and self.mute_calls >= self.fail_on_mute_after:
                    raise host.CaptureError("Injected ISimpleAudioVolume::SetMute failure")
                self.mute_calls += 1
                s["muted"] = bool(mute)
                changed.append({
                    "device_id": s["device_id"],
                    "session_instance_id": s["session_instance_id"],
                    "pid": s["pid"],
                    "orig_muted": snapshot[key],
                    "muted": bool(mute),
                })
        return changed

    def restore_mute(self, target_pids: set[int], snapshot: dict) -> dict:
        self.data_flow_queries.append("eRender")
        if self.fail_on_restore:
            raise host.CaptureError("Injected ISimpleAudioVolume::SetMute restore failure")
        stats = {"restored": 0, "preserved_muted": 0, "skipped_untracked": 0, "sessions": []}
        for s in self.sessions:
            if s["pid"] not in target_pids or s.get("creator_is_ancestor"):
                continue
            key = (s["device_id"], s["session_instance_id"], s["pid"])
            if key not in snapshot:
                stats["skipped_untracked"] += 1
                continue
            orig = bool(snapshot[key])
            s["muted"] = orig
            if orig:
                stats["preserved_muted"] += 1
            else:
                stats["restored"] += 1
            stats["sessions"].append({
                "device_id": s["device_id"],
                "session_instance_id": s["session_instance_id"],
                "pid": s["pid"],
                "restored_muted": orig,
            })
        return stats


def _terminate_child(child):
    if child.poll() is None:
        child.terminate()
        try:
            child.wait(timeout=3)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait(timeout=5)


class HostLayer1Tests(unittest.TestCase):
    def setUp(self):
        # Keep PID-keyed snapshots local to each test, including tests using
        # synthetic PIDs that could coincide with a live CLI session.
        state_dir = tempfile.TemporaryDirectory()
        self.addCleanup(state_dir.cleanup)
        temp_env = mock.patch.dict(os.environ, {"TEMP": state_dir.name})
        self.addCleanup(temp_env.stop)
        temp_env.start()

    def test_forced_child_cleanup_waits_for_exit(self):
        child = mock.Mock()
        child.poll.return_value = None
        child.wait.side_effect = [subprocess.TimeoutExpired("child", 3), 0]
        _terminate_child(child)
        self.assertEqual(child.method_calls, [mock.call.poll(), mock.call.terminate(),
                                             mock.call.wait(timeout=3), mock.call.kill(),
                                             mock.call.wait(timeout=5)])

    def test_zero_ecapture_microphone_references(self):
        src = (REPO_ROOT / "host" / "uecap_agent.py").read_text(encoding="utf-8")
        self.assertNotIn("2eef81be", src.lower())
        self.assertNotIn("_E_CAPTURE", src)
        self.assertEqual(host._ComWasapiBackend._E_RENDER, 0)

    def test_native_pipe_first_discovery_nonstandard_layout(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            nonstd_dir = root / "platform" / "steam"
            nonstd_dir.mkdir(parents=True)
            script = nonstd_dir / "pipe_server.py"
            script.write_text(_PIPE_CHILD_SCRIPT, encoding="utf-8")
            env_out = root / "env.json"
            ready_file = root / "ready.txt"
            proc = subprocess.Popen(
                [sys.executable, str(script), str(env_out), str(ready_file)],
                cwd=str(nonstd_dir),
                creationflags=subprocess.CREATE_NO_WINDOW,
            )
            try:
                deadline = time.monotonic() + 8.0
                while time.monotonic() < deadline and not ready_file.is_file():
                    time.sleep(0.02)
                self.assertTrue(ready_file.is_file(), "Mock pipe server failed to become ready")

                pipe_pids = host._enumerate_capture_pipe_pids()
                self.assertIn(proc.pid, pipe_pids)

                # Keep pipe-first discovery real but scope command-line/file probes to our own fixture.
                candidates = [row for row in host._iter_toolhelp_processes() if row[0] == proc.pid]
                with mock.patch.object(host, "_iter_toolhelp_processes", return_value=candidates):
                    discovered = host.discover_ue_game_processes()
                matches = [d for d in discovered if d["pid"] == proc.pid]
                self.assertEqual(len(matches), 1, f"Expected PID {proc.pid} discovered pipe-first, got {discovered}")
                m = matches[0]
                self.assertTrue(m["pipe_alive"])
                self.assertTrue(m["swapchain_active"])
                self.assertEqual(m["project"], "NonStdTestGame")
                self.assertIn("pipe_server.py", m["cmdline"])
                host.pipe_rpc(m["pipe"], {"op": "quit_test"}, timeout_s=2.0)
            finally:
                _terminate_child(proc)

    def test_launch_preserves_ue_quoting_and_expands_short_basedir(self):
        with tempfile.TemporaryDirectory(prefix="Capture Root ") as td:
            base = Path(td).resolve() / "Project Name" / "Binaries" / "Win64"
            base.mkdir(parents=True)
            buf = ctypes.create_unicode_buffer(32768)
            n = ctypes.windll.kernel32.GetShortPathNameW(str(base), buf, len(buf))
            self.assertTrue(0 < n < len(buf))
            short = buf.value
            quoted = f'-basedir="{base}"'
            rest = r' -SomeOption="a b" -ExecCmds="echo -basedir=C:\X~1" -next'
            self.assertEqual(host._expand_ue_basedir(quoted + rest), quoted + rest)
            if "~" in short and short != str(base):
                self.assertEqual(host._norm_path_key(short), host._norm_path_key(str(base)))
                for value in (short, f'"{short}"'):
                    self.assertEqual(host._expand_ue_basedir("-basedir=" + value + rest), quoted + rest)
            with mock.patch.object(host, "_spawn_launch_process", side_effect=RuntimeError("stop before launch")) as launch:
                with self.assertRaisesRegex(RuntimeError, "stop before launch"):
                    host.launch_ue_game(sys.executable, quoted + rest, "background")
                self.assertEqual(launch.call_args.args[0], subprocess.list2cmdline([sys.executable]) + " " + quoted + rest)
                kwargs = launch.call_args.kwargs
                self.assertEqual(kwargs["startupinfo"].wShowWindow, subprocess.SW_HIDE)
                self.assertEqual(kwargs["env"]["UECAP_BACKGROUND"], "1")

    def test_whole_quoted_basedir_reaches_windows_child_argv(self):
        with tempfile.TemporaryDirectory(prefix="Capture Root ") as td:
            root = Path(td).resolve()
            base = root / "Project Name" / "Win64"
            base.mkdir(parents=True)
            buf = ctypes.create_unicode_buffer(32768)
            n = ctypes.windll.kernel32.GetShortPathNameW(str(root), buf, len(buf))
            self.assertTrue(0 < n < len(buf))
            short = buf.value
            if "~" not in short or short == str(root):
                self.skipTest("Temporary volume has no 8.3 alias for the test directory")
            mixed = str(Path(short) / base.relative_to(root))
            self.assertTrue(Path(mixed).samefile(base))
            nested = f'-ExecCmds="echo -basedir={short} -keep"'
            untouched = f'"-basedir={base}"  "-basedir={short}\\Missing Path" "-basedir=.\\RELATI~1"'
            self.assertEqual(host._expand_ue_basedir(untouched), untouched)
            probe = subprocess.list2cmdline(["-c", "import json,sys; print(json.dumps(sys.argv[1:]))"])
            for arg, expected in (
                (f'"-BaSeDir={short}"', f"-BaSeDir={root}"),
                (subprocess.list2cmdline([f"-basedir={mixed}"]), f"-basedir={base}"),
                (subprocess.list2cmdline([f"-basedir={mixed}\\"]), f"-basedir={base}/"),
            ):
                with self.subTest(arg=arg):
                    args = f"{probe} {nested}  {arg} -next"
                    with mock.patch.object(host, "_spawn_launch_process", side_effect=RuntimeError("capture command")) as launch:
                        with self.assertRaisesRegex(RuntimeError, "capture command"):
                            host.launch_ue_game(sys.executable, args, "background")
                    # Pass the exact raw command and STARTUPINFO to a real Windows child.
                    call = launch.call_args
                    self.assertIn(f"{nested}  ", call.args[0])
                    argv = json.loads(subprocess.check_output(*call.args, **call.kwargs))
                    self.assertEqual(argv, [f"-ExecCmds=echo -basedir={short} -keep", expected, "-next"])

    def test_steam_appmanifest_detection_and_background_launch(self):
        with tempfile.TemporaryDirectory() as td:
            steamapps = Path(td) / "SteamLibrary" / "steamapps"
            common_dir = steamapps / "common"
            game_root = common_dir / "GenericTestApp" / "platform" / "steam"
            game_root.mkdir(parents=True)
            (steamapps / "appmanifest_999999.acf").write_text(
                '"AppState"\n{\n  "appid" "999999"\n  "installdir" "UnrelatedGame"\n}\n',
                encoding="utf-8",
            )
            (steamapps / "appmanifest_246810.acf").write_text(
                '"AppState"\n{\n  "appid" "246810"\n  "installdir" "GenericTestApp"\n'
                '  "UserConfig"\n  {\n    "appid" "11111"\n    "installdir" "WrongNestedDir"\n  }\n}\n',
                encoding="utf-8",
            )
            fake_exe = game_root / "SampleGame.exe"
            fake_exe.write_bytes(b"MZ")

            self.assertEqual(host._detect_steam_app_id_for_exe(fake_exe), "246810")

            # Also verify directory junction escaping out of steamapps/common/ resolves AppID accurately
            target_outside = Path(td) / "ExternalDriveSim" / "JunctionTargetApp"
            target_outside.mkdir(parents=True)
            junction_path = common_dir / "JunctionGameLink"
            mk = subprocess.run(
                ["cmd", "/c", "mklink", "/J", str(junction_path), str(target_outside)],
                capture_output=True, text=True, creationflags=subprocess.CREATE_NO_WINDOW,
            )
            if mk.returncode == 0 and junction_path.exists():
                (steamapps / "appmanifest_333444.acf").write_text(
                    '"AppState"\n{\n  "appid" "333444"\n  "installdir" "JunctionGameLink"\n}\n',
                    encoding="utf-8",
                )
                j_exe = junction_path / "Game.exe"
                j_exe.write_bytes(b"MZ")
                self.assertEqual(host._detect_steam_app_id_for_exe(j_exe), "333444")

            # Verify background launch + SteamAppId env injection + explicit override + force_if_foreground=True
            script = Path(td) / "child_server.py"
            script.write_text(_PIPE_CHILD_SCRIPT, encoding="utf-8")
            for explicit_id, expected_id in ((None, "246810"), ("777888", "777888")):
                env_out = Path(td) / f"env_{expected_id}.json"
                ready_file = Path(td) / f"ready_{expected_id}.txt"
                real_popen = subprocess.Popen
                spawned: list[subprocess.Popen] = []

                def wrapped_popen(_cmd, *, cwd=None, env=None, startupinfo=None, creationflags=0):
                    p = real_popen(
                        [sys.executable, str(script), str(env_out), str(ready_file)],
                        cwd=cwd,
                        env=env,
                        startupinfo=startupinfo,
                        creationflags=creationflags | subprocess.CREATE_NO_WINDOW,
                    )
                    spawned.append(p)
                    return p

                fg_before = host._get_foreground_hwnd()
                try:
                    with mock.patch.object(host, "_spawn_launch_process", side_effect=wrapped_popen), \
                         mock.patch.object(host, "_push_pid_windows_to_bottom", wraps=host._push_pid_windows_to_bottom) as push_spy:
                        p_name, cpid = host.launch_ue_game(
                            str(fake_exe),
                            "",
                            "background",
                            wait_pipe_s=8.0,
                            steam_app_id=explicit_id,
                        )
                        self.assertGreater(push_spy.call_count, 0)
                        host.pipe_rpc(p_name, {"op": "quit_test"}, timeout_s=2.0)
                    for sp in spawned:
                        sp.wait(timeout=5)

                    injected = json.loads(env_out.read_text(encoding="utf-8"))
                    self.assertEqual(injected["pid"], cpid)
                    self.assertEqual(injected["SteamAppId"], expected_id)
                    self.assertEqual(injected["SteamGameId"], expected_id)
                    self.assertEqual(injected["SteamOverlayGameId"], expected_id)

                    rpcs = json.loads(Path(str(env_out) + ".rpcs.json").read_text(encoding="utf-8"))
                    win_rpcs = [r for r in rpcs if r.get("op") == "window_ctl"]
                    self.assertTrue(win_rpcs, "Background launch must call window_ctl(unocclude_bottom)")
                    self.assertEqual(win_rpcs[0].get("mode"), "unocclude_bottom")
                    self.assertTrue(win_rpcs[0].get("force_if_foreground"))
                    self.assertEqual(host._get_foreground_hwnd(), fg_before)
                finally:
                    for sp in spawned:
                        _terminate_child(sp)

            # Verify generic launch_env / launch_unset_env precedence with existing AppID injection:
            # auto-detected or explicit AppID takes precedence (with unique logical keys);
            # an executable outside steamapps without an AppID preserves user env overrides.
            app_keys = ("SteamAppId", "SteamGameId", "SteamOverlayGameId")
            for target_exe, explicit_id, expected_vals in (
                (fake_exe, None, {k: "246810" for k in app_keys}),
                (fake_exe, "777888", {k: "777888" for k in app_keys}),
                (Path(td) / "Standalone.exe", None, {"steamappid": "909090", "STEAMGAMEID": "919191"}),
            ):
                if not target_exe.exists():
                    target_exe.write_bytes(b"MZ")
                base_env = {**os.environ.copy(), **{k.upper(): "100" for k in app_keys}}
                with mock.patch.object(os.environ, "copy", return_value=dict(base_env)), \
                     mock.patch.object(host, "_spawn_launch_process", side_effect=RuntimeError("capture env")) as popen_mock:
                    with self.assertRaisesRegex(RuntimeError, "capture env"):
                        host.launch_ue_game(
                            str(target_exe),
                            "",
                            "background",
                            steam_app_id=explicit_id,
                            launch_env=("steamappid=909090", "STEAMGAMEID=919191"),
                            launch_unset_env=(app_keys[2].lower(),),
                        )
                captured_env = popen_mock.call_args.kwargs["env"]
                self.assertEqual(len({k.upper() for k in captured_env}), len(captured_env))
                for k, v in expected_vals.items():
                    matches = [(ek, ev) for ek, ev in captured_env.items() if ek.upper() == k.upper()]
                    self.assertEqual(matches, [(k, v)])
                if target_exe.name == "Standalone.exe":
                    self.assertFalse(any(ek.upper() == app_keys[2].upper() for ek in captured_env))

    def test_process_tree_mute_restore_preserves_orig_getmute_and_guardrails(self):
        # Process tree includes PID 1001 & child 1002; unrelated PID 2001 must remain untouched.
        backend = _FakeWasapiBackend([
            {"device_id": "render0", "session_instance_id": "s1", "pid": 1001, "muted": False},
            {"device_id": "render0", "session_instance_id": "s2", "pid": 1002, "muted": True},
            {"device_id": "render0", "session_instance_id": "s3", "pid": 2001, "muted": False},
        ])
        tree_pids = {1001, 1002}

        snap, changed = host.set_process_audio_mute(1001, True, backend=backend, pids=tree_pids)
        self.assertEqual(len(changed), 2)
        self.assertTrue(all(s["muted"] for s in backend.sessions if s["pid"] in tree_pids))
        self.assertFalse(next(s for s in backend.sessions if s["pid"] == 2001)["muted"])

        # Repeated set_mute(True) must NOT clobber original GetMute() snapshot!
        host.set_process_audio_mute(1001, True, snapshot=snap, backend=backend, pids=tree_pids)
        self.assertFalse(snap[("render0", "s1", 1001)])
        self.assertTrue(snap[("render0", "s2", 1002)])

        # Guardrail 1: active mute blocks capture_audio=True (anti-fake-silence!)
        with self.assertRaises(host.CaptureError):
            host.validate_audio_capture_preconditions(
                capture_audio=True, target_pid=1001, target_cmdline="game.exe", backend=backend, pids=tree_pids
            )

        # Guardrail 2: -nosound conflicts with capture_audio=True
        with self.assertRaises(host.CaptureError):
            host.validate_audio_capture_preconditions(
                capture_audio=True, launch_args="-windowed -nosound", check_live_sessions=False
            )
        with self.assertRaises(host.CaptureError):
            host.validate_audio_capture_preconditions(
                capture_audio=True, no_sound=True, check_live_sessions=False
            )

        # Guardrail 3: --mute-boot without --mute-until-record conflicts with capture_audio=True
        with self.assertRaises(host.CaptureError):
            host.validate_audio_capture_preconditions(
                capture_audio=True, mute_boot=True, mute_until_record=False, check_live_sessions=False
            )

        # Restore returns exact original GetMute() per session (s1->False, s2 stays True!)
        stats = host.restore_process_audio_mute(snap, backend=backend, pids=tree_pids)
        self.assertEqual(stats["restored"], 1)
        self.assertEqual(stats["preserved_muted"], 1)
        self.assertFalse(next(s for s in backend.sessions if s["session_instance_id"] == "s1")["muted"])
        self.assertTrue(next(s for s in backend.sessions if s["session_instance_id"] == "s2")["muted"])
        self.assertEqual(set(backend.data_flow_queries), {"eRender"})

        # Because s2 was originally muted before our run, validate STILL protects against pre-muted fake silence!
        with self.assertRaises(host.CaptureError):
            host.validate_audio_capture_preconditions(
                capture_audio=True, mute_until_record=True, target_pid=1001, target_cmdline="game.exe", backend=backend, pids=tree_pids
            )

        # Now unmute s2 cleanly: full mute_until_record cycle passes preconditions after restore
        backend.sessions[1]["muted"] = False
        snap2, _ = host.set_process_audio_mute(1001, True, backend=backend, pids=tree_pids)
        host.restore_process_audio_mute(snap2, backend=backend, pids=tree_pids)
        res = host.validate_audio_capture_preconditions(
            capture_audio=True, mute_until_record=True, target_pid=1001, target_cmdline="game.exe", backend=backend, pids=tree_pids
        )
        self.assertTrue(res["ok"])

        # Verify CLI fail-closed exit code 1 on conflicting --capture-audio + --no-sound
        cli_proc = subprocess.run(
            [sys.executable, str(REPO_ROOT / "host" / "uecap_agent.py"), "--no-sound", "start", "-o", "nul.mp4", "--capture-audio"],
            capture_output=True, text=True, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        self.assertEqual(cli_proc.returncode, 1)
        self.assertIn("anti-fake-silence", cli_proc.stderr.lower())

        # Launcher+sibling snapshot PID retention: restore_process_audio_mute(root_pid=child) still restores launcher PID in snapshot
        be_tree = _FakeWasapiBackend([
            {"device_id": "render0", "session_instance_id": "launcher", "pid": 9001, "muted": False},
            {"device_id": "render0", "session_instance_id": "game", "pid": 9002, "muted": False},
        ])
        snap_tree, _ = host.set_process_audio_mute(9001, True, backend=be_tree, pids={9001, 9002})
        self.assertTrue(be_tree.sessions[0]["muted"] and be_tree.sessions[1]["muted"])
        with mock.patch.object(host, "_process_tree", return_value=[9002]):
            host.restore_process_audio_mute(snap_tree, root_pid=9002, backend=be_tree)
        self.assertFalse(be_tree.sessions[0]["muted"])
        self.assertFalse(be_tree.sessions[1]["muted"])

    def test_mute_rollback_failclosed_precheck_and_cli_exit_codes(self):
        # 1. Fail-closed unknown PID live session check (custom --pipe case without resolvable PID)
        with self.assertRaises(host.CaptureError):
            host.validate_audio_capture_preconditions(
                capture_audio=True, target_pid=None, check_live_sessions=True
            )

        # 2. Launch timeout rolls back boot mute cleanly
        with tempfile.TemporaryDirectory() as td:
            dummy_exe = Path(td) / "NoPipeGame.exe"
            dummy_exe.write_bytes(b"MZ")
            be = _FakeWasapiBackend([
                {"device_id": "render0", "session_instance_id": "s_boot", "pid": 5555, "muted": False},
            ])
            snap: dict = {}
            fake_proc = mock.MagicMock(pid=5555, **{"poll.return_value": None})
            with mock.patch.object(host, "_spawn_launch_process", return_value=fake_proc), \
                 mock.patch.object(host._LaunchTree, "refresh", return_value=[5555]), \
                 mock.patch.object(host, "_pipe_availability", return_value="absent"):
                with self.assertRaises(host.CaptureError):
                    host.launch_ue_game(
                        str(dummy_exe), "", "background", wait_pipe_s=0.25,
                        mute_boot=True, mute_snapshot=snap, audio_backend=be,
                    )
            self.assertFalse(be.sessions[0]["muted"], "Timeout during launch must roll back boot mute")

        # 3. `start` rejection under --mute-boot restores mute & returns 1; failed camera-ctl/sequence-ctl return 1;
        #    and COM backend enumeration failure raises CaptureError instead of returning empty list.
        be_cli = _FakeWasapiBackend([
            {"device_id": "render0", "session_instance_id": "cli1", "pid": 4321, "muted": False},
        ])
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = str(Path(td) / "rejected.mp4")

            def fake_rpc(_pipe, payload, timeout_s=None):
                op = payload.get("op")
                if op == "status":
                    return {"ok": True, "pid": 4321}
                return {"ok": False, "error": f"rejected_{op}"}

            with mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", be_cli), \
                 mock.patch.object(host, "_process_tree", return_value=[4321]), \
                 mock.patch.object(host, "_query_process_cmdline_checked", return_value=("", "game.exe", True)), \
                 mock.patch.object(host, "pipe_rpc", side_effect=fake_rpc):
                rc_start = host.main(["--pipe", r"\\.\pipe\custom_test_pipe", "--mute-boot", "start", "-o", out_mp4])
                self.assertEqual(rc_start, 1)
                self.assertFalse(be_cli.sessions[0]["muted"], "Rejected `start` must roll back --mute-boot state")

                for sub_argv in (
                    ["--pipe", r"\\.\pipe\custom_test_pipe", "camera-ctl", "--mode", "tripod"],
                    ["--pipe", r"\\.\pipe\custom_test_pipe", "sequence-ctl", "--json", "[]"],
                    ["--pipe", r"\\.\pipe\custom_test_pipe", "trigger-timeline"],
                    ["--pipe", r"\\.\pipe\custom_test_pipe", "restore-camera"],
                    ["--pipe", r"\\.\pipe\custom_test_pipe", "restore-all"],
                ):
                    self.assertEqual(host.main(sub_argv), 1, f"CLI must exit non-zero on ok:false for {sub_argv}")

                # Custom --pipe with --capture-audio and no --pid resolves PID 4321 via pipe status and rejects muted session
                be_cli.sessions[0]["muted"] = True
                rc_aud = host.main(["--pipe", r"\\.\pipe\custom_test_pipe", "audio-start", "-o", str(Path(td) / "a.wav")])
                self.assertEqual(rc_aud, 1)

        # 4. Background launch fails closed when window_ctl reports foreground=True or ok=False
        with tempfile.TemporaryDirectory() as td:
            dummy_exe = Path(td) / "FgFailGame.exe"
            dummy_exe.write_bytes(b"MZ")
            fake_proc = mock.MagicMock(pid=6666, **{"poll.return_value": None})

            def fg_bad_rpc(_pipe, payload, timeout_s=None):
                if payload.get("op") == "status":
                    return {"ok": True, "pid": 6666, "hooks_installed": True, "swapchain_width": 1920}
                return {"ok": True, "foreground": True}

            with mock.patch.object(host, "_spawn_launch_process", return_value=fake_proc), \
                 mock.patch.object(host._LaunchTree, "refresh", return_value=[6666]), \
                 mock.patch.object(host, "_pipe_availability", return_value="ready"), \
                 mock.patch.object(host, "_push_pid_windows_to_bottom", return_value=1), \
                 mock.patch.object(host, "pipe_rpc", side_effect=fg_bad_rpc):
                with self.assertRaises(host.CaptureError):
                    host.launch_ue_game(str(dummy_exe), "", "background", wait_pipe_s=1.0)

    def test_mute_restore_pid_binding_and_launch_zorder_regressions(self):
        # Non-silent mute restore failures and snapshot preservation across `record`, `mute-process`, `launch_ue_game`
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = Path(td) / "rec.mp4"
            out_mp4.write_bytes(b"\x00\x00\x00\x18ftypmp42")
            be_rec = _FakeWasapiBackend([
                {"device_id": "render0", "session_instance_id": "rec1", "pid": 4321, "muted": False},
            ], fail_on_restore=True)

            def rec_rpc(_pipe, payload, timeout_s=None):
                op = payload.get("op")
                if op == "status":
                    return {"ok": True, "pid": 4321}
                if op == "start":
                    return {"ok": True, "session_id": "sid_1", "state": "recording"}
                if op == "wait":
                    return {"ok": True, "session_id": "sid_1", "recording": False, "state": "completed"}
                return {"ok": True}

            snap_file = host._mute_state_file(4321)
            snap_file.unlink(missing_ok=True)
            try:
                with mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", be_rec), \
                     mock.patch.object(host, "_process_tree", return_value=[4321]), \
                     mock.patch.object(host, "_query_process_cmdline_checked", return_value=("", "game.exe", True)), \
                     mock.patch.object(host, "pipe_rpc", side_effect=rec_rpc), \
                     mock.patch.object(host, "probe_video_file", return_value={"streams": [{"codec_type": "video"}]}), \
                     mock.patch.object(host, "_verify_completed_session", return_value=(True, "")):
                    rc = host.main(["--pipe", r"\\.\pipe\ue4ss_capture_4321", "--mute-boot", "record", "-o", str(out_mp4)])
                    self.assertEqual(rc, 1, "`record` MUST exit non-zero when WASAPI restore fails!")
                    self.assertTrue(snap_file.is_file(), "Failed restore in `record` must persist mute snapshot file!")
            finally:
                snap_file.unlink(missing_ok=True)

            # `mute-process` mid-failure rolls back and/or persists snapshot on rollback failure
            be_mp = _FakeWasapiBackend([
                {"device_id": "render0", "session_instance_id": "mp1", "pid": 4322, "muted": False},
                {"device_id": "render0", "session_instance_id": "mp2", "pid": 4322, "muted": False},
            ], fail_on_restore=True, fail_on_mute_after=1)
            snap_mp = host._mute_state_file(4322)
            snap_mp.unlink(missing_ok=True)
            try:
                with mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", be_mp), \
                     mock.patch.object(host, "_process_tree", return_value=[4322]):
                    rc_mp = host.main(["--pid", "4322", "mute-process", "--mode", "mute"])
                    self.assertEqual(rc_mp, 1)
                    self.assertTrue(snap_mp.is_file(), "`mute-process` rollback failure must save partial mute snapshot!")
            finally:
                snap_mp.unlink(missing_ok=True)

            # `launch_ue_game` rollback failure preserves snapshot & surfaces combined error
            dummy_exe = Path(td) / "LaunchRbFail.exe"
            dummy_exe.write_bytes(b"MZ")
            be_launch = _FakeWasapiBackend([
                {"device_id": "render0", "session_instance_id": "lb1", "pid": 7777, "muted": False},
            ], fail_on_restore=True)
            snap_lb = host._mute_state_file(7777)
            snap_lb.unlink(missing_ok=True)
            try:
                fake_p = mock.MagicMock(pid=7777, **{"poll.return_value": None})
                with mock.patch.object(host, "_spawn_launch_process", return_value=fake_p), \
                     mock.patch.object(host._LaunchTree, "refresh", return_value=[7777]), \
                     mock.patch.object(host, "_pipe_availability", return_value="absent"):
                    with self.assertRaises(host.CaptureError) as cm:
                        host.launch_ue_game(
                            str(dummy_exe), "", "background", wait_pipe_s=0.2,
                            mute_boot=True, mute_snapshot={}, audio_backend=be_launch,
                        )
                    self.assertIn("failed to restore boot audio mute", str(cm.exception).lower())
                    self.assertTrue(str(cm.exception).endswith("--pid 7777 window-ctl --mode restore"))
                    self.assertTrue(snap_lb.is_file(), "Launch rollback failure must persist snapshot file!")
            finally:
                snap_lb.unlink(missing_ok=True)

        # Explicit --pid / --pipe binding, fail-closed cmdline read, and cross-process ancestor handling
        with tempfile.TemporaryDirectory() as td:
            wav_p = str(Path(td) / "a.wav")
            seen_audio_pipes: list[str] = []

            def pid_check_rpc(pipe, payload, timeout_s=None):
                op = payload.get("op")
                if op == "status":
                    return {"ok": True, "pid": 2222}
                if op == "audio_start":
                    seen_audio_pipes.append(pipe)
                return {"ok": True}

            be_clean = _FakeWasapiBackend([
                {"device_id": "render0", "session_instance_id": "c1", "pid": 1111, "muted": False},
                {"device_id": "render0", "session_instance_id": "c2", "pid": 2222, "muted": False},
            ])
            with mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", be_clean), \
                 mock.patch.object(host, "_process_tree", side_effect=lambda p: [p]), \
                 mock.patch.object(host, "_query_process_cmdline_checked", return_value=("", "game.exe", True)), \
                 mock.patch.object(host, "pipe_rpc", side_effect=pid_check_rpc):
                self.assertEqual(
                    host.main(["--pid", "1111", "--pipe", r"\\.\pipe\ue4ss_capture_2222", "audio-start", "-o", wav_p]),
                    1, "--pid A --pipe capture_B mismatch must be rejected!",
                )
                self.assertEqual(
                    host.main(["--pid", "1111", "--pipe", r"\\.\pipe\custom_B", "audio-start", "-o", wav_p]),
                    1, "--pid A --pipe custom_B (server pid B) must be rejected!",
                )
                self.assertEqual(seen_audio_pipes, [], "Conflicting --pid/--pipe must never send audio_start!")
                self.assertEqual(
                    host.main(["--pid", "2222", "--pipe", r"\\.\pipe\custom_B", "audio-start", "-o", wav_p]),
                    0, "Matching --pid 2222 --pipe custom_B (server pid 2222) should succeed",
                )

            # Fail-closed when _query_process_cmdline_checked returns cmdline_ok=False
            with mock.patch.object(host, "_query_process_cmdline_checked", return_value=("", "", False)):
                with self.assertRaises(host.CaptureError):
                    host.validate_audio_capture_preconditions(
                        capture_audio=True, target_pid=4321, backend=be_clean, pids={4321},
                    )
            # Genuine readable empty cmdline (cmdline_ok=True) passes when unmuted
            with mock.patch.object(host, "_query_process_cmdline_checked", return_value=("", "", True)), \
                 mock.patch.object(host, "_process_tree", return_value=[2222]):
                res_empty = host.validate_audio_capture_preconditions(
                    capture_audio=True, target_pid=2222, backend=be_clean, pids={2222},
                )
                self.assertTrue(res_empty["ok"])

            # Cross-process ancestor session: apply/restore never mutates ancestor; precheck reports unverified clue & rejects muted
            be_cross = _FakeWasapiBackend([
                {"device_id": "render0", "session_instance_id": "anc", "pid": 9000, "muted": True, "cross_process": True, "creator_is_ancestor": True},
                {"device_id": "render0", "session_instance_id": "tgt", "pid": 2222, "muted": False},
            ])
            snap_cross, changed_cross = host.set_process_audio_mute(2222, True, backend=be_cross, pids={2222})
            self.assertEqual([c["pid"] for c in changed_cross], [2222])
            host.restore_process_audio_mute(snap_cross, backend=be_cross, pids={2222})
            with self.assertRaises(host.CaptureError) as cm_cross:
                host.validate_audio_capture_preconditions(
                    capture_audio=True, target_pid=2222, target_cmdline="game.exe", backend=be_cross, pids={2222},
                )
            self.assertIn("unverified cross-process", str(cm_cross.exception).lower())
            be_cross.sessions[0]["muted"] = False
            ok_cross = host.validate_audio_capture_preconditions(
                capture_audio=True, target_pid=2222, target_cmdline="game.exe", backend=be_cross, pids={2222},
            )
            self.assertTrue(ok_cross["ok"] and len(ok_cross["unverified_cross_process_sessions"]) == 1)

        # Candidate status timeout skips to next candidate, and Z-order/focus check rejects unverified background launches
        with tempfile.TemporaryDirectory() as td:
            dummy_exe = Path(td) / "MultiCandGame.exe"
            dummy_exe.write_bytes(b"MZ")
            fake_p = mock.MagicMock(pid=8800, **{"poll.return_value": None})

            def cand_rpc(pipe, payload, timeout_s=None):
                op = payload.get("op")
                if pipe.endswith("_8801") and op == "status":
                    raise host.CaptureError("Timed out on candidate 8801")
                if op == "status":
                    return {"ok": True, "pid": 8802, "hooks_installed": True, "swapchain_width": 1920}
                if op == "window_ctl" and payload.get("mode") == "unocclude_bottom":
                    return {"ok": True, "visible": True, "iconic": False, "foreground": False, "zorder_applied": True, "hwnd": 100}
                return {"ok": True, "visible": True, "iconic": False, "foreground": False}

            desktop = _FakeUser32({100: {"pid": 8802, "class": "UnrealWindow"},
                                   302: {"pid": 9000, "class": "External"}}, 302)
            with mock.patch.object(host, "_spawn_launch_process", return_value=fake_p), \
                 mock.patch.object(host._LaunchTree, "refresh", return_value=[8801, 8802]), \
                 mock.patch.object(host, "_pipe_availability", return_value="ready"), \
                 mock.patch.object(host, "_get_foreground_hwnd", return_value=302), \
                 mock.patch.object(host, "_window_state_file", return_value=Path(td) / "win.json"), \
                 mock.patch.object(host, "_window_api", return_value=desktop), \
                 mock.patch.object(host, "pipe_rpc", side_effect=cand_rpc):
                p_res, pid_res = host.launch_ue_game(str(dummy_exe), "", "background", wait_pipe_s=2.0)
                self.assertEqual(pid_res, 8802)
                self.assertTrue(p_res.endswith("_8802"))

            # Zero pushed windows AND no native zorder_applied confirmation must fail closed!
            def no_z_rpc(_pipe, payload, timeout_s=None):
                op = payload.get("op")
                if op == "status":
                    return {"ok": True, "pid": 8802, "hooks_installed": True, "swapchain_width": 1920}
                return {"ok": True, "foreground": False}

            with mock.patch.object(host, "_spawn_launch_process", return_value=fake_p), \
                 mock.patch.object(host._LaunchTree, "refresh", return_value=[8802]), \
                 mock.patch.object(host, "_pipe_availability", return_value="ready"), \
                 mock.patch.object(host, "_push_pid_windows_to_bottom", return_value=0), \
                 mock.patch.object(host, "pipe_rpc", side_effect=no_z_rpc):
                with self.assertRaises(host.CaptureError):
                    host.launch_ue_game(str(dummy_exe), "", "background", wait_pipe_s=1.0)

            # The desktop was external before launch. The game won focus
            # and the foreground lock then rejected the host's restore.
            with mock.patch.object(host, "_spawn_launch_process", return_value=fake_p), \
                 mock.patch.object(host._LaunchTree, "refresh", return_value=[8802]), \
                 mock.patch.object(host, "_pipe_availability", return_value="ready"), \
                 mock.patch.object(host, "_get_foreground_hwnd", side_effect=lambda: desktop.GetForegroundWindow()), \
                 mock.patch.object(host, "_window_api", return_value=desktop), \
                 mock.patch.object(host, "pipe_rpc", side_effect=cand_rpc):
                desktop.fg_hwnd = 100
                desktop.foreground_samples = [302]
                with self.assertRaisesRegex(host.CaptureError, "fg_restore_ok.*False"):
                    host.launch_ue_game(str(dummy_exe), "", "background", wait_pipe_s=0.4)
                self.assertIn(302, desktop.setfg_calls)
                desktop.fg_hwnd = 302

            # Cross-thread window_ctl Z-order reporting and hidden-window fail-closed checks:
            # 1) Cross-thread pipe `window_ctl` truthfully reports `zorder_applied=False`, and host `pushed_sync > 0` MUST SUCCEED!
            def cross_thread_zorder_rpc(pipe, payload, timeout_s=None):
                op = payload.get("op")
                if op == "status":
                    return {"ok": True, "pid": 8802, "hooks_installed": True, "swapchain_width": 1920}
                if op == "window_ctl" and payload.get("mode") == "unocclude_bottom":
                    return {"ok": True, "visible": True, "iconic": False, "foreground": False, "zorder_applied": False, "hwnd": 100}
                return {"ok": True, "visible": True, "iconic": False, "foreground": False, "hwnd": 100}

            with mock.patch.object(host, "_spawn_launch_process", return_value=fake_p), \
                 mock.patch.object(host._LaunchTree, "refresh", return_value=[8802]), \
                 mock.patch.object(host, "_pipe_availability", return_value="ready"), \
                 mock.patch.object(host, "_get_foreground_hwnd", return_value=302), \
                 mock.patch.object(host, "_window_state_file", return_value=Path(td) / "win.json"), \
                 mock.patch.object(host, "_window_api", return_value=desktop), \
                 mock.patch.object(host, "pipe_rpc", side_effect=cross_thread_zorder_rpc):
                p_cross, pid_cross = host.launch_ue_game(str(dummy_exe), "", "background", wait_pipe_s=0.4)
                self.assertEqual(pid_cross, 8802)
                self.assertTrue(p_cross.endswith("_8802"))

            # 2) Hidden target window (visible=False) + pushed_sync==0 MUST fail closed EVEN IF window_ctl says zorder_applied=True!
            def hidden_async_rpc(pipe, payload, timeout_s=None):
                op = payload.get("op")
                if pipe.endswith("_8801") and op == "status":
                    raise host.CaptureError("Timed out on candidate 8801")
                if op == "status":
                    return {"ok": True, "pid": 8802, "hooks_installed": True, "swapchain_width": 1920}
                if op == "window_ctl" and payload.get("mode") == "unocclude_bottom":
                    return {"ok": True, "visible": False, "iconic": False, "foreground": False, "zorder_applied": True, "hwnd": 100}
                return {"ok": True, "visible": False, "iconic": False, "foreground": False}

            with mock.patch.object(host, "_spawn_launch_process", return_value=fake_p), \
                 mock.patch.object(host._LaunchTree, "refresh", return_value=[8801, 8802]), \
                 mock.patch.object(host, "_pipe_availability", return_value="ready"), \
                 mock.patch.object(host, "_push_pid_windows_to_bottom", return_value=0), \
                 mock.patch.object(host, "pipe_rpc", side_effect=hidden_async_rpc):
                with self.assertRaises(host.CaptureError):
                    host.launch_ue_game(str(dummy_exe), "", "background", wait_pipe_s=0.35)

            # Rejected retries and consecutive mute-boot baseline preservation:
            # 1) Rejected retry while an active recording holds `--mute-boot` MUST NOT unmute or delete snapshot (both direct active status AND race)!
            # 2) Consecutive `--mute-boot start` runs after completion MUST preserve first-run GetMute()=False snapshot!
            be_repeat = _FakeWasapiBackend([
                {"device_id": "render0", "session_instance_id": "rep1", "pid": 4330, "muted": False},
            ])
            repeat_active = [False]
            repeat_race_status_idle = [False]

            def repeat_rpc(_pipe, payload, timeout_s=None):
                op = payload.get("op")
                if op == "status":
                    if repeat_race_status_idle[0]:
                        return {"ok": True, "pid": 4330, "recording": False, "state": "idle"}
                    return {
                        "ok": True,
                        "pid": 4330,
                        "recording": repeat_active[0],
                        "state": "recording" if repeat_active[0] else "idle",
                    }
                if op == "start":
                    if repeat_active[0]:
                        return {
                            "ok": False,
                            "error": "A recording session is still active or draining; wait for completion first.",
                        }
                    repeat_active[0] = True
                    return {"ok": True, "session_id": "rep_sid", "state": "recording"}
                if op == "stop":
                    repeat_active[0] = False
                    return {"ok": True, "session_id": "rep_sid", "recording": False, "state": "completed"}
                return {"ok": True}

            rep_snap = host._mute_state_file(4330)
            rep_snap.unlink(missing_ok=True)
            mp4_rep = Path(td) / "rep.mp4"
            mp4_rep.write_bytes(b"\x00\x00\x00\x18ftypmp42")
            try:
                with mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", be_repeat), \
                     mock.patch.object(host, "_process_tree", return_value=[4330]), \
                     mock.patch.object(host, "_query_process_cmdline_checked", return_value=("", "game.exe", True)), \
                     mock.patch.object(host, "pipe_rpc", side_effect=repeat_rpc), \
                     mock.patch.object(host, "probe_video_file", return_value={"streams": [{"codec_type": "video"}]}), \
                     mock.patch.object(host, "_verify_completed_session", return_value=(True, "")):
                    self.assertEqual(host.main(["--pid", "4330", "--mute-boot", "start", "--duration", "1", "-o", str(mp4_rep)]), 0)
                    self.assertTrue(be_repeat.sessions[0]["muted"])
                    self.assertFalse(host._load_mute_snapshot_file(4330)[("render0", "rep1", 4330)])

                    # Active retry (status says recording) -> fails exit 1, preserves muted=True AND snapshot on disk!
                    self.assertEqual(host.main(["--pid", "4330", "--mute-boot", "start", "-o", str(mp4_rep)]), 1)
                    self.assertTrue(be_repeat.sessions[0]["muted"], "Rejected retry MUST NOT unmute active session!")
                    self.assertTrue(rep_snap.exists(), "Rejected retry MUST NOT delete active snapshot!")
                    self.assertFalse(host._load_mute_snapshot_file(4330)[("render0", "rep1", 4330)])

                    # Race retry (initial status appeared idle, start returned "still active") -> MUST NOT unmute or unlink!
                    repeat_race_status_idle[0] = True
                    self.assertEqual(host.main(["--pid", "4330", "--mute-boot", "start", "-o", str(mp4_rep)]), 1)
                    repeat_race_status_idle[0] = False
                    self.assertTrue(be_repeat.sessions[0]["muted"], "Race retry rejected by start MUST NOT unmute active session!")
                    self.assertTrue(rep_snap.exists(), "Race retry rejected by start MUST NOT delete active snapshot!")

                    # `--mute-until-record --capture-audio start` race against active non-audio session B:
                    # Even if initial status appeared completed before Process B won the race, rejected retry A MUST re-mute B & preserve snapshot!
                    def mute_until_race_rpc(_pipe, payload, timeout_s=None):
                        op = payload.get("op")
                        if op == "status":
                            return {"ok": True, "pid": 4330, "recording": False, "state": "completed"}
                        if op == "start":
                            return {
                                "ok": False,
                                "error": "A recording session is still active or draining; wait for completion first.",
                            }
                        return {"ok": True}

                    with mock.patch.object(host, "pipe_rpc", side_effect=mute_until_race_rpc):
                        self.assertEqual(
                            host.main(["--pid", "4330", "--mute-until-record", "start", "--capture-audio", "-o", str(mp4_rep)]),
                            1,
                        )
                    self.assertTrue(be_repeat.sessions[0]["muted"], "Rejected `--mute-until-record` race against muted B MUST re-mute B!")
                    self.assertTrue(rep_snap.exists(), "Rejected `--mute-until-record` race against muted B MUST preserve snapshot on disk!")
                    self.assertFalse(host._load_mute_snapshot_file(4330)[("render0", "rep1", 4330)])

                    # `--mute-until-record` race against an active audio-capturing session B2:
                    # When B2 won with `capture_audio=True` (unmuted), rejected retry A MUST NOT mute B2's live audio!
                    b2_calls = [0]

                    def mute_until_audio_b2_rpc(_pipe, payload, timeout_s=None):
                        op = payload.get("op")
                        if op == "status":
                            b2_calls[0] += 1
                            if b2_calls[0] <= 2:
                                return {"ok": True, "pid": 4330, "recording": False, "state": "completed"}
                            return {
                                "ok": True,
                                "pid": 4330,
                                "recording": True,
                                "state": "recording",
                                "capture_audio_active": True,
                                "audio": {"active": True},
                            }
                        if op == "start":
                            return {
                                "ok": False,
                                "error": "A recording session is still active or draining; wait for completion first.",
                            }
                        if op == "audio_start":
                            return {"ok": False, "error": "video_session_owns_audio"}
                        return {"ok": True}

                    for cmd_args in (
                        ["--pid", "4330", "--mute-until-record", "start", "--capture-audio", "-o", str(mp4_rep)],
                        ["--pid", "4330", "--mute-until-record", "audio-start", "-o", str(Path(td) / "aud.wav")],
                    ):
                        # Re-seed muted snapshot from completed Session 0
                        be_repeat.sessions[0]["muted"] = True
                        host._save_mute_snapshot_file(4330, {("render0", "rep1", 4330): False})
                        b2_calls[0] = 0
                        with mock.patch.object(host, "pipe_rpc", side_effect=mute_until_audio_b2_rpc):
                            self.assertEqual(host.main(cmd_args), 1)
                        self.assertFalse(
                            be_repeat.sessions[0]["muted"],
                            f"Rejected {cmd_args} MUST NOT re-mute active audio-capturing session B2!",
                        )
                        self.assertFalse(
                            rep_snap.exists(),
                            f"Stale snapshot after {cmd_args} unmuted for active audio B2 should be cleared!",
                        )

                    # Pipe-busy (`wait` holding pipe causing `status`/`audio_status` timeouts after `start` rejection):
                    # 1) Older/minimal rejection (no `capture_audio_active` flag) + timeout on cleanup probes -> MUST NOT blindly SetMute(True)!
                    # 2) Real DLL rejection carrying `"capture_audio_active": False` + timeout on cleanup probes -> STILL re-mutes B1 safely!
                    busy_calls = [0]

                    def busy_pipe_unknown_rpc(_pipe, payload, timeout_s=None):
                        op = payload.get("op")
                        if op == "status":
                            busy_calls[0] += 1
                            if busy_calls[0] <= 2:
                                return {"ok": True, "pid": 4330, "recording": False, "state": "completed"}
                            raise host.CaptureError("Connection deadline expired")
                        if op == "audio_status":
                            raise host.CaptureError("Connection deadline expired")
                        if op == "start":
                            return {
                                "ok": False,
                                "error": "A recording session is still active or draining; wait for completion first.",
                            }
                        return {"ok": True}

                    be_repeat.sessions[0]["muted"] = True
                    host._save_mute_snapshot_file(4330, {("render0", "rep1", 4330): False})
                    with mock.patch.object(host, "pipe_rpc", side_effect=busy_pipe_unknown_rpc):
                        self.assertEqual(
                            host.main(["--pid", "4330", "--mute-until-record", "start", "--capture-audio", "-o", str(mp4_rep)]),
                            1,
                        )
                    self.assertFalse(
                        be_repeat.sessions[0]["muted"],
                        "When cleanup probes time out under busy pipe, rejected retry MUST NOT blindly SetMute(True)!",
                    )

                    busy_b1_calls = [0]

                    def busy_pipe_non_audio_b1_rpc(_pipe, payload, timeout_s=None):
                        op = payload.get("op")
                        if op == "status":
                            busy_b1_calls[0] += 1
                            if busy_b1_calls[0] <= 2:
                                return {"ok": True, "pid": 4330, "recording": False, "state": "completed"}
                            raise host.CaptureError("Connection deadline expired")
                        if op == "audio_status":
                            raise host.CaptureError("Connection deadline expired")
                        if op == "start":
                            return {
                                "ok": False,
                                "recording": True,
                                "capture_audio_active": False,
                                "error": "A recording session is still active or draining; wait for completion first.",
                            }
                        return {"ok": True}

                    be_repeat.sessions[0]["muted"] = True
                    host._save_mute_snapshot_file(4330, {("render0", "rep1", 4330): False})
                    with mock.patch.object(host, "pipe_rpc", side_effect=busy_pipe_non_audio_b1_rpc):
                        self.assertEqual(
                            host.main(["--pid", "4330", "--mute-until-record", "start", "--capture-audio", "-o", str(mp4_rep)]),
                            1,
                        )
                    self.assertTrue(
                        be_repeat.sessions[0]["muted"],
                        "When start rejection explicitly carries capture_audio_active=False, busy pipe timeout still re-mutes B1!",
                    )
                    self.assertTrue(rep_snap.exists())

                    # Restore B1 muted state before final consecutive check & stop
                    be_repeat.sessions[0]["muted"] = True
                    host._save_mute_snapshot_file(4330, {("render0", "rep1", 4330): False})

                    # After session completes (idle), consecutive `--mute-boot start` still preserves initial False baseline
                    repeat_active[0] = False
                    self.assertEqual(host.main(["--pid", "4330", "--mute-boot", "start", "-o", str(mp4_rep)]), 0)
                    self.assertFalse(host._load_mute_snapshot_file(4330)[("render0", "rep1", 4330)],
                                     "Second `--mute-boot start` must NOT overwrite initial GetMute=False snapshot with True!")
                    self.assertEqual(host.main(["--pid", "4330", "stop", "--restore-mute"]), 0)
                    self.assertFalse(be_repeat.sessions[0]["muted"],
                                     "`stop --restore-mute` after consecutive mute-boot starts must unmute back to False!")
                    self.assertFalse(rep_snap.exists())
            finally:
                rep_snap.unlink(missing_ok=True)

    def test_deterministic_audio_cli_prechecks_and_zero_preset_delivery(self):
        # 1. Default `--audio-delivery wav` does NOT require `--audio-codec`, while `mux`/`both` fail-closed without explicit `--audio-codec`
        cli_no_codec = subprocess.run(
            [
                sys.executable, str(REPO_ROOT / "host" / "uecap_agent.py"),
                "start", "-o", "out.mp4", "--capture-audio", "--audio-delivery", "mux",
            ],
            capture_output=True, text=True, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        self.assertEqual(cli_no_codec.returncode, 1)
        self.assertIn("audio_codec_required_for_mux_delivery", cli_no_codec.stderr.lower())

        # 2. Raw PCM codec into `.mp4` fails closed before touching pipe
        cli_bad_pcm = subprocess.run(
            [
                sys.executable, str(REPO_ROOT / "host" / "uecap_agent.py"),
                "start", "-o", "out.mp4", "--capture-audio", "--audio-delivery", "mux", "--audio-codec", "pcm_s24le",
            ],
            capture_output=True, text=True, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        self.assertEqual(cli_bad_pcm.returncode, 1)
        self.assertIn("pcm_s24le", cli_bad_pcm.stderr.lower())

        # 3. Backend-aware `--mute-boot --allow-session-mute`:
        #    - Forbidden on loopback (`realtime` / `calibration`)
        #    - Permitted on upstream deterministic capture (while `-nosound` stays forbidden!)
        be_muted = _FakeWasapiBackend([
            {"device_id": "render0", "session_instance_id": "m1", "pid": 4400, "muted": True},
        ])
        with self.assertRaises(host.CaptureError):
            host.validate_audio_capture_preconditions(
                capture_audio=True, mute_boot=True, allow_session_mute=True,
                audio_mode="realtime", pacing="realtime",
                target_pid=4400, target_cmdline="game.exe", backend=be_muted, pids={4400},
            )
        det_ok = host.validate_audio_capture_preconditions(
            capture_audio=True, mute_boot=True, allow_session_mute=True,
            audio_mode="deterministic", pacing="game_tick",
            target_pid=4400, target_cmdline="game.exe", backend=be_muted, pids={4400},
        )
        self.assertTrue(det_ok["ok"])
        self.assertTrue(det_ok["session_mute_allowed_for_upstream"])
        self.assertEqual(det_ok["audio_backend_kind"], "upstream_deterministic")
        with self.assertRaises(host.CaptureError):
            host.validate_audio_capture_preconditions(
                capture_audio=True, mute_boot=True, allow_session_mute=True,
                audio_mode="deterministic", pacing="game_tick",
                target_pid=4400, target_cmdline="game.exe -nosound", backend=be_muted, pids={4400},
            )

        # 4. Default `audio_delivery == "wav"` verifies native WAV + `.audio.json` sidecar WITHOUT calling `mux_qpc_aligned_audio`!
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = Path(td) / "clean_video.mp4"
            out_wav = Path(td) / "clean_video.mp4.master.wav"
            out_json = Path(td) / "clean_video.mp4.audio.json"
            out_mp4.write_bytes(b"\x00\x00\x00\x18ftypmp42")
            out_wav.write_bytes(b"RIFF" + b"\x00" * 100)
            out_json.write_text(json.dumps({"ok": True, "tier": "tier1_verified_deterministic"}), encoding="utf-8")
            st_wav = {
                "session_audio": True,
                "pacing_mode": "game_tick",
                "audio_delivery": "wav",
                "audio_codec": "",
                "audio": {
                    "ok": True,
                    "backend": "virtual_wasapi",
                    "tier": "tier1_verified_deterministic",
                    "silent_due_to_session_mute": False,
                    "output_path": str(out_wav),
                    "sidecar_path": str(out_json),
                    "tracks": [{"wav_path": str(out_wav)}],
                },
            }
            with mock.patch.object(host, "_file_has_audio_stream", side_effect=lambda p: p.endswith(".wav")), \
                 mock.patch.object(host, "mux_qpc_aligned_audio") as mux_spy:
                ok_deliv, err_deliv = host._verify_session_audio_deliverables(st_wav, str(out_mp4))
                self.assertTrue(ok_deliv, err_deliv)
                self.assertFalse(st_wav["audio_muxed"])
                self.assertTrue(st_wav["audio_wav_verified"])
                mux_spy.assert_not_called()

            # `silent_due_to_session_mute` fails closed when `allow_session_mute` is not True!
            st_wav["audio"]["silent_due_to_session_mute"] = True
            ok_bad, _ = host._verify_session_audio_deliverables(st_wav, str(out_mp4))
            self.assertFalse(ok_bad)

            # With explicit `allow_session_mute=True` and degraded Tier 2 `ok=True`, host accepts the valid silent WAV!
            st_wav["allow_session_mute"] = True
            st_wav["audio"]["tier"] = "tier2_candidate_deterministic"
            with mock.patch.object(host, "_file_has_audio_stream", side_effect=lambda p: p.endswith(".wav")):
                ok_allowed_mute, err_am = host._verify_session_audio_deliverables(st_wav, str(out_mp4))
                self.assertTrue(ok_allowed_mute, err_am)

            # Tier 3 loopback host fallback mux refuses unverified tier without `allow_unverified_audio_mux=True`!
            st_t3 = {
                "session_audio": True,
                "pacing_mode": "realtime",
                "audio_delivery": "mux",
                "audio_codec": "aac",
                "allow_unverified_audio_mux": False,
                "audio": {
                    "ok": True,
                    "backend": "process_loopback",
                    "tier": "tier3_wallclock_reference",
                    "film_sync_verified": False,
                    "output_path": str(out_wav),
                },
            }
            with mock.patch.object(host, "_file_has_audio_stream", return_value=False):
                ok_t3, err_t3 = host._verify_session_audio_deliverables(st_t3, str(out_mp4))
                self.assertFalse(ok_t3)
                self.assertIn("refused_mux_of_unverified_audio_tier", err_t3)

        # 5. CLI pre-flight checks: `--audio-wav` == `--output` collision, Tier 3 `--audio-max-tier`, and Tier 3 unverified `mux`!
        cli_collide = subprocess.run(
            [
                sys.executable, str(REPO_ROOT / "host" / "uecap_agent.py"),
                "start", "-o", "same_path.mp4", "--capture-audio", "--audio-wav", "same_path.mp4",
            ],
            capture_output=True, text=True, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        self.assertEqual(cli_collide.returncode, 1)
        self.assertIn("audio_output_path_conflicts_with_video_output_path", cli_collide.stderr.lower())

        cli_t3_tier = subprocess.run(
            [
                sys.executable, str(REPO_ROOT / "host" / "uecap_agent.py"),
                "start", "-o", "out.mp4", "--capture-audio", "--audio-mode", "realtime", "--audio-max-tier", "tier1",
            ],
            capture_output=True, text=True, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        self.assertEqual(cli_t3_tier.returncode, 1)
        self.assertIn("audio_tier_exceeds_max_tier", cli_t3_tier.stderr.lower())

        cli_t3_mux = subprocess.run(
            [
                sys.executable, str(REPO_ROOT / "host" / "uecap_agent.py"),
                "start", "-o", "out.mp4", "--capture-audio", "--audio-mode", "realtime",
                "--audio-delivery", "mux", "--audio-codec", "aac",
            ],
            capture_output=True, text=True, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        self.assertEqual(cli_t3_mux.returncode, 1)
        self.assertIn("refused_mux_of_unverified_audio_tier", cli_t3_mux.stderr.lower())

        # `--audio-codec copy` must fail closed before touching pipe
        cli_copy_codec = subprocess.run(
            [
                sys.executable, str(REPO_ROOT / "host" / "uecap_agent.py"),
                "start", "-o", "out.mp4", "--capture-audio", "--audio-delivery", "mux", "--audio-codec", "copy",
            ],
            capture_output=True, text=True, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        self.assertEqual(cli_copy_codec.returncode, 1)
        self.assertIn("unsupported_audio_codec_copy_requires_explicit_encode_codec", cli_copy_codec.stderr.lower())

    def test_slow_start_timeout_reconciles_orphan_without_stopping_foreign_session(self):
        """Regression: slow cold-start RPC > timeout stops ONLY our own orphan session and leaves foreign sessions intact."""
        # 1. Default cold-start budgets & invalid `--start-timeout` validation
        self.assertGreaterEqual(host._default_rpc_timeout_s({"op": "start"}), 60.0)
        self.assertGreaterEqual(host._default_rpc_timeout_s({"op": "start", "engine_ack_timeout_ms": 30000}), 75.0)
        self.assertGreaterEqual(host._default_start_reconcile_timeout_s({"op": "start"}), 60.0)
        self.assertGreaterEqual(host._default_start_reconcile_timeout_s({"op": "start", "engine_ack_timeout_ms": 30000}), 75.0)
        self.assertEqual(host._default_rpc_timeout_s({"op": "audio_start"}), 30.0)
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = str(Path(td) / "slow_start_test.mp4")
            err_bad_t = mock.MagicMock()
            with mock.patch("sys.stderr", err_bad_t):
                self.assertEqual(
                    host.main(["--pipe", rf"\\.\pipe\uecap_slow_start_bad_{uuid.uuid4().hex}", "start", "-o", out_mp4, "--start-timeout", "0"]),
                    1,
                )

            class _SlowStartNamedPipeServer:
                """Single-instance Win32 Named Pipe server faithfully mirroring C++ PipeServerThreadProc."""

                def __init__(self) -> None:
                    self.pipe_name = rf"\\.\pipe\uecap_slow_start_{uuid.uuid4().hex}"
                    self.stop_evt = threading.Event()
                    self.ready_evt = threading.Event()
                    self.lock = threading.Lock()
                    self.recording = False
                    self.state = "idle"
                    self.session_id = 0
                    self.request_id = ""
                    self.capture_audio_active = False
                    self.next_start_delay_s = 0.0
                    self.next_start_state = "recording"
                    self.pre_start_completed_status_count = 0
                    self.fail_next_wait_disconnect = False
                    self.toctou_swap_after_status: dict | None = None
                    self.rpcs: list[dict] = []
                    self.stop_rpcs: list[dict] = []
                    self.thread = threading.Thread(target=self._run, daemon=True)

                def start(self) -> None:
                    self.thread.start()
                    assert self.ready_evt.wait(3.0), "mock named pipe server failed to start"

                def close(self) -> None:
                    self.stop_evt.set()
                    try:
                        host.pipe_rpc(self.pipe_name, {"op": "_quit_slow_start_test"}, timeout_s=0.5)
                    except Exception:
                        pass
                    self.thread.join(timeout=3.0)

                def _handle(self, req: dict) -> dict:
                    op = req.get("op")
                    with self.lock:
                        self.rpcs.append(dict(req))
                    if op == "_quit_slow_start_test":
                        self.stop_evt.set()
                        return {"ok": True}
                    if op == "start":
                        with self.lock:
                            delay_s = self.next_start_delay_s
                            self.next_start_delay_s = 0.0
                            start_state = self.next_start_state
                            self.next_start_state = "recording"
                        if delay_s > 0:
                            time.sleep(delay_s)
                        with self.lock:
                            if self.recording or self.state in ("starting", "recording", "draining"):
                                return {
                                    "ok": False,
                                    "recording": True,
                                    "capture_audio_active": self.capture_audio_active,
                                    "error": "A recording session is still active or draining; wait for completion first.",
                                }
                            self.session_id += 1
                            self.state = start_state
                            self.recording = (start_state == "recording")
                            self.request_id = str(req.get("request_id") or req.get("client_request_id") or "")
                            self.capture_audio_active = bool(req.get("capture_audio"))
                            return {
                                "ok": True,
                                "recording": self.recording,
                                "state": self.state,
                                "session_id": self.session_id,
                                "request_id": self.request_id,
                                "output_path": str(req.get("output_path") or ""),
                            }
                    if op == "wait":
                        with self.lock:
                            if self.fail_next_wait_disconnect:
                                self.fail_next_wait_disconnect = False
                                return None
                            return {
                                "ok": True,
                                "pid": os.getpid(),
                                "recording": self.recording,
                                "state": self.state,
                                "session_id": self.session_id,
                                "request_id": self.request_id,
                                "capture_audio_active": self.capture_audio_active,
                            }
                    if op == "status":
                        with self.lock:
                            if self.pre_start_completed_status_count > 0:
                                self.pre_start_completed_status_count -= 1
                                return {
                                    "ok": True,
                                    "pid": os.getpid(),
                                    "recording": False,
                                    "state": "completed",
                                    "session_id": 0,
                                    "request_id": "",
                                    "capture_audio_active": False,
                                }
                            resp = {
                                "ok": True,
                                "pid": os.getpid(),
                                "recording": self.recording,
                                "state": self.state,
                                "session_id": self.session_id,
                                "request_id": self.request_id,
                                "capture_audio_active": self.capture_audio_active,
                            }
                            if self.toctou_swap_after_status is not None and self.request_id:
                                swap = self.toctou_swap_after_status
                                self.toctou_swap_after_status = None
                                self.session_id = int(swap["session_id"])
                                self.request_id = str(swap["request_id"])
                                self.recording = bool(swap.get("recording", True))
                                self.state = str(swap.get("state", "recording"))
                                self.capture_audio_active = bool(swap.get("capture_audio_active", False))
                            return resp
                    if op == "stop":
                        with self.lock:
                            self.stop_rpcs.append(dict(req))
                            exp_req = str(req.get("expected_request_id") or req.get("request_id") or "")
                            exp_sid = int(req.get("expected_session_id") or req.get("session_id") or 0)
                            if (exp_req and exp_req != self.request_id) or (exp_sid and exp_sid != self.session_id):
                                return {
                                    "ok": False,
                                    "owner_mismatch": True,
                                    "recording": self.recording,
                                    "state": self.state,
                                    "session_id": self.session_id,
                                    "request_id": self.request_id,
                                    "capture_audio_active": self.capture_audio_active,
                                    "error": "active_session_owner_mismatch",
                                }
                            self.recording = False
                            self.state = "completed"
                            self.capture_audio_active = False
                            return {
                                "ok": True,
                                "recording": False,
                                "state": "completed",
                                "session_id": self.session_id,
                                "request_id": self.request_id,
                            }
                    return {"ok": True}

                def _run(self) -> None:
                    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
                    k32.CreateNamedPipeW.argtypes = [
                        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD,
                        wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                    ]
                    k32.CreateNamedPipeW.restype = wintypes.HANDLE
                    k32.ConnectNamedPipe.argtypes = [wintypes.HANDLE, wintypes.LPVOID]
                    k32.ConnectNamedPipe.restype = wintypes.BOOL
                    k32.ReadFile.argtypes = [
                        wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
                        ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID,
                    ]
                    k32.WriteFile.argtypes = [
                        wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
                        ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID,
                    ]
                    k32.WriteFile.restype = wintypes.BOOL
                    k32.FlushFileBuffers.argtypes = [wintypes.HANDLE]
                    k32.FlushFileBuffers.restype = wintypes.BOOL
                    k32.DisconnectNamedPipe.argtypes = [wintypes.HANDLE]
                    k32.CloseHandle.argtypes = [wintypes.HANDLE]

                    buf = ctypes.create_string_buffer(65536)
                    while not self.stop_evt.is_set():
                        h = k32.CreateNamedPipeW(self.pipe_name, 3, 4 | 2 | 0, 4, 65536, 65536, 200, None)
                        if h in (host.INVALID_HANDLE_VALUE, None):
                            time.sleep(0.02)
                            continue
                        self.ready_evt.set()
                        try:
                            connected = bool(k32.ConnectNamedPipe(h, None)) or ctypes.get_last_error() == 535
                            if not connected:
                                continue
                            nread = wintypes.DWORD(0)
                            if k32.ReadFile(h, buf, len(buf), ctypes.byref(nread), None) and nread.value > 0:
                                req = json.loads(buf.raw[: nread.value].decode("utf-8"))
                                resp = self._handle(req)
                                if resp is not None:
                                    data = json.dumps(resp).encode("utf-8")
                                    nwr = wintypes.DWORD(0)
                                    if k32.WriteFile(h, data, len(data), ctypes.byref(nwr), None):
                                        k32.FlushFileBuffers(h)
                        finally:
                            k32.DisconnectNamedPipe(h)
                            k32.CloseHandle(h)

            srv = _SlowStartNamedPipeServer()
            srv.start()
            try:
                # Scenario A: Both `record` and `start` with slow server `start` (> `--start-timeout 0.18s`):
                # server completes startup after timeout, host reconciles by `request_id`, stops ONLY our orphan,
                # leaves server idle (`recording == False`), and immediate next `start` succeeds (`rc == 0`)!
                for subcmd in ("record", "start"):
                    srv.rpcs.clear()
                    srv.stop_rpcs.clear()
                    srv.recording = False
                    srv.state = "idle"
                    srv.next_start_delay_s = 0.45

                    args = ["--pipe", srv.pipe_name, subcmd, "-o", out_mp4, "--start-timeout", "0.18"]
                    if subcmd == "record":
                        args += ["--duration", "5"]
                    import io as _io
                    err_buf = _io.StringIO()
                    out_buf = _io.StringIO()
                    observed_reconcile_budgets: list[float] = []
                    real_reconcile = host.reconcile_timed_out_start

                    def spy_reconcile(*r_args, **r_kwargs):
                        observed_reconcile_budgets.append(float(r_kwargs.get("reconcile_timeout_s", 0.0)))
                        return real_reconcile(*r_args, **r_kwargs)

                    with mock.patch.object(host, "reconcile_timed_out_start", side_effect=spy_reconcile), \
                         mock.patch("sys.stdout", out_buf), mock.patch("sys.stderr", err_buf):
                        rc = host.main(args)
                    self.assertEqual(rc, 1, (subcmd, err_buf.getvalue()))
                    self.assertEqual(len(observed_reconcile_budgets), 1)
                    self.assertGreaterEqual(
                        observed_reconcile_budgets[0],
                        60.0,
                        f"Short --start-timeout MUST NOT shrink post-write reconciliation budget: {observed_reconcile_budgets}",
                    )
                    self.assertIn("stopped late-started orphan session", err_buf.getvalue())
                    self.assertFalse(srv.recording, f"{subcmd} left an orphan recording session active!")
                    self.assertEqual(len(srv.stop_rpcs), 1, srv.stop_rpcs)
                    start_req_sent = [r for r in srv.rpcs if r.get("op") == "start"][-1]
                    self.assertEqual(srv.stop_rpcs[0].get("expected_request_id"), start_req_sent["request_id"])
                    self.assertEqual(srv.stop_rpcs[0].get("expected_session_id"), srv.session_id)

                    # Immediate follow-up `start` MUST NOT be rejected by a stale orphan session
                    out_next = _io.StringIO()
                    err_next = _io.StringIO()
                    with mock.patch("sys.stdout", out_next), mock.patch("sys.stderr", err_next):
                        rc_next = host.main(["--pipe", srv.pipe_name, "start", "-o", out_mp4])
                    self.assertEqual(rc_next, 0, (subcmd, err_next.getvalue()))
                    self.assertTrue(srv.recording)

                # Scenario B: Foreign session already active when our `start` times out -> MUST NOT send `stop`
                # and MUST preserve foreign audio-capturing session unmuted under `--mute-until-record`!
                srv.rpcs.clear()
                srv.stop_rpcs.clear()
                srv.recording = True
                srv.state = "recording"
                srv.session_id = 77
                srv.request_id = "foreign_req_77"
                srv.capture_audio_active = True
                srv.next_start_delay_s = 0.45

                be_foreign = _FakeWasapiBackend([{"device_id": "render0", "session_instance_id": "f77", "pid": os.getpid(), "muted": False}])
                err_b = _io.StringIO()
                with mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", be_foreign), \
                     mock.patch.object(host, "_process_tree", return_value=[os.getpid()]), \
                     mock.patch("sys.stderr", err_b):
                    rc_b = host.main([
                        "--pipe", srv.pipe_name, "record", "-o", out_mp4,
                        "--start-timeout", "0.18", "--duration", "5",
                    ])
                self.assertEqual(rc_b, 1, err_b.getvalue())
                self.assertIn("belongs to another request; left untouched", err_b.getvalue())
                err_b_json = json.loads(err_b.getvalue())
                self.assertTrue(err_b_json.get("owner_mismatch"), err_b_json)
                self.assertTrue(err_b_json.get("foreign_active"), err_b_json)
                self.assertEqual(err_b_json.get("session_id"), 77, err_b_json)
                self.assertEqual(len(srv.stop_rpcs), 0, f"Timed-out start illegally stopped foreign session: {srv.stop_rpcs}")
                self.assertTrue(srv.recording and srv.session_id == 77 and srv.request_id == "foreign_req_77")
                self.assertFalse(be_foreign.sessions[0]["muted"])

                # Scenario B2: `--mute-until-record --capture-audio` timeout race against foreign active session:
                #   (a) foreign session captures audio (`capture_audio_active=True`) -> MUST stay unmuted & clear stale snapshot;
                #   (b) foreign session is video-only (`capture_audio_active=False`) -> MUST re-mute & preserve snapshot!
                snap_b2 = host._mute_state_file(os.getpid())
                for foreign_sid, foreign_cap_audio, expect_remuted, expect_snap_kept in (
                    (77, True, False, False),
                    (78, False, True, True),
                ):
                    srv.rpcs.clear()
                    srv.stop_rpcs.clear()
                    srv.recording = True
                    srv.state = "recording"
                    srv.session_id = foreign_sid
                    srv.request_id = f"foreign_req_{foreign_sid}"
                    srv.capture_audio_active = foreign_cap_audio
                    srv.next_start_delay_s = 0.45
                    srv.pre_start_completed_status_count = 2
                    snap_b2.unlink(missing_ok=True)
                    be_b2 = _FakeWasapiBackend(
                        [{"device_id": "render0", "session_instance_id": f"f{foreign_sid}", "pid": os.getpid(), "muted": True}]
                    )
                    host._save_mute_snapshot_file(os.getpid(), {("render0", f"f{foreign_sid}", os.getpid()): False})
                    try:
                        err_b2 = _io.StringIO()
                        with mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", be_b2), \
                             mock.patch.object(host, "_process_tree", return_value=[os.getpid()]), \
                             mock.patch.object(host, "_query_process_cmdline_checked", return_value=("", "game.exe", True)), \
                             mock.patch("sys.stderr", err_b2):
                            rc_b2 = host.main([
                                "--pipe", srv.pipe_name, "--mute-until-record",
                                "start", "--capture-audio", "-o", out_mp4, "--start-timeout", "0.18",
                            ])
                        self.assertEqual(rc_b2, 1, (foreign_sid, err_b2.getvalue()))
                        self.assertEqual(len(srv.stop_rpcs), 0, (foreign_sid, srv.stop_rpcs))
                        self.assertTrue(srv.recording and srv.session_id == foreign_sid)
                        self.assertEqual(be_b2.sessions[0]["muted"], expect_remuted, (foreign_sid, be_b2.sessions))
                        self.assertEqual(snap_b2.exists(), expect_snap_kept, (foreign_sid, snap_b2))
                    finally:
                        snap_b2.unlink(missing_ok=True)

                # Scenario C: TOCTOU race between reconciliation `status` (sees our req) and `stop` (foreign session 11 took over)
                srv.rpcs.clear()
                srv.stop_rpcs.clear()
                srv.recording = False
                srv.state = "idle"
                srv.session_id = 9
                srv.request_id = ""
                srv.capture_audio_active = False
                srv.next_start_delay_s = 0.45
                srv.toctou_swap_after_status = {
                    "session_id": 11,
                    "request_id": "foreign_req_11",
                    "recording": True,
                    "state": "recording",
                    "capture_audio_active": True,
                }
                err_c = _io.StringIO()
                with mock.patch("sys.stderr", err_c):
                    rc_c = host.main([
                        "--pipe", srv.pipe_name, "record", "-o", out_mp4,
                        "--start-timeout", "0.18", "--duration", "5",
                    ])
                self.assertEqual(rc_c, 1, err_c.getvalue())
                self.assertIn("newer session was left untouched", err_c.getvalue())
                self.assertEqual(len(srv.stop_rpcs), 1)
                self.assertEqual(srv.stop_rpcs[0].get("expected_session_id"), 10)
                self.assertTrue(srv.recording and srv.session_id == 11 and srv.request_id == "foreign_req_11")

                # Scenario D: Post-start exception after `start` returned `ok: True` MUST stop our own session!
                srv.rpcs.clear()
                srv.stop_rpcs.clear()
                srv.recording = False
                srv.state = "idle"
                srv.session_id = 19
                srv.request_id = ""
                srv.capture_audio_active = False
                snap_path = host._mute_state_file(os.getpid())
                snap_path.unlink(missing_ok=True)
                be_post_fail = _FakeWasapiBackend(
                    [{"device_id": "render0", "session_instance_id": "pf1", "pid": os.getpid(), "muted": True}],
                    fail_on_restore=True,
                )
                host._save_mute_snapshot_file(os.getpid(), {("render0", "pf1", os.getpid()): False})
                try:
                    err_d = _io.StringIO()
                    with mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", be_post_fail), \
                         mock.patch.object(host, "_process_tree", return_value=[os.getpid()]), \
                         mock.patch("sys.stderr", err_d):
                        rc_d = host.main([
                            "--pipe", srv.pipe_name, "--mute-until-record",
                            "start", "-o", out_mp4,
                        ])
                    self.assertEqual(rc_d, 1, err_d.getvalue())
                    self.assertFalse(srv.recording, "Post-start unmute failure leaked an active orphan session!")
                    self.assertEqual(len(srv.stop_rpcs), 1, srv.stop_rpcs)
                    self.assertEqual(srv.stop_rpcs[0].get("expected_session_id"), 20)
                finally:
                    snap_path.unlink(missing_ok=True)

                # Scenario: `starting` GameThread ACK deadline timeout must stop our own session.
                srv.rpcs.clear()
                srv.stop_rpcs.clear()
                srv.recording = False
                srv.state = "idle"
                srv.session_id = 20
                srv.request_id = ""
                srv.capture_audio_active = False
                srv.next_start_state = "starting"
                real_monotonic = time.monotonic
                real_sleep = time.sleep
                mono_offset = [0.0]
                sleep_02_count = [0]

                def fake_monotonic():
                    return real_monotonic() + mono_offset[0]

                def fake_sleep(sec):
                    if abs(sec - 0.02) < 1e-6:
                        sleep_02_count[0] += 1
                        if sleep_02_count[0] >= 2:
                            mono_offset[0] += 10.0
                        return
                    real_sleep(sec)

                err_d2 = _io.StringIO()
                with mock.patch.object(host.time, "monotonic", side_effect=fake_monotonic), \
                     mock.patch.object(host.time, "sleep", side_effect=fake_sleep), \
                     mock.patch("sys.stderr", err_d2):
                    rc_d2 = host.main(["--pipe", srv.pipe_name, "start", "-o", out_mp4])
                self.assertEqual(rc_d2, 1, err_d2.getvalue())
                self.assertIn("GameThread acknowledgement deadline expired", err_d2.getvalue())
                self.assertFalse(srv.recording)
                self.assertEqual(srv.state, "completed")
                self.assertEqual(len(srv.stop_rpcs), 1, srv.stop_rpcs)
                start_d2_req = [r for r in srv.rpcs if r.get("op") == "start"][-1]
                self.assertEqual(srv.stop_rpcs[0].get("expected_request_id"), start_d2_req["request_id"])
                self.assertEqual(srv.stop_rpcs[0].get("expected_session_id"), 21)

                # Scenario: `record` `wait` loop exception must stop our own active session.
                srv.rpcs.clear()
                srv.stop_rpcs.clear()
                srv.recording = False
                srv.state = "idle"
                srv.session_id = 21
                srv.request_id = ""
                srv.capture_audio_active = False
                srv.next_start_state = "recording"
                srv.fail_next_wait_disconnect = True
                err_d3 = _io.StringIO()
                with mock.patch("sys.stderr", err_d3):
                    rc_d3 = host.main(["--pipe", srv.pipe_name, "record", "-o", out_mp4, "--duration", "5"])
                self.assertEqual(rc_d3, 1, err_d3.getvalue())
                self.assertFalse(srv.recording, "Exception in record wait loop leaked an active orphan session!")
                self.assertEqual(len(srv.stop_rpcs), 1, srv.stop_rpcs)
                start_d3_req = [r for r in srv.rpcs if r.get("op") == "start"][-1]
                self.assertEqual(srv.stop_rpcs[0].get("expected_request_id"), start_d3_req["request_id"])
                self.assertEqual(srv.stop_rpcs[0].get("expected_session_id"), 22)
            finally:
                srv.close()

    def test_real_window_predecessors_survive_partial_restore(self):
        u = host._window_api()
        u.CreateWindowExW.argtypes = [
            wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
            ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
            wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID,
        ]
        u.CreateWindowExW.restype = wintypes.HWND
        u.DestroyWindow.argtypes = [wintypes.HWND]

        def reference(title):
            hwnd = u.CreateWindowExW(0x08000080, "Static", title, 0x90000000,
                                     -32000, -32000, 16, 16, None, None, None, None)
            self.assertTrue(hwnd)
            self.addCleanup(u.DestroyWindow, hwnd)
            return hwnd

        head, tail = reference("Head"), reference("Tail")
        with tempfile.TemporaryDirectory() as td:
            script = Path(td) / "windows.py"
            script.write_text(_PIPE_CHILD_SCRIPT, encoding="utf-8")
            ready = Path(td) / "ready"
            child = subprocess.Popen([sys.executable, str(script), str(Path(td) / "env.json"),
                                      str(ready), "--siblings"], creationflags=subprocess.CREATE_NO_WINDOW)
            try:
                pipe = rf"\\.\pipe\ue4ss_capture_{child.pid}"
                q = host.pipe_rpc(pipe, {"op": "window_ctl", "mode": "query"}, timeout_s=5)
                main = q["hwnd"]
                a, b = q["siblings"]
                order = [head, main, a, b, tail]
                for prev, hwnd in zip(order, order[1:]):
                    self.assertTrue(u.IsWindowVisible(hwnd))
                    self.assertTrue(u.SetWindowPos(hwnd, prev, 0, 0, 0, 0, 0x0013))

                def visible_predecessors():
                    # Hidden IME popups travel with their owners. Independently
                    # check the visible chain on both sides of the target group.
                    result = []
                    for hwnd in order[1:]:
                        prev = u.GetWindow(hwnd, 3)
                        while prev and not u.IsWindowVisible(prev):
                            prev = u.GetWindow(prev, 3)
                        result.append(prev)
                    return result

                self.assertEqual(visible_predecessors(), order[:-1])

                def control(mode, expected):
                    out, err = io.StringIO(), io.StringIO()
                    with mock.patch("sys.stdout", out), mock.patch("sys.stderr", err):
                        rc = host.main(["--pid", str(child.pid), "window-ctl", "--mode", mode])
                    self.assertEqual(rc, expected, (out.getvalue(), err.getvalue()))
                    return json.loads((err if rc else out).getvalue())

                control("unocclude_bottom", 0)
                snap = host._WindowSnapshot(child.pid)
                self.assertNotIn(main, snap.windows)
                self.assertEqual([snap.windows[h]["previous"] for h in (a, b)], [main, a])
                u.ShowWindow(a, 0)  # SW_HIDE
                self.assertFalse(u.IsWindowVisible(a))
                first = control("restore", 1)
                self.assertEqual(set(first["host_window_restore"]["failed_hwnds"]), {a, b})
                u.ShowWindow(a, host.SW_SHOWNOACTIVATE)
                self.assertTrue(u.IsWindowVisible(a))
                control("restore", 0)
                self.assertEqual(visible_predecessors(), order[:-1])
                self.assertFalse(snap.path.exists())
                host.pipe_rpc(pipe, {"op": "quit_test"}, timeout_s=2)
                child.wait(timeout=5)
            finally:
                _terminate_child(child)

    def test_real_background_console_tree_and_zorder(self):
        pyw_exe = Path(sys.executable).with_name("pythonw.exe")
        self.assertTrue(pyw_exe.is_file(), f"Real AllocConsole test requires {pyw_exe}")
        u = ctypes.WinDLL("user32", use_last_error=True)
        u.CreateWindowExW.argtypes = [
            wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
            ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
            wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID,
        ]
        u.CreateWindowExW.restype = wintypes.HWND
        u.DestroyWindow.argtypes = [wintypes.HWND]
        u.IsWindowVisible.argtypes = u.IsIconic.argtypes = [wintypes.HWND]
        u.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
        u.GetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int]
        u.GetForegroundWindow.restype = wintypes.HWND
        u.GetClassNameW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
        u.GetWindow.argtypes = [wintypes.HWND, wintypes.UINT]
        u.GetWindow.restype = wintypes.HWND
        enum_cb = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
        u.EnumWindows.argtypes = [enum_cb, wintypes.LPARAM]

        def pid_of(hwnd):
            pid = wintypes.DWORD()
            u.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
            return pid.value

        # A non-activating, off-screen reference gives a real Z-order check
        # even on desktops without a foreground window.
        anchor = u.CreateWindowExW(0x08000080, "Static", "UECapReference", 0x90000000,
                                   -32000, -32000, 16, 16, None, None, None, None)
        self.assertTrue(anchor)
        self.addCleanup(u.DestroyWindow, anchor)
        self.assertTrue(u.IsWindowVisible(anchor))
        with tempfile.TemporaryDirectory() as td:
            script = Path(td) / "console_child.py"
            script.write_text(_PIPE_CHILD_SCRIPT, encoding="utf-8")
            info = Path(td) / "console.json"
            real_popen = subprocess.Popen
            spawned = []

            def launch_child(_cmd, **kwargs):
                child = real_popen([str(pyw_exe), str(script), str(Path(td) / "env.json"),
                                    str(Path(td) / "ready"), str(info)], **kwargs)
                spawned.append(child)
                return child

            try:
                with mock.patch.object(host, "_spawn_launch_process", side_effect=launch_child):
                    pipe, cpid = host.launch_ue_game(str(pyw_exe), "", "background", wait_pipe_s=8)
                    data = json.loads(info.read_text(encoding="utf-8"))
                    self.assertTrue(data["alloc_ok"], data)
                    self.assertEqual(data["con_class"], "ConsoleWindowClass", data)
                    self.assertFalse(data["con_visible_initial"], data)
                    gui, con = data["gui_hwnd"], data["con_hwnd"]
                    self.assertTrue(gui and con and gui != con, data)
                    self.assertTrue(u.IsWindowVisible(gui))
                    self.assertFalse(u.IsIconic(gui))
                    self.assertTrue(u.IsWindowVisible(con))
                    tree = set(host._process_tree(cpid))
                    self.assertIn(pid_of(gui), tree)
                    self.assertIn(pid_of(con), tree)
                    handles = []

                    @enum_cb
                    def collect(hwnd, _):
                        handles.append(hwnd)
                        return True

                    self.assertTrue(u.EnumWindows(collect, 0))
                    self.assertIn(gui, handles)
                    self.assertIn(con, handles, "A message-only console HWND cannot exercise the desktop")
                    fg = u.GetForegroundWindow()
                    if not fg:
                        time.sleep(0.1)
                        fg = u.GetForegroundWindow()
                    if fg:
                        self.assertNotIn(pid_of(fg), tree)
                    for hwnd in handles:
                        if pid_of(hwnd) not in tree or not u.IsWindowVisible(hwnd) or u.IsIconic(hwnd):
                            continue
                        buf = ctypes.create_unicode_buffer(256)
                        u.GetClassNameW(hwnd, buf, len(buf))
                        if buf.value in ("PseudoConsoleWindow", "IME", "MSCTFIME UI", "UECapDummyWndCls"):
                            continue
                        self.assertFalse(u.GetWindowLongW(hwnd, -20) & 8, f"Topmost {hwnd} ({buf.value})")
                        above = set()
                        prev = u.GetWindow(hwnd, 3)  # GW_HWNDPREV
                        while prev and prev not in above:
                            above.add(prev)
                            prev = u.GetWindow(prev, 3)
                        self.assertIn(anchor, above, f"{hwnd} ({buf.value}) still above reference")
                        if fg and u.IsWindowVisible(fg) and not u.IsIconic(fg):
                            self.assertIn(fg, above, f"{hwnd} ({buf.value}) still above foreground")
                    self.assertFalse(host._is_pid_foreground(tree))
                    snap = host._WindowSnapshot(cpid)
                    self.assertNotIn(gui, snap.windows)
                    self.assertIn(con, snap.windows)
                    self.assertTrue(host._restore_host_windows(cpid)["ok"])
                    self.assertFalse(u.IsIconic(con))
                    self.assertFalse(snap.path.exists())
                    host.pipe_rpc(pipe, {"op": "quit_test"}, timeout_s=2)
                    spawned[0].wait(timeout=5)
            finally:
                for child in spawned:
                    _terminate_child(child)


    def test_console_window_push_fg_release_and_protections(self):
        """Regression: target-tree ConsoleWindowClass is pushed/released without touching caller/external consoles or SwapChain."""
        real_windll = ctypes.WinDLL
        self_pid = os.getpid()
        base_windows = {
            101: {"pid": 7001, "class": "UnrealWindow", "visible": True, "iconic": False},
            102: {"pid": 7001, "class": "GLFW30", "visible": True, "iconic": False},
            103: {"pid": 7001, "class": "ConsoleWindowClass", "visible": True, "iconic": False},
            104: {"pid": 7001, "class": "PseudoConsoleWindow", "visible": True, "iconic": False},
            201: {"pid": self_pid, "class": "ConsoleWindowClass", "visible": True, "iconic": False},
            202: {"pid": 8001, "class": "ConsoleWindowClass", "visible": True, "iconic": False},
            301: {"pid": 9001, "class": "ConsoleWindowClass", "visible": True, "iconic": False},
            302: {"pid": 9001, "class": "Chrome_WidgetWin_1", "visible": True, "iconic": False},
        }

        def make_windll_patch(fake_u32):
            def _windll(name, *args, **kwargs):
                if str(name).lower() == "user32":
                    return fake_u32
                return real_windll(name, *args, **kwargs)
            return _windll

        # 2A: Foreground ConsoleWindowClass under Foreground Lock -> SW_MINIMIZE releases FG; caller/ancestor/external untouched
        fake_u32_a = _FakeUser32(base_windows, fg_hwnd=103, block_set_fg=True)
        diag_a: dict = {}
        with mock.patch.object(ctypes, "WinDLL", side_effect=make_windll_patch(fake_u32_a)), \
             mock.patch.object(host, "_get_caller_console_hwnd", return_value=201), \
             mock.patch.object(host, "_ancestor_pids", return_value={8001}):
            pushed_a = host._push_pid_windows_to_bottom(
                {7001, self_pid, 8001}, restore_fg_hwnd=302, sync_zorder=True, diag=diag_a
            )
        self.assertEqual(pushed_a, 3)
        self.assertEqual(set(diag_a["pushed_hwnds"]), {101, 102, 103})
        self.assertEqual(diag_a["failed_hwnds"], [])
        self.assertTrue(diag_a["console_fg_minimized"])
        self.assertEqual(diag_a["minimized_console_hwnds"], [103])
        self.assertTrue(diag_a["fg_restore_ok"])
        self.assertEqual(fake_u32_a.fg_hwnd, 302)
        touched_swp = {h for h, _, _ in fake_u32_a.swp_calls}
        self.assertTrue(touched_swp.isdisjoint({104, 201, 202, 301, 302}), f"Protected/external HWNDs touched: {touched_swp}")
        self.assertEqual(fake_u32_a.show_calls, [(103, host.SW_MINIMIZE, False)])
        self.assertFalse(fake_u32_a.windows[101]["iconic"], "UnrealWindow must NEVER be minimized")

        # 2B: Foreground ConsoleWindowClass with restore_fg_hwnd == 0 -> still minimized via SW_MINIMIZE to release FG
        fake_u32_b = _FakeUser32(base_windows, fg_hwnd=103, block_set_fg=True)
        diag_b: dict = {}
        with mock.patch.object(ctypes, "WinDLL", side_effect=make_windll_patch(fake_u32_b)), \
             mock.patch.object(host, "_get_caller_console_hwnd", return_value=201), \
             mock.patch.object(host, "_ancestor_pids", return_value={8001}):
            host._push_pid_windows_to_bottom({7001}, restore_fg_hwnd=0, sync_zorder=True, diag=diag_b)
        self.assertTrue(diag_b["console_fg_minimized"])
        self.assertEqual(fake_u32_b.show_calls, [(103, host.SW_MINIMIZE, False)])
        self.assertNotEqual(fake_u32_b.fg_hwnd, 103)

        # 2C: Foreground UnrealWindow under Foreground Lock -> MUST NOT minimize SwapChain window, fails fg_restore_ok
        fake_u32_c = _FakeUser32(base_windows, fg_hwnd=101, block_set_fg=True)
        diag_c: dict = {}
        with mock.patch.object(ctypes, "WinDLL", side_effect=make_windll_patch(fake_u32_c)), \
             mock.patch.object(host, "_get_caller_console_hwnd", return_value=201), \
             mock.patch.object(host, "_ancestor_pids", return_value={8001}):
            host._push_pid_windows_to_bottom({7001}, restore_fg_hwnd=302, sync_zorder=True, diag=diag_c)
        self.assertEqual(fake_u32_c.show_calls, [], "Non-console SwapChain window must NEVER be minimized")
        self.assertFalse(diag_c["console_fg_minimized"])
        self.assertTrue(diag_c["fg_restore_attempted"])
        self.assertFalse(diag_c["fg_restore_ok"])

        # 2D: Shared host console (caller_console_hwnd == 103 even if PID is 7001) -> strictly untouched!
        fake_u32_d = _FakeUser32(base_windows, fg_hwnd=103, block_set_fg=True)
        diag_d: dict = {}
        with mock.patch.object(ctypes, "WinDLL", side_effect=make_windll_patch(fake_u32_d)), \
             mock.patch.object(host, "_get_caller_console_hwnd", return_value=103), \
             mock.patch.object(host, "_ancestor_pids", return_value=set()):
            host._push_pid_windows_to_bottom({7001}, restore_fg_hwnd=302, sync_zorder=True, diag=diag_d)
        self.assertNotIn(103, diag_d["pushed_hwnds"])
        self.assertEqual(fake_u32_d.show_calls, [])

        # 2E: Attached mode where target ConsoleWindowClass was ALREADY foreground before command (restore_fg_hwnd == 103)
        #     -> MUST NOT treat target-tree restore_fg_hwnd as valid restore target; MUST minimize 103 to release FG!
        fake_u32_e = _FakeUser32(base_windows, fg_hwnd=103, block_set_fg=True)
        diag_e: dict = {}
        with mock.patch.object(ctypes, "WinDLL", side_effect=make_windll_patch(fake_u32_e)), \
             mock.patch.object(host, "_get_caller_console_hwnd", return_value=201), \
             mock.patch.object(host, "_ancestor_pids", return_value={8001}):
            host._push_pid_windows_to_bottom({7001}, restore_fg_hwnd=103, sync_zorder=True, diag=diag_e)
        self.assertTrue(diag_e["console_fg_minimized"])
        self.assertFalse(diag_e["fg_restore_attempted"])
        self.assertEqual(fake_u32_e.show_calls, [(103, host.SW_MINIMIZE, False)])
        self.assertEqual(fake_u32_e.fg_hwnd, 302)



class _FakeUser32:
    def __init__(self, windows: dict[int, dict], fg_hwnd: int, *, block_set_fg: bool = True) -> None:
        self.windows = {h: dict(meta) for h, meta in windows.items()}
        self.fg_hwnd = fg_hwnd
        self.order = list(windows)
        self.next_fg = 302
        self.foreground_samples = []
        self.block_set_fg = block_set_fg
        self.swp_calls: list[tuple[int, int, int]] = []
        self.show_calls: list[tuple[int, int, bool]] = []
        self.setfg_calls: list[int] = []
        self._wrap_argtypes()

    def _wrap_argtypes(self) -> None:
        for name in (
            "GetWindow", "EnumWindows", "GetWindowThreadProcessId", "IsWindowVisible", "IsIconic",
            "GetWindowLongW", "GetClassNameW", "GetPropW", "SetWindowPos", "ShowWindow",
            "ShowWindowAsync", "GetForegroundWindow", "IsWindow", "SetForegroundWindow",
        ):
            fn = getattr(self, name)
            # ctypes-compatible attributes on bound methods via wrapper object
            setattr(self, name, _CallableAttrWrapper(fn))

    @staticmethod
    def _h(hwnd) -> int:
        if hwnd is None:
            return 0
        if hasattr(hwnd, "value"):
            return int(hwnd.value or 0)
        return int(hwnd)

    def GetPropW(self, hwnd, key):
        return self.windows.get(self._h(hwnd), {}).get(key, 0)

    def EnumWindows(self, cb, lparam):
        for h in list(self.order):
            if not cb(h, lparam):
                break
        return 1

    def GetWindow(self, hwnd, cmd):
        h = self._h(hwnd)
        if cmd == 4:  # GW_OWNER
            return self.windows.get(h, {}).get("owner", 0)
        if h not in self.order or cmd not in (2, 3):
            return 0
        index = self.order.index(h)
        if cmd == 2:
            return self.order[index + 1] if index + 1 < len(self.order) else 0
        return self.order[index - 1] if index else 0

    def GetWindowThreadProcessId(self, hwnd, pid_ptr):
        h = self._h(hwnd)
        meta = self.windows.get(h)
        if pid_ptr is not None:
            pid_ptr._obj.value = int(meta["pid"]) if meta else 0
        return 1

    def IsWindow(self, hwnd):
        return 1 if self._h(hwnd) in self.windows else 0

    def IsWindowVisible(self, hwnd):
        meta = self.windows.get(self._h(hwnd))
        return 1 if (meta and meta.get("visible", True)) else 0

    def IsIconic(self, hwnd):
        meta = self.windows.get(self._h(hwnd))
        return 1 if (meta and meta.get("iconic", False)) else 0

    def GetWindowLongW(self, hwnd, idx):
        meta = self.windows.get(self._h(hwnd))
        return int(meta.get("exstyle", 0)) if meta else 0

    def GetClassNameW(self, hwnd, buf, _maxlen):
        meta = self.windows.get(self._h(hwnd))
        cls = meta["class"] if meta else ""
        buf.value = cls
        return len(cls)

    def SetWindowPos(self, hwnd, insert_after, _x, _y, _cx, _cy, flags):
        h = self._h(hwnd)
        ia = self._h(insert_after)
        self.swp_calls.append((h, ia, int(flags)))
        meta = self.windows.get(h)
        if not meta:
            return 0
        # Faithful Win32 behavior: HWND_BOTTOM + SWP_NOACTIVATE does NOT release foreground!
        if meta.get("fail_swp"):
            return 0
        if meta.get("ignore_swp") or (ia == host.HWND_TOP and meta.get("ignore_top")):
            return 1
        self.order.remove(h)
        if ia == host.HWND_BOTTOM:
            self.order.append(h)
            meta["exstyle"] = 0
        elif ia in (-1, -2, 0):
            if ia:
                meta["exstyle"] = 8 if ia == -1 else 0
            first_normal = sum(bool(self.windows[w].get("exstyle", 0) & 8) for w in self.order)
            self.order.insert(0 if meta.get("exstyle", 0) & 8 else first_normal, h)
        else:
            self.order.insert(self.order.index(ia) + 1, h)
        return 1

    def ShowWindow(self, hwnd, cmd):
        return self._do_show(hwnd, cmd, is_async=False)

    def ShowWindowAsync(self, hwnd, cmd):
        return self._do_show(hwnd, cmd, is_async=True)

    def _do_show(self, hwnd, cmd, *, is_async: bool):
        h = self._h(hwnd)
        self.show_calls.append((h, int(cmd), is_async))
        meta = self.windows.get(h)
        if not meta:
            return 0
        if int(cmd) == host.SW_MINIMIZE:
            meta["iconic"] = True
            # The next eligible top-level window may belong to the game.
            if self.fg_hwnd == h:
                self.fg_hwnd = self.next_fg
        elif int(cmd) == host.SW_SHOWNOACTIVATE:
            meta["iconic"] = False
        elif int(cmd) == 7:  # SW_SHOWMINNOACTIVE intentionally leaves fg unchanged (matching real Win32)
            meta["iconic"] = True
        return 1

    def GetForegroundWindow(self):
        if self.foreground_samples:
            return self.foreground_samples.pop(0)
        return self.fg_hwnd

    def SetForegroundWindow(self, hwnd):
        h = self._h(hwnd)
        self.setfg_calls.append(h)
        if self.block_set_fg:
            return 0
        if h in self.windows:
            self.fg_hwnd = h
            return 1
        return 0

class _CallableAttrWrapper:
    def __init__(self, fn):
        self._fn = fn
        self.argtypes = None
        self.restype = None

    def __call__(self, *args, **kwargs):
        return self._fn(*args, **kwargs)


class HostWindowTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.out = Path(tmp.name) / "take.mp4"
        self.state = Path(tmp.name) / "windows.json"
        self.u = _FakeUser32({
            102: {"pid": 7002, "class": "GLFW30"},
            103: {"pid": 7001, "class": "ConsoleWindowClass"},
            302: {"pid": 9000, "class": "External"},
            101: {"pid": 7001, "class": "UnrealWindow"},
            104: {"pid": 7001, "class": "IME"},
            105: {"pid": 7001, "class": "ConsoleWindowClass", "iconic": True},
            106: {"pid": 7001, "class": "Static", "visible": False},
        }, 103)
        self.requests = []
        self.tree = [7001, 7002]
        self.request_id = ""
        self.on_query = None
        self.sid = 48
        self.native_saved = None
        self.defer_restore = False
        self.pending_native_restore = None
        self.restore_on_stop = False
        self.complete_at_ack = False
        self.complete_before_push = False
        self.complete_on_query = False
        self.completed = False
        for name, options in (
            ("_window_api", {"return_value": self.u}),
            ("_get_foreground_hwnd", {"side_effect": self.u.GetForegroundWindow}),
            ("_get_caller_console_hwnd", {"return_value": 201}),
            ("_ancestor_pids", {"return_value": {8001}}),
            ("_process_tree", {"return_value": self.tree}),
            ("_process_created", {"side_effect": lambda pid: pid * 10}),
            ("_window_state_file", {"return_value": self.state}),
            ("_pipe_availability", {"return_value": "ready"}),
            ("pipe_rpc", {"side_effect": self.rpc}),
            ("probe_video_file", {"return_value": {"streams": [{"nb_read_frames": 1}]}}),
        ):
            patcher = mock.patch.object(host, name, **options)
            self.addCleanup(patcher.stop)
            patcher.start()
        tree_patcher = mock.patch.object(host._LaunchTree, "refresh", return_value=self.tree)
        self.addCleanup(tree_patcher.stop)
        tree_patcher.start()

    def native_window(self, mode, force=False):
        u = self.u
        flags = host.SWP_ASYNCWINDOWPOS | host.SWP_NOACTIVATE | host.SWP_NOMOVE | host.SWP_NOSIZE
        if mode == "unocclude_bottom" and (force or u.fg_hwnd != 101):
            if self.native_saved is None:
                self.native_saved = (u.GetWindow(101, 3), bool(u.GetWindowLongW(101, -20) & 8), u.IsIconic(101))
            if u.IsIconic(101):
                u.ShowWindowAsync(101, host.SW_SHOWNOACTIVATE)
            u.SetWindowPos(101, host.HWND_BOTTOM, 0, 0, 0, 0, flags | 0x0040)
        elif mode == "restore" and self.native_saved is not None:
            prev, topmost, was_iconic = self.native_saved
            self.native_saved = None

            def deliver_restore():
                if topmost:
                    u.SetWindowPos(101, host.HWND_TOPMOST, 0, 0, 0, 0, flags)
                same_band = u.IsWindow(prev) and bool(u.GetWindowLongW(prev, -20) & 8) == topmost
                after = prev if same_band else (host.HWND_TOPMOST if topmost else host.HWND_TOP)
                u.SetWindowPos(101, after, 0, 0, 0, 0, flags)
                if was_iconic:
                    u.ShowWindowAsync(101, host.SW_SHOWMINNOACTIVE)

            if self.defer_restore:
                self.pending_native_restore = deliver_restore
            else:
                deliver_restore()

    def rpc(self, pipe, req, timeout_s=None):
        self.requests.append(req)
        op = req["op"]
        if op == "status" and not self.request_id:
            return {"ok": True, "pid": 7001, "hooks_installed": True, "swapchain_width": 1920}
        if op == "status" and not (self.completed or self.complete_at_ack or self.complete_before_push):
            return {"ok": True, "pid": 7001, "session_id": self.sid, "request_id": self.request_id,
                    "recording": True, "state": "recording"}
        if op == "window_ctl":
            self.native_window(req["mode"], req.get("force_if_foreground", False))
            if req["mode"] == "query" and self.on_query:
                self.on_query()
            if req["mode"] == "query" and self.complete_on_query:
                self.native_window("restore")
                self.completed = True
            return {"ok": True, "hwnd": 101, "mode": req["mode"], "zorder_applied": False,
                    "foreground": self.u.fg_hwnd == 101, "visible": True, "iconic": bool(self.u.IsIconic(101))}
        if op == "start":
            self.request_id = req["request_id"]
            self.completed = False
            self.sid += 1
            self.restore_on_stop = req["restore_window_on_stop"]
            self.native_window(req["window_mode"])
            self.out.write_bytes(b"mock")
            if self.complete_at_ack:
                self.assertEqual(req["max_frames"], 1)
                return {"ok": True, "session_id": self.sid, "request_id": self.request_id,
                        "recording": False, "state": "starting"}
            return {"ok": True, "session_id": self.sid, "request_id": self.request_id,
                    "recording": True, "state": "recording"}
        if op in ("wait", "stop", "status"):
            if op == "stop" and (req.get("expected_request_id", self.request_id) != self.request_id
                                 or req.get("expected_session_id", self.sid) != self.sid):
                return {"ok": False, "owner_mismatch": True, "recording": True, "state": "recording",
                        "request_id": self.request_id, "session_id": self.sid}
            self.completed = True
            if self.restore_on_stop:
                self.native_window("restore")
            return {"ok": True, "session_id": self.sid, "request_id": self.request_id,
                    "recording": False, "state": "completed", "output_path": str(self.out),
                    "encoded_frames": 1, "expected_frames": 1}
        self.fail(req)

    def cli(self, cmd, *args, prefix=("--pid", "7001"), rc=0):
        argv = [*prefix, cmd]
        if cmd in ("start", "record"):
            argv.extend(["-o", str(self.out), "--window-mode", "unocclude_bottom"])
        elif cmd == "window-ctl" and "--mode" not in args:
            argv.extend(["--mode", "unocclude_bottom"])
        out, err = io.StringIO(), io.StringIO()
        with mock.patch("sys.stdout", out), mock.patch("sys.stderr", err):
            actual = host.main([*argv, *args])
        self.assertEqual(actual, rc, (out.getvalue(), err.getvalue()))
        self.assertFalse((out if rc else err).getvalue())
        result = json.loads((err if rc else out).getvalue())
        self.assertEqual(result["ok"], rc == 0, result)
        return result

    def launch(self, wait=0.35):
        # A newly launched server has no prior capture session.
        self.request_id = ""
        self.completed = False
        self.native_saved = None
        with mock.patch.object(host, "_spawn_launch_process", return_value=mock.Mock(pid=7001, **{"poll.return_value": None})):
            return host.launch_ue_game(sys.executable, "", "background", wait_pipe_s=wait)

    def test_native_main_is_only_a_predecessor_during_sibling_restore(self):
        self.u.fg_hwnd = 302
        for end in ("explicit", "record", "stop", "wait", "cold"):
            for group in ([101, 102, 103], [102, 101, 103]):
                with self.subTest(end=end, group=group):
                    self.u.order = [*group, 302, 104, 105, 106]
                    original = self.u.order.copy()
                    self.u.swp_calls.clear()
                    if end == "cold":
                        self.launch()
                        self.assertNotEqual(self.native_saved[0], 0)
                        self.cli("window-ctl", "--mode", "restore")
                    elif end == "explicit":
                        self.cli("window-ctl")
                        self.assertEqual(self.u.swp_calls[0][:2], (101, 1))
                        self.assertTrue(self.u.swp_calls[0][2] & host.SWP_ASYNCWINDOWPOS)
                        self.cli("window-ctl", "--mode", "restore")
                    elif end == "record":
                        self.cli("record", "--restore-window")
                    else:
                        self.cli("start", "--restore-window")
                        self.cli(end)
                    # The guard can move its main HWND independently. Only
                    # the original predecessor of each sibling is host-owned.
                    for hwnd in (102, 103):
                        index = original.index(hwnd)
                        self.assertEqual(self.u.GetWindow(hwnd, 3), original[index - 1] if index else 0)
                    self.assertFalse(any(h == 101 and after != 1 and not flags & host.SWP_ASYNCWINDOWPOS
                                         for h, after, flags in self.u.swp_calls))
                    self.assertIsNone(self.native_saved)
                    self.assertFalse(self.state.exists())

    def test_delayed_native_restore_has_no_host_main_writer(self):
        self.u.fg_hwnd = 302
        self.defer_restore = True
        for cold in (False, True):
            with self.subTest(cold=cold):
                self.u.order = [101, 102, 103, 302, 104, 105, 106]
                if cold:
                    self.launch()
                else:
                    self.cli("window-ctl")
                snap = host._WindowSnapshot(7001)
                self.assertEqual(set(snap.windows), {102, 103})
                self.assertEqual(snap.windows[102]["previous"], 101)
                self.u.swp_calls.clear()
                self.u.show_calls.clear()
                self.pending_native_restore = None
                restored = self.cli("window-ctl", "--mode", "restore")["host_window_restore"]
                self.assertEqual(set(restored["restored_hwnds"]), {102, 103})
                self.assertNotIn(101, [h for h, _, _ in self.u.swp_calls + self.u.show_calls])
                self.assertFalse(self.state.exists())
                self.assertIsNotNone(self.pending_native_restore)
                self.pending_native_restore()
                self.assertEqual(self.u.swp_calls[-1][0], 101)
                self.assertTrue(self.u.swp_calls[-1][2] & host.SWP_ASYNCWINDOWPOS)

    def test_unbound_launch_rollback_only_restores_recognized_console(self):
        with mock.patch.object(host, "_pipe_availability", return_value="absent"):
            with self.assertRaisesRegex(host.CaptureError, "active SwapChain") as cm:
                self.launch(0.08)
        self.assertIn("PID 7001", str(cm.exception))
        self.assertIn("hidden", str(cm.exception))
        self.assertIn("python -X utf8 host/uecap_agent.py --pid 7001 window-ctl --mode restore", str(cm.exception))
        self.assertNotIn(sys.executable, str(cm.exception))
        self.assertFalse(self.requests)
        self.assertFalse(self.u.IsIconic(103))
        self.assertNotIn(101, [h for h, after, _ in self.u.swp_calls if after != host.HWND_BOTTOM])
        self.assertFalse(self.state.exists())

    def test_launch_timeout_disarms_late_child_pipe(self):
        root = r"\\.\pipe\ue4ss_capture_7001"
        child = r"\\.\pipe\ue4ss_capture_7002"
        # One launch poll sees neither pipe. Only the child is ready at cleanup.
        now = [0.0]
        def fake_sleep(dt: float) -> None:
            now[0] += max(0.0, dt)
        with mock.patch.object(host.time, "monotonic", side_effect=lambda: now[0]), \
             mock.patch.object(host.time, "sleep", side_effect=fake_sleep), \
             mock.patch.object(host, "_pipe_availability", side_effect=["absent", "absent", "absent", "ready"]) as probe, \
             mock.patch.object(host, "pipe_rpc", return_value={"ok": True, "sticky_bottom": False}) as rpc:
            with self.assertRaisesRegex(host.CaptureError, "active SwapChain") as cm:
                self.launch(0.08)
        self.assertEqual(probe.call_args_list, [mock.call(root), mock.call(child)] * 2)
        rpc.assert_called_once_with(child, {"op": "window_ctl", "mode": "restore"}, timeout_s=2.0)
        self.assertIn("PID 7001", str(cm.exception))
        self.assertIn("--pid 7002 window-ctl --mode restore", str(cm.exception))
        self.assertFalse(self.u.IsIconic(103))
        self.assertFalse(self.state.exists())

    def test_launch_failure_before_first_pipe_poll_keeps_recovery_command(self):
        # A window error can abort launch even before the first pipe probe.
        with mock.patch.object(host, "_push_pid_windows_to_bottom", side_effect=OSError("window enumeration failed")), \
             mock.patch.object(host, "pipe_rpc", side_effect=host.CaptureError("pipe busy")) as rpc, \
             mock.patch.object(host, "_spawn_launch_process", return_value=mock.Mock(pid=7001, **{"poll.return_value": None})):
            result = self.cli("status", prefix=("--launch-mode", "background", "--exe", sys.executable), rc=1)
        rpc.assert_called_once_with(r"\\.\pipe\ue4ss_capture_7001", {"op": "window_ctl", "mode": "restore"}, timeout_s=2.0)
        self.assertIn("window enumeration failed", result["error"])
        self.assertIn("pipe busy", result["error"])
        self.assertIn("hidden", result["error"])
        self.assertTrue(result["error"].endswith("--pid 7001 window-ctl --mode restore"))

    def test_legacy_snapshot_drops_main_before_explicit_restore(self):
        self.u.fg_hwnd = 302
        original = host._before_window_rpc(7001)
        self.cli("window-ctl")
        data = json.loads(self.state.read_text(encoding="utf-8"))
        data.pop("siblings_only")
        data["windows"].append(original[101])
        self.state.write_text(json.dumps(data), encoding="utf-8")
        self.u.swp_calls.clear()
        self.assertFalse(host._restore_host_windows(7001)["ok"])
        self.assertEqual(self.u.swp_calls, [])
        restored = self.cli("window-ctl", "--mode", "restore")["host_window_restore"]
        self.assertNotIn(101, restored["restored_hwnds"])
        self.assertFalse(any(h == 101 and not flags & host.SWP_ASYNCWINDOWPOS
                             for h, _, flags in self.u.swp_calls))
        self.assertFalse(self.state.exists())

    def test_restore_console_after_last_topmost_predecessor(self):
        self.u.fg_hwnd = 302
        self.u.order = [302, 103, 101, 102, 104, 105, 106]
        self.u.windows[302]["exstyle"] = 8
        self.u.windows[103]["ignore_top"] = True
        self.cli("window-ctl")
        self.cli("window-ctl", "--mode", "restore")
        self.assertEqual(self.u.GetWindow(103, 3), 302)
        self.assertFalse(self.u.GetWindowLongW(103, -20) & 8)

    def test_twice_unocclude_does_not_reopen_native_minimized_main(self):
        self.u.fg_hwnd = 302
        for end in ("explicit", "record", "stop", "wait"):
            with self.subTest(end=end):
                self.u.order = [101, 102, 103, 302, 104, 105, 106]
                self.u.windows[101]["iconic"] = True
                self.u.show_calls.clear()
                self.u.swp_calls.clear()
                self.cli("window-ctl")
                self.assertFalse(self.u.IsIconic(101))
                self.assertNotIn(101, host._WindowSnapshot(7001).windows)
                if end == "explicit":
                    self.cli("window-ctl")
                    self.assertEqual(set(host._WindowSnapshot(7001).windows), {102, 103})
                    final = self.cli("window-ctl", "--mode", "restore")
                elif end == "record":
                    final = self.cli("record", "--restore-window")
                else:
                    self.cli("start", "--restore-window")
                    final = self.cli(end)
                self.assertEqual(final["host_window_restore"]["restored_hwnds"], [102, 103])
                self.assertTrue(self.u.IsIconic(101))
                self.assertEqual([c for c in self.u.show_calls if c[0] == 101],
                                 [(101, host.SW_SHOWNOACTIVATE, True), (101, host.SW_SHOWMINNOACTIVE, True)])
                self.assertFalse(any(h == 101 and after != 1 and not flags & host.SWP_ASYNCWINDOWPOS
                                     for h, after, flags in self.u.swp_calls))
                self.assertFalse(self.state.exists())

    def test_recording_reply_then_completed_before_or_during_push(self):
        self.u.fg_hwnd = 302
        for cmd in ("start", "record"):
            for during in (False, True):
                with self.subTest(cmd=cmd, during=during):
                    self.requests.clear()
                    self.u.swp_calls.clear()
                    self.u.windows[101]["iconic"] = True
                    self.complete_before_push = not during
                    self.complete_on_query = during
                    result = self.cli(cmd, "--max-frames", "1", "--restore-window")
                    self.assertEqual(result["state"], "completed")
                    self.assertTrue(result["host_window"]["skipped_completed"])
                    self.assertTrue(self.u.IsIconic(101))
                    self.assertFalse(self.state.exists())
                    expected = ["start", "status"]
                    if during:
                        expected.extend(["window_ctl", "status"])
                        self.assertTrue(result["host_window"]["completed_during_push"])
                        self.assertIn(101, result["host_window"]["failed_hwnds"])
                    else:
                        self.assertEqual(result["host_window"]["pushed_hwnds"], [])
                        self.assertFalse(any(not flags & host.SWP_ASYNCWINDOWPOS for _, _, flags in self.u.swp_calls))
                    self.assertEqual([r["op"] for r in self.requests], expected)

    def test_old_start_reply_cannot_claim_newer_session_snapshot(self):
        for late_state in ("starting", "recording"):
            with self.subTest(late_state=late_state):
                self.u.fg_hwnd = 103
                self.cli("window-ctl")
                newer = []

                def late_start(pipe, req, timeout_s=None):
                    reply = self.rpc(pipe, req, timeout_s)
                    if req["op"] == "start":
                        reply.update(state=late_state, recording=late_state == "recording")
                        self.rpc(pipe, {"op": "stop"})
                        with mock.patch.object(host, "pipe_rpc", side_effect=self.rpc):
                            self.cli("start", "--restore-window")
                        newer.append(self.state.read_bytes())
                    return reply

                with mock.patch.object(host, "pipe_rpc", side_effect=late_start):
                    failed = self.cli("start", "--restore-window", rc=1)
                self.assertTrue(failed["cleanup"]["owner_mismatch"])
                self.assertEqual(self.state.read_bytes(), newer[0])
                self.assertEqual(host._WindowSnapshot(7001).restore_request_id, self.request_id)
                self.assertTrue(self.u.IsIconic(103))
                # Also cover an old status that was read just before B took the mutex.
                with self.assertRaises(host.CaptureError):
                    host._claim_window_restore(7001, {"request_id": "late", "restore_window_on_stop": False},
                                               self.sid - 1)
                self.assertEqual(self.state.read_bytes(), newer[0])
                self.cli("stop")
                self.assertFalse(self.u.IsIconic(103))
                self.assertFalse(self.state.exists())

    def test_completed_start_cannot_reclaim_snapshot_from_newer_no_restore_session(self):
        for mode, prior in (("keep", True), ("unocclude_bottom", True), ("unocclude_bottom", False)):
            with self.subTest(mode=mode, prior=prior):
                self.u.fg_hwnd = 103
                if prior:
                    self.cli("window-ctl")
                self.complete_at_ack = True
                saved = []

                def start_b_after_a_completed(pipe, req, timeout_s=None):
                    reply = self.rpc(pipe, req, timeout_s)
                    if req["op"] == "status" and reply.get("state") == "completed":
                        # A's terminal reply is fixed. Let B claim or create the
                        # snapshot before A resumes with that stale reply.
                        self.complete_at_ack = False
                        with mock.patch.object(host, "pipe_rpc", side_effect=self.rpc):
                            self.cli("start", "--window-mode", mode)
                        saved.append(self.state.read_bytes())
                    return reply

                with mock.patch.object(host, "pipe_rpc", side_effect=start_b_after_a_completed):
                    late = self.cli("start", "--max-frames", "1", "--restore-window", rc=1)
                self.assertTrue(late["cleanup"]["owner_mismatch"])
                self.assertFalse(self.completed)
                self.assertEqual(self.state.read_bytes(), saved[0])
                snap = host._WindowSnapshot(7001)
                self.assertEqual(snap.restore_session_id, self.sid)
                self.assertEqual(snap.restore_request_id, "")
                self.assertTrue(self.u.IsIconic(103))
                self.cli("stop")
                self.assertTrue(self.u.IsIconic(103))
                self.assertEqual(self.state.read_bytes(), saved[0])
                self.cli("window-ctl", "--mode", "restore")
                self.assertFalse(self.u.IsIconic(103))
                self.assertFalse(self.state.exists())

    def test_failed_push_requires_successful_completion_for_same_owner(self):
        self.u.fg_hwnd = 302
        self.u.windows[102]["fail_swp"] = True
        for mismatch in ({"ok": False}, {"request_id": "other"}, {"session_id": 999}):
            with self.subTest(mismatch=mismatch):
                self.requests.clear()

                def wrong_completion(pipe, req, timeout_s=None):
                    result = self.rpc(pipe, req, timeout_s)
                    if req["op"] == "status" and sum(r["op"] == "status" for r in self.requests) == 2:
                        result.update(recording=False, state="completed")
                        result.update(mismatch)
                    return result

                with mock.patch.object(host, "pipe_rpc", side_effect=wrong_completion):
                    failed = self.cli("record", "--restore-window", rc=1)
                self.assertEqual(failed["error"], "host_window_verification_failed")
                self.assertFalse(failed["host_window"]["ok"])
                self.assertTrue(failed["cleanup"]["stopped"])
                self.assertNotIn(102, failed["host_window_restore"]["restored_hwnds"])

    def test_completed_at_ack_never_repushes_and_consumes_owned_snapshot(self):
        self.u.fg_hwnd = 302
        for cmd in ("start", "record"):
            for prepared in (False, True):
                with self.subTest(cmd=cmd, prepared=prepared):
                    self.u.order = [101, 102, 103, 302, 104, 105, 106]
                    original = self.u.order.copy()
                    if prepared:
                        self.u.fg_hwnd = 103
                        self.cli("window-ctl")
                        self.assertTrue(self.u.IsIconic(103))
                    self.requests.clear()
                    self.u.swp_calls.clear()
                    self.complete_at_ack = True
                    res = self.cli(cmd, "--max-frames", "1", "--restore-window")
                    self.assertEqual(res["state"], "completed")
                    self.assertEqual([req["op"] for req in self.requests], ["start", "status"])
                    self.assertEqual([h for h, after, _ in self.u.swp_calls if after == 1], [101])
                    self.assertTrue(res["host_window"]["skipped_completed"])
                    if prepared:
                        self.assertTrue(res["host_window_restore"]["ok"])
                        self.assertIn(103, res["host_window_restore"]["restored_hwnds"])
                    self.assertEqual(self.u.order, original)
                    self.assertFalse(self.u.IsIconic(103))
                    self.assertFalse(self.state.exists())

    def test_completed_without_restore_and_rejected_start_do_not_publish_staged_windows(self):
        self.u.fg_hwnd = 302
        self.complete_at_ack = True
        for cmd in ("start", "record"):
            self.u.swp_calls.clear()
            result = self.cli(cmd, "--max-frames", "1")
            self.assertTrue(result["host_window"]["skipped_completed"])
            self.assertEqual([(h, after) for h, after, _ in self.u.swp_calls], [(101, 1)])
            self.assertFalse(self.state.exists())
        self.cli("window-ctl")
        saved = self.state.read_bytes()
        with mock.patch.object(host, "pipe_rpc", return_value={"ok": False, "error": "already recording"}):
            self.cli("start", "--restore-window", rc=1)
        self.assertEqual(self.state.read_bytes(), saved)

    def test_dependent_restore_waits_for_hidden_or_failed_predecessor(self):
        self.u.fg_hwnd = 302
        for problem in ("hidden", "failed", "ignored"):
            with self.subTest(problem=problem):
                self.u.order = [101, 102, 103, 302, 104, 105, 106]
                original = self.u.order.copy()
                self.cli("window-ctl")
                # Reverse persistence order so dependency handling cannot
                # depend on the enumeration or JSON insertion order.
                snap = host._WindowSnapshot(7001)
                snap.windows = dict(reversed(snap.windows.items()))
                snap.save()
                self.u.windows[102].update(visible=problem != "hidden", fail_swp=problem == "failed",
                                           ignore_swp=problem == "ignored")
                self.u.swp_calls.clear()
                result = self.cli("window-ctl", "--mode", "restore", rc=1)
                self.assertEqual(set(result["host_window_restore"]["failed_hwnds"]), {102, 103})
                self.assertNotIn(103, [h for h, _, _ in self.u.swp_calls])
                self.assertEqual(set(host._WindowSnapshot(7001).windows), {102, 103})
                self.u.windows[102].update(visible=True, fail_swp=False, ignore_swp=False)
                result = self.cli("window-ctl", "--mode", "restore")
                self.assertEqual(result["host_window_restore"]["restored_hwnds"], [102, 103])
                self.assertEqual(self.u.order, original)
                self.assertFalse(self.state.exists())

    def test_abort_stop_succeeds_then_new_session_claims_snapshot(self):
        for cause in ("wait", "push"):
            with self.subTest(cause=cause):
                self.u.fg_hwnd = 103
                self.u.windows[102]["fail_swp"] = cause == "push"
                original_stop = host._stop_owned_session_best_effort
                claimed = []

                def interrupt_wait(pipe, req, timeout_s=None):
                    if req["op"] == "wait":
                        raise host.CaptureError("wait disconnected")
                    return self.rpc(pipe, req, timeout_s)

                def stop_then_start(*args, **kwargs):
                    stopped = original_stop(*args, **kwargs)
                    self.assertTrue(stopped["stopped"])
                    self.sid += 1
                    self.u.windows[102]["fail_swp"] = False
                    self.cli("start", "--restore-window")
                    claimed.append((self.state.read_bytes(), self.u.order.copy()))
                    return stopped

                with mock.patch.object(host, "pipe_rpc", side_effect=interrupt_wait), \
                     mock.patch.object(host, "_stop_owned_session_best_effort", side_effect=stop_then_start):
                    failed = self.cli("record", "--restore-window", rc=1)
                self.assertTrue(failed["cleanup"]["stopped"])
                self.assertTrue(failed["host_window_restore"]["skipped"])
                self.assertTrue(self.u.IsIconic(103))
                self.assertEqual((self.state.read_bytes(), self.u.order), claimed[0])
                self.assertEqual(host._WindowSnapshot(7001).restore_request_id, self.request_id)
                self.cli("stop")
                self.assertFalse(self.u.IsIconic(103))
                self.assertFalse(self.state.exists())

    def test_launch_rechecks_siblings_after_main_query(self):
        self.u.fg_hwnd = 302

        def spawn_late():
            self.tree.append(7003)
            self.u.windows[107] = {"pid": 7003, "class": "GLFW30"}
            self.u.order.insert(0, 107)
            self.on_query = None

        self.on_query = spawn_late
        self.assertEqual(self.launch()[1], 7001)
        self.assertEqual(len([r for r in self.requests if r.get("mode") == "query"]), 2)
        self.assertIn(107, [h for h, _, _ in self.u.swp_calls])
        self.assertGreater(self.u.order.index(107), self.u.order.index(302))

    def test_launch_rejects_zorder_reversal_topmost_and_failed_push(self):
        self.u.fg_hwnd = 302
        self.u.windows[102]["ignore_swp"] = True
        with self.assertRaisesRegex(host.CaptureError, r"above_foreground_hwnds': \[102\]"):
            self.launch(0.08)
        self.u.windows[102]["ignore_swp"] = False
        self.on_query = lambda: self.u.windows[102].update(exstyle=8)
        with self.assertRaisesRegex(host.CaptureError, r"topmost_hwnds': \[102\]"):
            self.launch(0.08)
        self.on_query = None
        self.u.windows[102]["fail_swp"] = True
        with self.assertRaisesRegex(host.CaptureError, r"failed_hwnds': \[102\]"):
            self.launch(0.08)

    def test_launch_null_foreground_and_real_empty_desktop(self):
        self.u.fg_hwnd = 0
        self.u.foreground_samples = [0, 102]
        self.assertTrue(host._is_pid_foreground(set(self.tree)))
        self.assertTrue(host._is_pid_foreground(set(self.tree), fg_before=302))
        self.assertEqual(self.launch()[1], 7001)

        def to_sibling():
            self.u.fg_hwnd = 102
            self.u.foreground_samples = [0]

        self.on_query = to_sibling
        with self.assertRaisesRegex(host.CaptureError, "fg_still_target=True"):
            self.launch(0.12)
        self.u.fg_hwnd = 302
        self.on_query = lambda: setattr(self.u, "fg_hwnd", 0)
        with self.assertRaisesRegex(host.CaptureError, "fg_unconfirmed.*True"):
            self.launch(0.12)

    def test_attach_protects_foreground_main_even_with_background_pid(self):
        self.u.fg_hwnd = 101
        with mock.patch.object(host, "launch_ue_game") as launch:
            for cmd in ("window-ctl", "start", "record"):
                for prefix in (("--pid", "7001"), ("--launch-mode", "background", "--pid", "7001")):
                    with self.subTest(cmd=cmd, prefix=prefix):
                        result = self.cli(cmd, prefix=prefix)
                        self.assertTrue(result["host_window"]["skipped_foreground_main"])
                        self.assertEqual(result["host_window"]["pushed_hwnds"], [])
                        self.assertEqual(self.u.swp_calls, [])
                        self.assertFalse(self.state.exists())
            launch.assert_not_called()
        self.cli("start", "--window-mode", "keep")
        self.assertEqual(self.u.swp_calls, [])

    def test_explicit_force_and_actual_background_launch(self):
        self.u.fg_hwnd = 101
        with mock.patch.object(host, "launch_ue_game", return_value=("pipe", 7001)) as launch:
            for cmd in ("start", "record"):
                res = self.cli(cmd, prefix=("--launch-mode", "background", "--exe", "game.exe"), rc=1)
                self.assertIn(101, res["host_window"]["pushed_hwnds"])
                self.assertFalse(res["host_window"]["skipped_foreground_main"])
                self.assertTrue(res["cleanup"]["stopped"])
            self.assertEqual(launch.call_count, 2)
        res = self.cli("window-ctl", "--force-if-foreground", rc=1)
        self.assertTrue(self.requests[-1]["force_if_foreground"])
        self.assertTrue(res["host_window"]["fg_still_target"])

    def test_attach_reports_failure_and_aborts_only_its_session(self):
        for reason in ("sibling", "focus"):
            for cmd in ("window-ctl", "start", "record"):
                with self.subTest(reason=reason, cmd=cmd):
                    self.requests.clear()
                    self.u.windows[102]["fail_swp"] = reason == "sibling"
                    self.u.windows[103]["iconic"] = False
                    self.u.fg_hwnd = 103
                    self.u.next_fg = 101 if reason == "focus" else 302
                    with mock.patch.object(time, "sleep", side_effect=AssertionError("attach polled focus")):
                        res = self.cli(cmd, rc=1)
                    diag = res["host_window"]
                    self.assertFalse(diag["ok"])
                    self.assertFalse(diag["skipped_foreground_main"])
                    self.assertEqual(diag["minimized_console_hwnds"], [103])
                    self.assertEqual(diag["failed_hwnds"], [102] if reason == "sibling" else [])
                    self.assertEqual(diag["fg_still_target"], reason == "focus")
                    self.assertNotIn("wait", [r["op"] for r in self.requests])
                    if cmd == "window-ctl":
                        self.assertEqual(res["foreground"], reason == "focus")
                    else:
                        self.assertTrue(res["cleanup"]["stopped"])
                        stop, = [r for r in self.requests if r["op"] == "stop"]
                        self.assertEqual(stop["expected_request_id"], self.request_id)
                        self.assertEqual(stop["expected_session_id"], self.sid)

    def test_attach_null_focus_transfer_cannot_become_a_protected_skip(self):
        show = self.u.ShowWindow

        def delayed_handoff(hwnd, cmd):
            ret = show(hwnd, cmd)
            self.u.foreground_samples = [0, 0]
            return ret

        self.u.next_fg = 101
        with mock.patch.object(self.u, "ShowWindow", side_effect=delayed_handoff), \
             mock.patch.object(time, "sleep") as settle:
            result = self.cli("window-ctl", rc=1)
        settle.assert_called_once()
        self.assertTrue(result["foreground"])
        self.assertTrue(result["host_window"]["fg_still_target"])
        self.assertFalse(result["host_window"]["skipped_foreground_main"])
        self.assertEqual(len(self.u.show_calls), 1)

    def test_explicit_restore_first_snapshot_and_retry(self):
        self.u.windows[102]["exstyle"] = 8
        original = list(self.u.order)
        diag = self.cli("window-ctl")["host_window"]
        self.assertEqual(diag["minimized_console_hwnds"], [103])
        self.assertEqual(set(diag["pushed_hwnds"]), {101, 102, 103})
        self.assertEqual(len([c for c in self.u.swp_calls if not c[2] & host.SWP_ASYNCWINDOWPOS]), 3)
        self.assertTrue(self.u.windows[103]["iconic"])
        self.assertTrue(self.state.is_file())
        self.cli("window-ctl")
        self.u.windows[103]["fail_swp"] = True
        err = self.cli("window-ctl", "--mode", "restore", rc=1)
        self.assertEqual(err["host_window_restore"]["failed_hwnds"], [103])
        self.assertTrue(self.state.is_file())
        self.u.windows[103]["fail_swp"] = False
        self.u.swp_calls.clear()
        self.cli("window-ctl", "--mode", "restore")
        self.assertFalse(self.state.exists())
        self.assertEqual(self.u.order[:2], original[:2])
        self.assertEqual(self.u.windows[102]["exstyle"], 8)
        self.assertFalse(self.u.windows[103]["iconic"])
        self.assertTrue(self.u.windows[105]["iconic"])
        self.assertEqual([h for h, _, _ in self.u.swp_calls], [103])
        self.assertTrue(self.cli("window-ctl")["host_window"]["ok"])
        self.assertTrue(self.state.exists())

    def test_record_and_split_session_restore(self):
        for end in ("record", "stop", "wait"):
            with self.subTest(end=end):
                self.requests.clear()
                self.u.fg_hwnd = 103
                self.u.swp_calls.clear()
                start = self.cli("record" if end == "record" else "start", "--restore-window")
                self.assertTrue(start["host_window"]["ok"])
                self.assertEqual(start["host_window"]["minimized_console_hwnds"], [103])
                self.assertEqual(len([h for h, after, flags in self.u.swp_calls
                                      if after == 1 and not flags & host.SWP_ASYNCWINDOWPOS]), 3)
                self.assertTrue(next(r for r in self.requests if r["op"] == "start")["restore_window_on_stop"])
                if end != "record":
                    self.assertTrue(self.u.windows[103]["iconic"])
                    self.assertTrue(self.state.is_file())
                    final = self.cli(end)
                else:
                    final = start
                self.assertEqual(set(final["host_window_restore"]["restored_hwnds"]), {102, 103})
                self.assertFalse(self.u.windows[103]["iconic"])
                self.assertFalse(self.state.exists())

    def test_restore_ignores_other_sessions_and_reused_hwnds(self):
        self.cli("start", "--restore-window")
        claimed = self.state.read_bytes()
        for request_id in (None, "another_request"):
            status = {"state": "completed", "session_id": self.sid}
            if request_id:
                status["request_id"] = request_id
            result = host._restore_host_windows(7001, status)
            self.assertTrue(result["skipped"])
            self.assertEqual(self.state.read_bytes(), claimed)
        self.sid += 1
        self.cli("stop")
        self.assertTrue(self.u.windows[103]["iconic"])
        self.assertTrue(self.state.is_file())
        self.u.windows[103]["pid"] = 9999
        self.u.swp_calls.clear()
        restored = self.cli("window-ctl", "--mode", "restore")["host_window_restore"]
        self.assertEqual(restored["stale_hwnds"], [103])
        self.assertTrue(self.u.windows[103]["iconic"])
        self.assertNotIn(103, [h for h, _, _ in self.u.swp_calls])
        self.assertFalse(self.state.exists())

    def test_record_abort_restore_and_optional_manual_restore(self):
        self.u.next_fg = 101
        err = self.cli("record", "--restore-window", rc=1)
        self.assertTrue(err["cleanup"]["stopped"])
        self.assertTrue(err["host_window_restore"]["ok"])
        self.assertFalse(self.u.windows[103]["iconic"])
        self.u.fg_hwnd = 103
        self.u.next_fg = 302
        result = self.cli("record")
        self.assertTrue(result["host_window"]["ok"])
        self.assertTrue(self.u.windows[103]["iconic"])
        self.cli("stop")
        self.assertTrue(self.u.windows[103]["iconic"])
        self.cli("window-ctl", "--mode", "restore")
        self.assertFalse(self.u.windows[103]["iconic"])

    def test_wait_disconnect_keeps_window_diagnostics_and_respects_session_owner(self):
        for mismatch in (False, True):
            with self.subTest(mismatch=mismatch):
                self.u.fg_hwnd = 103

                def disconnected(pipe, req, timeout_s=None):
                    if req["op"] == "wait":
                        raise host.CaptureError("wait disconnected")
                    if req["op"] == "stop" and mismatch:
                        return {"ok": False, "recording": True, "owner_mismatch": True}
                    return self.rpc(pipe, req, timeout_s)

                with mock.patch.object(host, "pipe_rpc", side_effect=disconnected):
                    err = self.cli("record", "--restore-window", rc=1)
                self.assertEqual(err["error"], "wait disconnected")
                self.assertEqual(err["host_window"]["minimized_console_hwnds"], [103])
                self.assertEqual(err["cleanup"]["owner_mismatch"], mismatch)
                self.assertEqual(self.u.windows[103]["iconic"], mismatch)
                self.assertEqual(self.state.exists(), mismatch)
                self.assertEqual("host_window_restore" in err, not mismatch)

    def test_restore_verifies_predecessor_and_preserves_protected_snapshot(self):
        self.cli("window-ctl")
        self.u.order.remove(103)
        self.u.order.append(103)
        self.u.windows[103]["ignore_swp"] = True
        failed = self.cli("window-ctl", "--mode", "restore", rc=1)
        self.assertEqual(failed["host_window_restore"]["failed_hwnds"], [103])
        self.u.windows[103]["ignore_swp"] = False
        self.u.swp_calls.clear()
        with mock.patch.object(host, "_get_caller_console_hwnd", return_value=103):
            self.cli("window-ctl", "--mode", "restore", rc=1)
        self.assertEqual(self.u.swp_calls, [])
        self.assertTrue(self.state.exists())
        self.cli("window-ctl", "--mode", "restore")
        self.assertEqual(self.u.GetWindow(103, 3), 102)
        self.assertFalse(self.state.exists())

    def test_sticky_bottom_rpc_contract_and_launch_rollback_disarm(self):
        self.u.fg_hwnd = 302
        self.requests.clear()
        self.launch()
        wc_launch = [r for r in self.requests if r.get("op") == "window_ctl" and r.get("mode") == "unocclude_bottom"]
        self.assertTrue(wc_launch)
        self.assertTrue(wc_launch[-1].get("sticky"))
        self.assertTrue(wc_launch[-1].get("include_siblings"))
        self.assertEqual(wc_launch[-1].get("restore_fg_hwnd"), 302)

        self.requests.clear()
        self.cli("window-ctl", "--mode", "keep")
        self.assertEqual(self.requests[-1].get("sticky"), False)

        self.requests.clear()
        self.cli("window-ctl", "--mode", "unocclude_bottom")
        self.assertEqual(self.requests[-1].get("sticky"), True)
        self.assertEqual(self.requests[-1].get("include_siblings"), False)
        self.assertEqual(self.requests[-1].get("restore_fg_hwnd"), 302)

        self.requests.clear()
        self.cli("window-ctl", "--mode", "unocclude_bottom", "--force-if-foreground")
        self.assertEqual(self.requests[-1].get("sticky"), True)
        self.assertEqual(self.requests[-1].get("include_siblings"), True)

        # Failed background launch after arming sticky must disarm via native window_ctl(restore).
        self.requests.clear()
        self.u.windows[102]["fail_swp"] = True
        with self.assertRaisesRegex(host.CaptureError, r"failed_hwnds': \[102\]"):
            self.launch(0.08)
        self.assertTrue(
            any(r.get("op") == "window_ctl" and r.get("mode") == "restore" for r in self.requests),
            self.requests,
        )


class LaunchEnvTests(unittest.TestCase):
    @staticmethod
    def _assert_unique_logical_keys(env: dict[str, str]) -> None:
        uppers = [k.upper() for k in env]
        if len(set(uppers)) != len(uppers):
            raise AssertionError(f"Duplicate case-insensitive keys in env: {sorted(env)}")

    @staticmethod
    def _run_cli(argv: list[str]) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with mock.patch("sys.stdout", out), mock.patch("sys.stderr", err):
            rc = host.main(argv)
        return rc, out.getvalue(), err.getvalue()

    def test_launch_env_parse_valid_values(self):
        assignments, removals = host._parse_launch_env(
            (
                "CAPTURE_TEST_EMPTY=",
                "CAPTURE_TEST_ALPHA=a=b",
                "CAPTURE_TEST_UNICODE=中文",
                "CAPTURE TEST KEY=value",
                "CAPTURE_TEST_SPACES= a b ",
            ),
            ["CAPTURE_TEST_REMOVE", "CAPTURE TEST UNSET"],
        )
        self.assertEqual(
            assignments,
            [
                ("CAPTURE_TEST_EMPTY", ""),
                ("CAPTURE_TEST_ALPHA", "a=b"),
                ("CAPTURE_TEST_UNICODE", "中文"),
                ("CAPTURE TEST KEY", "value"),
                ("CAPTURE_TEST_SPACES", " a b "),
            ],
        )
        self.assertEqual(removals, ["CAPTURE_TEST_REMOVE", "CAPTURE TEST UNSET"])
        self.assertEqual(host._parse_launch_env((), []), ([], []))

    def test_launch_env_rejects_invalid_names_and_values(self):
        sentinel = "PRIVATE_VALUE_42"
        bad_sets = [
            f"CAPTURE_TEST_{sentinel}",
            f"={sentinel}",
            f"=C:={sentinel}",
            f" CAPTURE_TEST_ALPHA={sentinel}",
            f"CAPTURE_TEST_ALPHA ={sentinel}",
            f"\tCAPTURE_TEST_ALPHA={sentinel}",
            f"CAPTURE_TEST_ALPHA\n={sentinel}",
            f"CAPTURE_TEST\x00_ALPHA={sentinel}",
            f"CAPTURE_TEST_ALPHA={sentinel}\x00",
            f"UECAP_BACKGROUND={sentinel}",
            f"uecap_background={sentinel}",
            f"UeCap_BackGround={sentinel}",
        ]
        for item in bad_sets:
            with self.subTest(launch_env=item):
                with self.assertRaises(host.CaptureError) as ctx:
                    host._parse_launch_env((item,), ())
                self.assertNotIn(sentinel, str(ctx.exception))

        bad_unsets = [
            "",
            "   ",
            " CAPTURE_TEST_REMOVE",
            "CAPTURE_TEST_REMOVE ",
            f"CAPTURE_TEST_REMOVE={sentinel}",
            f"={sentinel}",
            "CAPTURE_TEST\x00_REMOVE",
            "UECAP_BACKGROUND",
            "uecap_background",
            "UeCap_BackGround",
        ]
        for key in bad_unsets:
            with self.subTest(launch_unset_env=key):
                with self.assertRaises(host.CaptureError) as ctx:
                    host._parse_launch_env((), (key,))
                self.assertNotIn(sentinel, str(ctx.exception))

    def test_launch_env_rejects_invalid_api_sequences(self):
        sentinel = "PRIVATE_VALUE_42"
        bad_values = [
            f"CAPTURE_TEST_ALPHA={sentinel}",
            "",
            b"CAPTURE_TEST_ALPHA=1",
            b"",
            bytearray(b"CAPTURE_TEST_ALPHA=1"),
            None,
            123,
            {"CAPTURE_TEST_ALPHA": sentinel},
            {"CAPTURE_TEST_ALPHA=1"},
            ["CAPTURE_TEST_ALPHA=1", 2],
            [b"CAPTURE_TEST_ALPHA=1"],
            [None],
        ]
        with mock.patch.object(host, "_spawn_launch_process") as popen_mock:
            for bad in bad_values:
                with self.subTest(field="launch_env", bad=type(bad).__name__, val=repr(bad)):
                    with self.assertRaises(host.CaptureError) as ctx:
                        host.launch_ue_game(sys.executable, "", "background", launch_env=bad)  # type: ignore[arg-type]
                    self.assertNotIn(sentinel, str(ctx.exception))
                with self.subTest(field="launch_unset_env", bad=type(bad).__name__, val=repr(bad)):
                    with self.assertRaises(host.CaptureError) as ctx:
                        host.launch_ue_game(sys.executable, "", "background", launch_unset_env=bad)  # type: ignore[arg-type]
                    self.assertNotIn(sentinel, str(ctx.exception))
            popen_mock.assert_not_called()

    def test_launch_env_case_insensitive_merge(self):
        env = {"Example_Key": "old", "EXAMPLE_KEY": "older", "CAPTURE_TEST_KEEP": "stay"}
        assignments, removals = host._parse_launch_env(("example_key=new",), ("OTHER_MISSING",))
        host._apply_launch_env(env, assignments, removals)
        self._assert_unique_logical_keys(env)
        self.assertEqual(env, {"CAPTURE_TEST_KEEP": "stay", "example_key": "new"})

    def test_launch_env_unsets_before_assignments(self):
        env = {"CAPTURE_TEST_ALPHA": "old"}
        assignments, removals = host._parse_launch_env(("CAPTURE_TEST_ALPHA=1",), ("capture_test_alpha",))
        host._apply_launch_env(env, assignments, removals)
        self._assert_unique_logical_keys(env)
        self.assertEqual(env, {"CAPTURE_TEST_ALPHA": "1"})

    def test_launch_env_repeated_assignments(self):
        env = {}
        assignments, removals = host._parse_launch_env(
            ("CAPTURE_TEST_ALPHA=1", "capture_test_alpha=2"),
            (),
        )
        host._apply_launch_env(env, assignments, removals)
        self._assert_unique_logical_keys(env)
        self.assertEqual(env, {"capture_test_alpha": "2"})

    def test_launch_env_unset_is_idempotent(self):
        env = {"CAPTURE_TEST_KEEP": "stay", "Capture_Test_Remove": "bye"}
        assignments, removals = host._parse_launch_env(
            (),
            ("CAPTURE_TEST_MISSING", "capture_test_remove", "CAPTURE_TEST_REMOVE"),
        )
        host._apply_launch_env(env, assignments, removals)
        self._assert_unique_logical_keys(env)
        self.assertEqual(env, {"CAPTURE_TEST_KEEP": "stay"})

    def test_launch_env_preserves_parent_environment(self):
        with mock.patch.dict(
            os.environ,
            {"CAPTURE_TEST_KEEP": "orig", "CAPTURE_TEST_REMOVE": "present"},
            clear=False,
        ):
            before = os.environ.copy()
            with mock.patch.object(host, "_spawn_launch_process", side_effect=RuntimeError("stop")) as popen_mock:
                with self.assertRaisesRegex(RuntimeError, "stop"):
                    host.launch_ue_game(
                        sys.executable,
                        "",
                        "foreground",
                        launch_env=("CAPTURE_TEST_ALPHA=first",),
                        launch_unset_env=("CAPTURE_TEST_REMOVE",),
                    )
                with self.assertRaisesRegex(RuntimeError, "stop"):
                    host.launch_ue_game(sys.executable, "", "foreground")
            self.assertEqual(os.environ.copy(), before)
            second_env = popen_mock.call_args_list[1].kwargs["env"]
            self.assertFalse(any(k.upper() == "CAPTURE_TEST_ALPHA" for k in second_env))
            self.assertEqual(
                [v for k, v in second_env.items() if k.upper() == "CAPTURE_TEST_REMOVE"],
                ["present"],
            )

    def test_launch_env_popen_contract_and_isolation(self):
        for mode in ("background", "foreground"):
            with self.subTest(mode=mode):
                base_env = {
                    **os.environ.copy(),
                    "Capture_Test_Beta": "old",
                    "CAPTURE_TEST_REMOVE": "drop",
                    "CAPTURE_TEST_KEEP": "stay",
                }
                with mock.patch.object(os.environ, "copy", side_effect=lambda: dict(base_env)), \
                     mock.patch.object(host, "_spawn_launch_process", side_effect=RuntimeError("stop")) as popen_mock:
                    with self.assertRaisesRegex(RuntimeError, "stop"):
                        host.launch_ue_game(sys.executable, "-Flag=1", mode)
                    with self.assertRaisesRegex(RuntimeError, "stop"):
                        host.launch_ue_game(
                            sys.executable,
                            "-Flag=1",
                            mode,
                            launch_env=("CAPTURE_TEST_BETA=new", "CAPTURE_TEST_EMPTY="),
                            launch_unset_env=("capture_test_remove",),
                        )
                    with self.assertRaisesRegex(RuntimeError, "stop"):
                        host.launch_ue_game(sys.executable, "-Flag=1", mode)

                base_call, mod_call, next_call = popen_mock.call_args_list
                self.assertEqual(mod_call.args, base_call.args)
                self.assertEqual(mod_call.kwargs["cwd"], base_call.kwargs["cwd"])
                self.assertEqual(mod_call.kwargs["creationflags"], base_call.kwargs["creationflags"])
                self.assertEqual(mod_call.kwargs["startupinfo"].dwFlags, base_call.kwargs["startupinfo"].dwFlags)
                self.assertEqual(mod_call.kwargs["startupinfo"].wShowWindow, base_call.kwargs["startupinfo"].wShowWindow)

                mod_env = mod_call.kwargs["env"]
                self._assert_unique_logical_keys(mod_env)
                self.assertEqual(mod_env["CAPTURE_TEST_BETA"], "new")
                self.assertIn("CAPTURE_TEST_EMPTY", mod_env)
                self.assertEqual(mod_env["CAPTURE_TEST_EMPTY"], "")
                self.assertFalse(any(k.upper() == "CAPTURE_TEST_REMOVE" for k in mod_env))
                self.assertEqual(mod_env["CAPTURE_TEST_KEEP"], "stay")
                self.assertEqual(base_env["Capture_Test_Beta"], "old")

                next_env = next_call.kwargs["env"]
                self.assertNotIn("CAPTURE_TEST_EMPTY", next_env)
                self.assertEqual(next_env["Capture_Test_Beta"], "old")
                self.assertEqual(next_env["CAPTURE_TEST_REMOVE"], "drop")

    def test_launch_env_reaches_real_windows_child(self):
        with tempfile.TemporaryDirectory() as td:
            probe_code = (
                "import json, os, sys; "
                "open(sys.argv[1], 'w', encoding='utf-8').write(json.dumps({"
                "'value': os.environ.get('CAPTURE_TEST_ALPHA'), "
                "'empty_present': 'CAPTURE_TEST_EMPTY' in os.environ, "
                "'empty_value': os.environ.get('CAPTURE_TEST_EMPTY'), "
                "'removed_present': 'CAPTURE_TEST_REMOVE' in os.environ, "
                "'bg_present': 'UECAP_BACKGROUND' in os.environ, "
                "'bg_value': os.environ.get('UECAP_BACKGROUND')"
                "}))"
            )
            with mock.patch.dict(
                os.environ,
                {
                    "CAPTURE_TEST_ALPHA": "initial",
                    "CAPTURE_TEST_REMOVE": "old",
                    "UECAP_BACKGROUND": "1",
                },
                clear=False,
            ):
                for mode, exp_bg_present, exp_bg_value in (
                    ("background", True, "1"),
                    ("foreground", False, None),
                ):
                    with self.subTest(mode=mode):
                        out_file = Path(td) / f"child_env_{mode}.json"
                        args = subprocess.list2cmdline(["-X", "utf8", "-c", probe_code, str(out_file)])
                        with mock.patch.object(host, "_spawn_launch_process", side_effect=RuntimeError("capture")) as popen_mock:
                            with self.assertRaisesRegex(RuntimeError, "capture"):
                                host.launch_ue_game(
                                    sys.executable,
                                    args,
                                    mode,
                                    launch_env=("CAPTURE_TEST_ALPHA=a=b 中文", "CAPTURE_TEST_EMPTY="),
                                    launch_unset_env=("capture_test_remove",),
                                )
                        call = popen_mock.call_args
                        self._assert_unique_logical_keys(call.kwargs["env"])
                        subprocess.run(
                            call.args[0],
                            cwd=call.kwargs["cwd"],
                            env=call.kwargs["env"],
                            startupinfo=call.kwargs["startupinfo"],
                            creationflags=call.kwargs["creationflags"] | subprocess.CREATE_NO_WINDOW,
                            check=True,
                            timeout=10,
                        )
                        observed = json.loads(out_file.read_text(encoding="utf-8"))
                        self.assertEqual(
                            observed,
                            {
                                "value": "a=b 中文",
                                "empty_present": True,
                                "empty_value": "",
                                "removed_present": False,
                                "bg_present": exp_bg_present,
                                "bg_value": exp_bg_value,
                            },
                        )
                self.assertEqual(os.environ["CAPTURE_TEST_ALPHA"], "initial")
                self.assertEqual(os.environ["CAPTURE_TEST_REMOVE"], "old")

    def test_launch_env_manages_background_marker_and_api_mode_guards(self):
        base_clean = {k: v for k, v in os.environ.copy().items() if k.upper() != "UECAP_BACKGROUND"}
        with mock.patch.object(os.environ, "copy", return_value=dict(base_clean)), \
             mock.patch.object(host, "_spawn_launch_process", side_effect=RuntimeError("stop")) as popen_mock:
            with self.assertRaisesRegex(RuntimeError, "stop"):
                host.launch_ue_game(sys.executable, "", "background")
            env_bg = popen_mock.call_args.kwargs["env"]
            self._assert_unique_logical_keys(env_bg)
            self.assertEqual(env_bg["UECAP_BACKGROUND"], "1")

        base_mixed = {**base_clean, "uecap_background": "0"}
        with mock.patch.object(os.environ, "copy", return_value=dict(base_mixed)), \
             mock.patch.object(host, "_spawn_launch_process", side_effect=RuntimeError("stop")) as popen_mock:
            with self.assertRaisesRegex(RuntimeError, "stop"):
                host.launch_ue_game(sys.executable, "", "background")
            env_bg2 = popen_mock.call_args.kwargs["env"]
            self._assert_unique_logical_keys(env_bg2)
            self.assertEqual([(k, v) for k, v in env_bg2.items() if k.upper() == "UECAP_BACKGROUND"], [("UECAP_BACKGROUND", "1")])

        base_fg = {**base_clean, "uecap_background": "1"}
        with mock.patch.object(os.environ, "copy", return_value=dict(base_fg)), \
             mock.patch.object(host, "_spawn_launch_process", side_effect=RuntimeError("stop")) as popen_mock:
            with self.assertRaisesRegex(RuntimeError, "stop"):
                host.launch_ue_game(sys.executable, "", "foreground")
            env_fg = popen_mock.call_args.kwargs["env"]
            self.assertFalse(any(k.upper() == "UECAP_BACKGROUND" for k in env_fg))

        with mock.patch.object(host, "_spawn_launch_process") as popen_mock:
            for mode in ("background", "foreground"):
                for kwargs in (
                    {"launch_env": ("UECAP_BACKGROUND=1",)},
                    {"launch_env": ("uecap_background=0",)},
                    {"launch_unset_env": ("UECAP_BACKGROUND",)},
                    {"launch_unset_env": ("uecap_background",)},
                ):
                    with self.subTest(mode=mode, kwargs=kwargs):
                        with self.assertRaisesRegex(host.CaptureError, "UECAP_BACKGROUND is managed by --launch-mode"):
                            host.launch_ue_game(sys.executable, "", mode, **kwargs)
            for exe_val, mode in ((sys.executable, "attach"), ("", "background"), ("   ", "foreground")):
                with self.subTest(exe_val=exe_val, mode=mode):
                    with self.assertRaisesRegex(host.CaptureError, "require --launch-mode background or foreground and --exe"):
                        host.launch_ue_game(exe_val, "", mode, launch_env=("CAPTURE_TEST_ALPHA=1",))
            popen_mock.assert_not_called()

    def test_cli_launch_env_validation_and_early_returns(self):
        flag_pairs = (
            ["--launch-env", "CAPTURE_TEST_ALPHA=1"],
            ["--launch-unset-env", "CAPTURE_TEST_REMOVE"],
        )
        with mock.patch.object(host, "launch_ue_game") as launch_mock, \
             mock.patch.object(host, "pipe_rpc") as rpc_mock, \
             mock.patch.object(host, "run_doctor") as doctor_mock, \
             mock.patch.object(host, "resolve_pipe") as resolve_mock, \
             mock.patch.object(host, "query_process_audio_mute") as qmute_mock, \
             mock.patch.object(host, "set_process_audio_mute") as smute_mock, \
             mock.patch.object(host, "restore_process_audio_mute") as rmute_mock, \
             mock.patch.object(host, "validate_audio_capture_preconditions") as audio_pre_mock:
            for flags in flag_pairs:
                for argv in (
                    [*flags, "status"],
                    ["--launch-mode", "attach", "--exe", "game.exe", *flags, "status"],
                    ["--launch-mode", "background", *flags, "status"],
                    ["--launch-mode", "foreground", *flags, "status"],
                    ["--launch-mode", "background", "--exe", "   ", *flags, "status"],
                ):
                    with self.subTest(argv=argv):
                        rc, out, err = self._run_cli(argv)
                        self.assertEqual(rc, 1)
                        self.assertEqual(out, "")
                        payload = json.loads(err)
                        self.assertFalse(payload["ok"])
                        self.assertIn("--launch-mode background or foreground and --exe", payload["error"])

                for cmd in ("doctor", "mute-process"):
                    argv = ["--launch-mode", "background", "--exe", "game.exe", *flags, cmd]
                    with self.subTest(argv=argv):
                        rc, out, err = self._run_cli(argv)
                        self.assertEqual(rc, 1)
                        self.assertEqual(out, "")
                        payload = json.loads(err)
                        self.assertFalse(payload["ok"])
                        self.assertIn(cmd, payload["error"])

            for bad_flags in (
                ["--launch-env", "MISSING_EQUALS"],
                ["--launch-env", "UECAP_BACKGROUND=0"],
                ["--launch-unset-env", "KEY=VAL"],
            ):
                with self.subTest(bad_flags=bad_flags):
                    rc, out, err = self._run_cli([
                        "--launch-mode", "background", "--exe", "game.exe", "--no-sound",
                        *bad_flags,
                        "record", "-o", "out.mp4", "--capture-audio",
                    ])
                    self.assertEqual(rc, 1)
                    self.assertEqual(out, "")
                    self.assertFalse(json.loads(err)["ok"])

            launch_mock.assert_not_called()
            rpc_mock.assert_not_called()
            doctor_mock.assert_not_called()
            resolve_mock.assert_not_called()
            qmute_mock.assert_not_called()
            smute_mock.assert_not_called()
            rmute_mock.assert_not_called()
            audio_pre_mock.assert_not_called()

        private = "PRIVATE_VALUE_42"
        with mock.patch.object(host, "launch_ue_game") as launch, \
             mock.patch.object(host, "pipe_rpc") as rpc, \
             mock.patch.object(host, "validate_audio_capture_preconditions") as audio, \
             mock.patch.object(host, "set_process_audio_mute") as mute:
            for tail in (
                ["status", "--launch-env", f"A={private}"],
                ["status", f"--launch-env=A={private}", "--launch-env", f"B={private}"],
                ["status", "--launch-unset-env", f"K={private}"],
                ["status", f"--launch-unset-e=K={private}"],
                ["status", "--launch-e", f"A={private}"],
                [f"--la=K={private}", "status"],
                ["--launch-env", f"A={private}", "record", "--fps", private],
                ["--launch-env", f"A={private}", private],
            ):
                with self.subTest(tail=tail), mock.patch("sys.stderr", io.StringIO()) as stderr:
                    with self.assertRaises(SystemExit) as ctx:
                        host.main(["--launch-mode", "background", "--exe", "game.exe", *tail])
                    self.assertEqual(ctx.exception.code, 2)
                    self.assertIn("values hidden", stderr.getvalue())
                    self.assertNotIn(private, stderr.getvalue())
            for fn in (launch, rpc, audio, mute):
                fn.assert_not_called()

        class _StopAfterLaunch(Exception):
            pass

        for cmd_tail in (
            ["status"],
            ["window-ctl", "--mode", "query"],
            ["start", "-o", "out.mp4"],
            ["record", "-o", "out.mp4"],
        ):
            with self.subTest(cmd_tail=cmd_tail):
                with mock.patch.object(host, "launch_ue_game", side_effect=_StopAfterLaunch) as launch_mock:
                    with self.assertRaises(_StopAfterLaunch):
                        host.main([
                            "--launch-mode", "background", "--exe", "game.exe",
                            "--launch-env", "CAPTURE_TEST_ALPHA=1",
                            "--launch-unset-env", "CAPTURE_TEST_REMOVE",
                            "--launch-env", "CAPTURE_TEST_ALPHA=2",
                            *cmd_tail,
                        ])
                self.assertEqual(launch_mock.call_args.kwargs["launch_env"], ["CAPTURE_TEST_ALPHA=1", "CAPTURE_TEST_ALPHA=2"])
                self.assertEqual(launch_mock.call_args.kwargs["launch_unset_env"], ["CAPTURE_TEST_REMOVE"])

    def test_cli_launch_env_does_not_leak_values_or_alter_output(self):
        sentinel = "PRIVATE_VALUE_42"
        expected_status = {"ok": True, "pid": 7001, "hooks_installed": True, "swapchain_width": 1280}
        seen_rpcs: list[dict] = []

        def fake_rpc(_pipe: str, req: dict, timeout_s: float = 0.0):
            seen_rpcs.append(dict(req))
            return dict(expected_status)

        with mock.patch.object(host, "_spawn_launch_process", return_value=mock.Mock(pid=7001, **{"poll.return_value": None})), \
             mock.patch.object(host._LaunchTree, "refresh", return_value=[7001]), \
             mock.patch.object(host, "_pipe_availability", return_value="ready"), \
             mock.patch.object(host, "pipe_rpc", side_effect=fake_rpc):
            res_tuple = host.launch_ue_game(
                sys.executable, "", "foreground", wait_pipe_s=2.0,
                launch_env=(f"CAPTURE_TEST_PRIVATE={sentinel}",),
            )
        self.assertIsInstance(res_tuple, tuple)
        self.assertEqual(len(res_tuple), 2)
        self.assertEqual(res_tuple[1], 7001)
        self.assertEqual(seen_rpcs, [{"op": "status"}])
        self.assertNotIn(sentinel, json.dumps(seen_rpcs))

        seen_rpcs.clear()
        with mock.patch.object(host, "launch_ue_game", return_value=(r"\\.\pipe\ue4ss_capture_7001", 7001)), \
             mock.patch.object(host, "pipe_rpc", side_effect=fake_rpc):
            rc, out, err = self._run_cli([
                "--launch-mode", "foreground", "--exe", "game.exe",
                "--launch-env", f"CAPTURE_TEST_PRIVATE={sentinel}",
                "status",
            ])
        self.assertEqual(rc, 0)
        self.assertEqual(err, "")
        self.assertEqual(json.loads(out), expected_status)
        self.assertNotIn(sentinel, out)
        self.assertEqual(seen_rpcs, [{"op": "status"}])

        for argv in (
            ["--launch-env", f"CAPTURE_TEST_PRIVATE={sentinel}", "status"],
            ["--launch-mode", "background", "--exe", "game.exe", "--launch-env", f"CAPTURE_TEST_PRIVATE={sentinel}", "doctor"],
            ["--launch-mode", "background", "--exe", "game.exe", "--launch-env", f"NO_EQ_{sentinel}", "status"],
            ["--launch-mode", "background", "--exe", "game.exe", "--launch-env", f"={sentinel}", "status"],
            ["--launch-mode", "background", "--exe", "game.exe", "--launch-env", f"CAPTURE_TEST_PRIVATE={sentinel}\x00", "status"],
            ["--launch-mode", "background", "--exe", "game.exe", "--launch-env", f"UECAP_BACKGROUND={sentinel}", "status"],
            ["--launch-mode", "background", "--exe", "game.exe", "--launch-unset-env", f"CAPTURE_TEST_PRIVATE={sentinel}", "status"],
        ):
            with self.subTest(argv=argv):
                rc, out, err = self._run_cli(argv)
                self.assertEqual(rc, 1)
                self.assertEqual(out, "")
                self.assertNotIn(sentinel, err)

    def test_launch_timeout_diagnostics_and_no_double_dot(self):
        fake_p = mock.Mock(pid=9101, **{"poll.return_value": None})
        pipe = r"\\.\pipe\ue4ss_capture_9101"

        with mock.patch.object(host, "_spawn_launch_process", return_value=fake_p), \
             mock.patch.object(host._LaunchTree, "refresh", return_value=[9101]), \
             mock.patch.object(host, "_pipe_availability", return_value="absent"):
            with self.assertRaises(host.CaptureError) as cm:
                host.launch_ue_game(sys.executable, "", "foreground", wait_pipe_s=0.1)
        msg = str(cm.exception)
        self.assertIn("no capture pipe appeared in the launch process tree", msg)
        self.assertNotIn("..", msg)

        def fail_status_and_restore(_pipe, payload, timeout_s=None):
            if payload.get("op") == "status":
                raise host.CaptureError("status timed out.")
            raise host.CaptureError("RPC deadline expired")

        with mock.patch.object(host, "_spawn_launch_process", return_value=fake_p), \
             mock.patch.object(host._LaunchTree, "refresh", return_value=[9101]), \
             mock.patch.object(host, "_pipe_availability", return_value="ready"), \
             mock.patch.object(host, "_push_pid_windows_to_bottom", return_value=0), \
             mock.patch.object(host, "pipe_rpc", side_effect=fail_status_and_restore):
            with self.assertRaises(host.CaptureError) as cm:
                host.launch_ue_game(sys.executable, "", "background", wait_pipe_s=0.1)
        msg = str(cm.exception)
        self.assertIn(f"pipe {pipe} appeared but status RPC failed", msg)
        self.assertIn("status timed out", msg)
        self.assertIn(". Native window rollback failed: RPC deadline expired", msg)
        self.assertNotIn("..", msg)

        calls = {"n": 0}

        def status_then_fail(_pipe, payload, timeout_s=None):
            if payload.get("op") == "status":
                calls["n"] += 1
                if calls["n"] == 1:
                    return {"ok": True, "pid": 9101, "hooks_installed": True, "swapchain_width": 0, "swapchain_height": 0}
                raise host.CaptureError("pipe stalled")
            return {"ok": True, "sticky_bottom": False}

        with mock.patch.object(host, "_spawn_launch_process", return_value=fake_p), \
             mock.patch.object(host._LaunchTree, "refresh", return_value=[9101]), \
             mock.patch.object(host, "_pipe_availability", return_value="ready"), \
             mock.patch.object(host, "pipe_rpc", side_effect=status_then_fail):
            with self.assertRaises(host.CaptureError) as cm:
                host.launch_ue_game(sys.executable, "", "foreground", wait_pipe_s=0.35)
        msg = str(cm.exception)
        self.assertIn("responded (pid=9101, hooks_installed=True, swapchain=0x0)", msg)
        self.assertIn("latest status RPC failed", msg)
        self.assertIn("pipe stalled", msg)
        self.assertNotIn("..", msg)

    def test_launch_fails_fast_when_root_exits_without_descendants(self):
        real_popen = subprocess.Popen
        spawned: list[subprocess.Popen] = []

        def spawn_exit_42(_cmd, *, cwd=None, env=None, startupinfo=None, creationflags=0):
            p = real_popen(
                [sys.executable, "-c", "import sys; sys.exit(42)"],
                cwd=cwd,
                env=env,
                startupinfo=startupinfo,
                creationflags=creationflags | subprocess.CREATE_NO_WINDOW,
            )
            spawned.append(p)
            return p

        t0 = time.monotonic()
        with mock.patch.object(host, "_spawn_launch_process", side_effect=spawn_exit_42), \
             mock.patch.object(host, "_late_launch_pipe") as late_mock:
            with self.assertRaises(host.CaptureError) as cm:
                host.launch_ue_game(sys.executable, "", "background", wait_pipe_s=10.0)
        elapsed = time.monotonic() - t0
        for p in spawned:
            p.wait(timeout=5)
        msg = str(cm.exception)
        self.assertLess(elapsed, 4.0, f"Expected fail-fast exit, took {elapsed:.2f}s")
        self.assertIn("exited with code 42", msg)
        self.assertIn("no capture pipe appeared in the launch process tree", msg)
        self.assertNotIn("may still be initializing", msg)
        late_mock.assert_not_called()

    def test_launch_tree_unknown_and_parent_lifetime(self):
        tree = host._LaunchTree(10)
        k = tree.k32 = mock.Mock()
        k.OpenProcess.side_effect = lambda _rights, _inherit, pid: None if pid == 40 else pid
        k.WaitForSingleObject.side_effect = lambda h, _ms: {10: 0, 20: 258, 50: 0xFFFFFFFF}[h]
        times = {10: 100, 20: 120, 30: 220, 50: 130, 60: 90}

        def get_times(handle, *, exited=False):
            if exited:
                self.assertEqual(handle, 10)
                return 200
            return times[handle]

        rows = [(pid, 10, "child") for pid in (20, 30, 40, 50, 60)]
        with mock.patch.object(tree, "_times", side_effect=get_times), \
             mock.patch.object(host, "_iter_toolhelp_processes", return_value=rows) as snap:
            try:
                self.assertEqual(tree.refresh(), [20])
                self.assertEqual(set(tree.handles), {10, 20, 50})
                self.assertFalse(tree.all_exited)
                rows.clear()
                self.assertEqual(tree.refresh(), [20])  # known survivor missing from snapshot
                self.assertEqual(snap.call_count, 2)
                k.WaitForSingleObject.side_effect = lambda h, _ms: 0xFFFFFFFF
                self.assertEqual(tree.refresh(), [])
                self.assertFalse(tree.all_exited)
            finally:
                tree.close()
        self.assertCountEqual([c.args[0] for c in k.CloseHandle.call_args_list], list(times))

    def test_transient_launcher_job_survives_close(self):
        with tempfile.TemporaryDirectory() as td:
            folder = Path(td)
            child = folder / "transient.py"
            child.write_text(textwrap.dedent(r"""
                import os, subprocess, sys, time
                from pathlib import Path
                folder = Path(__file__).parent
                stage = int(sys.argv[1])
                (folder / str(stage)).write_text(str(os.getpid()))
                if stage < 2:
                    subprocess.Popen([sys.executable, "-B", __file__, str(stage + 1)],
                                     creationflags=subprocess.CREATE_NO_WINDOW)
                else:
                    for _ in range(500):
                        if (folder / "release").exists():
                            (folder / "survived").touch()
                            break
                        time.sleep(0.01)
            """), encoding="utf-8")
            tree = host._spawn_launch_process(
                subprocess.list2cmdline([sys.executable, "-B", str(child), "0"]),
                cwd=td, env=os.environ.copy(), startupinfo=subprocess.STARTUPINFO(),
                creationflags=subprocess.CREATE_NO_WINDOW,
            )
            try:
                # No refresh until the root and its intermediate child have both exited.
                limit = time.monotonic() + 4
                while time.monotonic() < limit:
                    if (folder / "2").exists() and (folder / "2").read_text() and tree.poll() == 0:
                        mid = int((folder / "1").read_text())
                        if not host._is_pid_alive(mid):
                            break
                    time.sleep(.02)
                self.assertIsNotNone(tree.job)
                self.assertFalse(host._is_pid_alive(mid))
                leaf = int((folder / "2").read_text())
                self.assertIn(leaf, tree.refresh())
                self.assertNotIn(mid, tree.handles)
                self.assertFalse(tree.all_exited)
            finally:
                tree.close()
                (folder / "release").touch()
                for _ in range(100):
                    if (folder / "survived").exists():
                        break
                    time.sleep(.02)
            self.assertIsNone(tree.job)
            self.assertFalse(tree.handles)
            self.assertTrue((folder / "survived").exists(), "closing the job terminated a live descendant")

    def test_launch_job_assignment_failure_resumes_root(self):
        original = host._LaunchTree.__init__
        def restricted(tree, pid):
            original(tree, pid)
            tree.k32.AssignProcessToJobObject = lambda *_args: False
        with mock.patch.object(host._LaunchTree, "__init__", restricted):
            tree = host._spawn_launch_process(
                subprocess.list2cmdline([sys.executable, "-B", "-c", "raise SystemExit(23)"]),
                cwd=os.getcwd(), env=os.environ.copy(), startupinfo=subprocess.STARTUPINFO(),
                creationflags=subprocess.CREATE_NO_WINDOW,
            )
        try:
            self.assertIsNone(tree.job)
            self.assertEqual(tree.k32.WaitForSingleObject(tree._root_handle, 4000), 0)
            self.assertEqual(tree.poll(), 23)
            self.assertEqual(tree.refresh(), [])
            self.assertTrue(tree.all_exited)
        finally:
            tree.close()

    def test_launch_multilevel_real_pipe_and_background_rollback(self):
        # Wait for a real sample of B before spawning C. Pause the next sample
        # until B exits, leaving only the pinned parent identity as evidence.
        with tempfile.TemporaryDirectory() as td:
            script = Path(td) / "launch_tree.py"
            script.write_text(textwrap.dedent(r"""
                import ctypes, json, os, subprocess, sys, threading, time
                from ctypes import wintypes
                from pathlib import Path
                folder = Path(__file__).parent
                role = sys.argv[1]
                (folder / role).write_text(str(os.getpid()))
                def spawn(role):
                    subprocess.Popen([sys.executable, "-B", __file__, role], creationflags=subprocess.CREATE_NO_WINDOW)
                if role == "root":
                    spawn("middle")
                elif role == "middle":
                    for _ in range(500):
                        if (folder / "observed").exists():
                            spawn("leaf")
                            break
                        time.sleep(.01)
                else:
                    k = ctypes.WinDLL("kernel32", use_last_error=True)
                    k.CreateNamedPipeW.restype = wintypes.HANDLE
                    pipe = r"\\.\pipe\ue4ss_capture_" + str(os.getpid())
                    def serve():
                        for _ in range(10):
                            h = wintypes.HANDLE(k.CreateNamedPipeW(pipe, 3, 6, 1, 65536, 65536, 100, None))
                            k.ConnectNamedPipe(h, None)
                            data, n = ctypes.create_string_buffer(2048), wintypes.DWORD()
                            if not k.ReadFile(h, data, len(data), ctypes.byref(n), None):
                                k.CloseHandle(h)
                                continue
                            req = json.loads(data.raw[:n.value])
                            mode = req.get("mode")
                            if mode == "restore":
                                (folder / "restored").touch()
                            answer = dict(ok=not mode or mode == "restore", pid=os.getpid(),
                                          hooks_installed=True, swapchain_width=1280)
                            raw = json.dumps(answer).encode()
                            k.WriteFile(h, raw, len(raw), ctypes.byref(n), None)
                            k.FlushFileBuffers(h)
                            k.DisconnectNamedPipe(h)
                            k.CloseHandle(h)
                    threading.Thread(target=serve, daemon=True).start()
                    for _ in range(1000):
                        if (folder / "done").exists():
                            break
                        time.sleep(.01)
                    (folder / "finished").touch()
            """), encoding="utf-8")
            for mode in ("foreground", "background"):
                folder = Path(td) / mode
                folder.mkdir()
                child = folder / script.name
                child.write_bytes(script.read_bytes())
                original = host._LaunchTree.refresh
                observed = []
                def refresh(tree):
                    result = original(tree)
                    mid = folder / "middle"
                    if not observed and mid.exists() and mid.read_text() and int(mid.read_text()) in result:
                        observed.append(tree)
                        (folder / "observed").touch()
                        self.assertEqual(tree.k32.WaitForSingleObject(tree.handles[int(mid.read_text())], 4000), 0)
                    return result
                try:
                    args = subprocess.list2cmdline(["-B", str(child), "root"])
                    with mock.patch.object(host._LaunchTree, "refresh", refresh):
                        if mode == "foreground":
                            pipe, pid = host.launch_ue_game(sys.executable, args, mode, wait_pipe_s=5)
                            self.assertEqual(pid, int((folder / "leaf").read_text()))
                            self.assertTrue(pipe.endswith("_" + str(pid)))
                        else:
                            with self.assertRaisesRegex(host.CaptureError, "unocclude_bottom"):
                                host.launch_ue_game(sys.executable, args, mode, wait_pipe_s=5)
                            self.assertTrue((folder / "restored").exists())
                    self.assertTrue(observed)
                    self.assertFalse(observed[0].handles)
                finally:
                    (folder / "done").touch()
                    for _ in range(150):
                        if (folder / "finished").exists():
                            break
                        time.sleep(0.02)

    def test_busy_pipe_is_present_and_late_probe_retries(self):
        k = ctypes.WinDLL("kernel32", use_last_error=True)
        k.CreateNamedPipeW.restype = k.CreateFileW.restype = wintypes.HANDLE
        pid = os.getpid()
        prefix = "capture_test_" + uuid.uuid4().hex + "_"
        pipe = rf"\\.\pipe\{prefix}{pid}"
        server = k.CreateNamedPipeW(pipe, 3, 6, 1, 65536, 65536, 100, None)
        self.assertNotEqual(server, host.INVALID_HANDLE_VALUE)
        self.addCleanup(k.CloseHandle, wintypes.HANDLE(server))
        client = k.CreateFileW(pipe, 0xC0000000, 0, None, 3, 0, None)
        self.assertNotEqual(client, host.INVALID_HANDLE_VALUE)
        self.addCleanup(k.CloseHandle, wintypes.HANDLE(client))
        self.assertTrue(host._pipe_exists_fast(pipe))
        self.assertEqual(host._pipe_availability(pipe), "busy")
        with mock.patch.object(host, "_CAPTURE_PIPE_PREFIX", prefix), \
             mock.patch.object(host, "_spawn_launch_process", return_value=mock.Mock(pid=pid, **{"poll.return_value": None})), \
             mock.patch.object(host, "pipe_rpc") as rpc, \
             mock.patch.object(host._LaunchTree, "refresh", return_value=[pid]):
            with self.assertRaisesRegex(host.CaptureError, "was busy"):
                host.launch_ue_game(sys.executable, "", "foreground", wait_pipe_s=.12)
            rpc.assert_not_called()
            tree = host._LaunchTree(pid)
            try:
                with mock.patch.object(host, "_pipe_availability", side_effect=["busy", "ready"]) as check:
                    self.assertEqual(host._late_launch_pipe(tree), pipe)
                    self.assertEqual(check.call_count, 2)
            finally:
                tree.close()

    def test_cli_contracts_and_keep_boot_mute(self):
        # Reject explicit --pacing realtime + --audio-mode deterministic at preflight.
        with self.assertRaisesRegex(host.CaptureError, "unsupported_audio_pacing_combination"):
            host.validate_audio_capture_preconditions(
                capture_audio=True,
                audio_mode="deterministic",
                pacing="realtime",
                check_live_sessions=False,
            )
        # host_deadline_reached fails verification unless a legitimate auto-stop completed.
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            out_mp4 = Path(td) / "deadline_clip.mp4"
            out_mp4.write_bytes(b"\x00\x00\x00\x18ftypmp42")
            st_trunc = {
                "ok": True, "recording": False, "state": "completed", "session_id": 7,
                "stop_reason": "manual_stop", "encoded_frames": 10, "expected_frames": 10,
                "output_path": str(out_mp4), "host_deadline_reached": True,
                "ffprobe": {"streams": [{"nb_read_frames": "10"}]},
            }
            ok_t, err_t = host._verify_completed_session(st_trunc, 7, str(out_mp4))
            self.assertFalse(ok_t)
            self.assertIn("Host wait deadline", err_t)
            st_trunc["stop_reason"] = "max_frames_reached"
            ok_c, err_c = host._verify_completed_session(st_trunc, 7, str(out_mp4))
            self.assertTrue(ok_c, err_c)

            # Mux branch validates sidecar existence and session_id/backend/ok match.
            sc_path = Path(td) / "deadline_clip.mp4.audio.json"
            st_mux = {
                "session_id": 11, "session_audio": True, "pacing_mode": "game_tick",
                "audio_delivery": "mux", "audio_codec": "aac",
                "audio": {"ok": True, "backend": "virtual_wasapi", "sidecar_path": str(sc_path)},
            }
            with mock.patch.object(host, "_file_has_audio_stream", return_value=True):
                self.assertFalse(host._verify_session_audio_deliverables(st_mux, str(out_mp4))[0])
                sc_path.write_text(json.dumps({"ok": True, "session_id": 99, "backend": "virtual_wasapi"}), encoding="utf-8")
                ok_mm, err_mm = host._verify_session_audio_deliverables(st_mux, str(out_mp4))
                self.assertFalse(ok_mm)
                self.assertIn("session_id mismatch", err_mm)
                sc_path.write_text(json.dumps({"ok": True, "session_id": 11, "backend": "virtual_wasapi"}), encoding="utf-8")
                self.assertTrue(host._verify_session_audio_deliverables(st_mux, str(out_mp4))[0])

            # starting -> draining transition during GT ACK poll proceeds to wait without abort.
            calls = []
            def fake_rpc(_pipe, payload, **_kw):
                calls.append(payload.get("op"))
                op = payload.get("op")
                if op == "start":
                    return {"ok": True, "recording": True, "state": "starting", "session_id": 12, "request_id": payload["request_id"]}
                if op == "status":
                    return {"ok": True, "recording": True, "state": "draining", "session_id": 12, "request_id": calls_req[0]}
                if op == "wait":
                    return {
                        "ok": True, "recording": False, "state": "completed", "session_id": 12,
                        "request_id": calls_req[0], "stop_reason": "max_frames_reached",
                        "encoded_frames": 1, "expected_frames": 1, "output_path": str(out_mp4),
                    }
                return {"ok": True}
            calls_req = []
            orig_fake = fake_rpc
            def track_rpc(pipe, payload, **kw):
                if payload.get("op") == "start":
                    calls_req.append(payload["request_id"])
                return orig_fake(pipe, payload, **kw)
            with mock.patch.object(host, "resolve_pipe", return_value=(r"\\.\pipe\ue4ss_capture_4455", {"pid": 4455})), \
                 mock.patch.object(host, "pipe_rpc", side_effect=track_rpc), \
                 mock.patch.object(host, "probe_video_file", return_value={"streams": [{"nb_read_frames": "1"}]}), \
                 mock.patch("sys.stdout", new_callable=io.StringIO):
                rc = host.main(["--pid", "4455", "record", "-o", str(out_mp4), "--max-frames", "1", "--window-mode", "keep"])
            self.assertEqual(rc, 0)
            self.assertIn("wait", calls)
            self.assertNotIn("stop", calls)

        # --keep-boot-mute requires --mute-boot, conflicts with --mute-until-record, and persists snapshot on status.
        with mock.patch("sys.stderr", new_callable=io.StringIO):
            self.assertNotEqual(host.main(["--keep-boot-mute", "status"]), 0)
            self.assertNotEqual(host.main(["--mute-boot", "--keep-boot-mute", "--mute-until-record", "status"]), 0)
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            snap_file = host._mute_state_file(4456)
            self.assertEqual(snap_file.parent, Path(td))
            def fake_launch(_exe, _args, _mode, **kw):
                kw["mute_snapshot"][("dev0", "inst0", 4456)] = False
                return (r"\\.\pipe\ue4ss_capture_4456", 4456)
            with mock.patch.object(host, "launch_ue_game", side_effect=fake_launch), \
                 mock.patch.object(host, "pipe_rpc", return_value={"ok": True, "pid": 4456}), \
                 mock.patch.object(host, "restore_process_audio_mute") as rmute, \
                 mock.patch("sys.stdout", new_callable=io.StringIO):
                rc_km = host.main(["--launch-mode", "background", "--exe", sys.executable, "--mute-boot", "--keep-boot-mute", "status"])
            self.assertEqual(rc_km, 0)
            rmute.assert_not_called()
            self.assertTrue(snap_file.is_file())

    def test_start_drain_ack_and_window_sample(self):
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            for phase in ("ack", "window", "push"):
                for result in ("completed", "failed", "idle", "ok_false", "wrong_id", "wrong_request",
                               "engine_options_failed", "engine_ack_timeout", "last_error"):
                    with self.subTest(phase=phase, result=result):
                        owner = {}
                        events = []
                        def rpc(_pipe, req, **kwargs):
                            op = req["op"]
                            events.append(op)
                            if op == "start":
                                owner.update(session_id=27, request_id=req["request_id"])
                                return dict(owner, state="starting" if phase == "ack" else "recording", ok=True)
                            if op == "stop":
                                self.assertEqual(req["expected_session_id"], 27)
                                self.assertEqual(req["expected_request_id"], owner["request_id"])
                                return dict(owner, state="failed", recording=False, ok=False)
                            if op == "window_ctl":
                                self.assertEqual(phase, "push")
                                return dict(ok=True, hwnd=12)
                            self.assertEqual(op, "status")
                            if not owner:
                                return {"pid": 4457, "state": "idle", "ok": True}
                            count = events[events.index("start"):].count("status")
                            if phase == "push" and count == 1:
                                return dict(owner, state="recording", recording=True, ok=True)
                            if count == (2 if phase == "push" else 1):
                                reply = dict(owner, state="draining", recording=True, ok=True)
                                if result.startswith("engine_"):
                                    reply["stop_reason"] = result
                                elif result == "last_error":
                                    reply["last_error"] = "failed handshake"
                                elif result == "ok_false":
                                    reply["ok"] = False
                                return reply
                            reply = dict(owner, state="completed", ok=True, recording=False, encoded_frames=1)
                            if result == "wrong_id":
                                reply["session_id"] += 1
                            elif result == "wrong_request":
                                reply["request_id"] = "different"
                            elif result in ("idle", "failed"):
                                reply["state"] = result
                            return reply
                        def launch(*args, **kwargs):
                            kwargs["mute_snapshot"][("dev", "a", 4457)] = False
                            return "mock", 4457
                        args = ["--launch-mode", "background", "--exe", sys.executable, "--mute-boot",
                                "start", "-o", str(Path(td) / "one.mp4"), "--max-frames", "1"]
                        if phase != "ack":
                            args += ["--window-mode", "unocclude_bottom"]
                        with mock.patch.object(host, "launch_ue_game", side_effect=launch), \
                             mock.patch.object(host, "_before_window_rpc", return_value={}), \
                             mock.patch.object(host, "_push_target_tree_windows_for_unocclude_bottom", return_value={"ok": False}), \
                             mock.patch.object(host, "_get_foreground_hwnd", return_value=0), \
                             mock.patch.object(host, "pipe_rpc", side_effect=rpc), \
                             mock.patch.object(host, "restore_process_audio_mute", side_effect=lambda *a, **k: events.append("restore")):
                            rc, out, err = self._run_cli(args)
                        if result == "completed":
                            self.assertEqual(rc, 0, err)
                            self.assertEqual(json.loads(out)["state"], "completed")
                            if phase == "push":
                                self.assertTrue(json.loads(out)["host_window"]["completed_during_push"])
                            self.assertNotIn("stop", events)
                            self.assertTrue(host._mute_state_file(4457).is_file())
                            host._mute_state_file(4457).unlink()
                        else:
                            self.assertEqual(rc, 1, (out, err))
                            self.assertFalse(host._mute_state_file(4457).exists())
                            self.assertLess(events.index("stop"), events.index("restore"))

    def test_drain_deadline_and_failed_ack_before_unmute(self):
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            with mock.patch.object(host.time, "monotonic", side_effect=[0, 31]), \
                 mock.patch.object(host.time, "sleep"), mock.patch.object(host, "pipe_rpc") as rpc:
                with self.assertRaisesRegex(host.CaptureError, "deadline"):
                    host._check_start_status("mock", dict(ok=True, session_id=7, request_id="r", state="draining"),
                                             "r", 7, wait_for_drain=True)
                rpc.assert_not_called()
            for command, ack_state in (("start", "draining"), ("record", "draining"), ("start", "starting")):
                events, owner = [], {}
                def launch(*args, **kwargs):
                    kwargs["mute_snapshot"][("dev", "session", 4457)] = False
                    return "mock", 4457
                def answer(_pipe, req, **kwargs):
                    events.append(req["op"])
                    if req["op"] == "start":
                        owner.update(session_id=1, request_id=req["request_id"])
                        return dict(owner, state="starting", ok=True)
                    if req["op"] == "status" and owner:
                        self.assertEqual(events[-2], "start")
                        return dict(owner, state=ack_state, ok=ack_state == "draining", last_error="engine_ack_timeout")
                    return {"ok": True, "state": "idle"}
                with mock.patch.object(host, "launch_ue_game", side_effect=launch), \
                     mock.patch.object(host, "pipe_rpc", side_effect=answer), \
                     mock.patch.object(host, "restore_process_audio_mute", side_effect=lambda *a, **k: events.append("restore")):
                    rc, _, err = self._run_cli(["--launch-mode", "background", "--exe", sys.executable, "--mute-until-record",
                                                command, "-o", str(Path(td) / "one.mp4")])
                self.assertEqual(rc, 1)
                self.assertIn("engine_ack_timeout", err)
                self.assertEqual(events[-2:], ["stop", "restore"])

    def test_video_only_and_sidecar_identity(self):
        with tempfile.TemporaryDirectory() as td, mock.patch.object(host, "_file_has_audio_stream") as probe:
            video = str(Path(td) / "clip.mp4")
            path = Path(video + ".audio.json")
            for mode in ("wav", "mux", "both"):
                audio = dict(backend="video_only", tier="video_only", ok=True, output_path="", sidecar_path=str(path),
                             audio_delivery=mode, tier_reason="video_only_opted_in_on_audio_unavailable")
                st = dict(session_audio=True, session_id=1, audio_delivery=mode, audio=audio)
                evidence = dict(audio, session_id=1)
                path.write_text(json.dumps(evidence), encoding="utf-8")
                self.assertEqual(host._verify_session_audio_deliverables(st, video), (True, ""))
                self.assertIs(st["audio_muxed"], False)
                self.assertFalse(host._verify_session_audio_deliverables(
                    dict(st, allow_video_only_on_audio_unavailable=False), video)[0])
                self.assertFalse(host._verify_session_audio_deliverables(dict(st, audio=dict(audio, ok=False)), video)[0])
                path.unlink()
                self.assertFalse(host._verify_session_audio_deliverables(st, video)[0])
            probe.assert_not_called()
            audio = dict(backend="process_loopback", ok=True, output_path="", sidecar_path=str(path))
            st = dict(session_audio=True, session_id=1, audio_delivery="mux", audio=audio)
            evidence = dict(audio, session_id=1, audio_delivery="mux")
            probe.return_value = True
            for key, bad in (("session_id", True), ("session_id", 1.0), ("session_id", 2), ("backend", ""),
                             ("backend", "video_only"), ("backend", None), ("ok", 0), ("ok", False),
                             ("output_path", "old.wav"), ("output_path", None), ("audio_delivery", "wav")):
                with self.subTest(key=key, bad=bad):
                    path.write_text(json.dumps({**evidence, key: bad}), encoding="utf-8")
                    ok, msg = host._verify_session_audio_deliverables(st, video)
                    self.assertFalse(ok)
                    self.assertIn(key, msg)
            for valid in (evidence, {"ok": True}):
                path.write_text(json.dumps(valid), encoding="utf-8")
                self.assertTrue(host._verify_session_audio_deliverables(st, video)[0])

    def test_keep_boot_mute_dispatch_and_rpc_contract(self):
        keep = ["--mute-boot", "--keep-boot-mute"]
        with mock.patch.object(host, "run_doctor") as doctor, mock.patch.object(host, "resolve_pipe") as resolve, \
             mock.patch.object(host, "query_process_audio_mute") as query:
            for cmd in (["doctor"], ["mute-process"], ["record", "-o", "one.mp4"], ["stop"], ["wait"]):
                rc, out, err = self._run_cli(["--pid", "4458", *keep, *cmd])
                self.assertEqual((rc, out), (1, ""))
                self.assertIn("--keep-boot-mute", err)
            doctor.assert_not_called()
            resolve.assert_not_called()
            query.assert_not_called()

        def launch(*args, **kwargs):
            kwargs["mute_snapshot"][("dev", "boot", 4458)] = False
            return "mock", 4458
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}), \
             mock.patch.object(host, "launch_ue_game", side_effect=launch):
            for cmd in ("status", "probe"):
                argv = ["--launch-mode", "background", "--exe", sys.executable, *keep, cmd]
                for reply in ({"ok": False, "state": "failed"}, {"ok": 1}, {}, host.CaptureError("pipe closed")):
                    with mock.patch.object(host, "pipe_rpc", side_effect=[reply]), \
                         mock.patch.object(host, "restore_process_audio_mute") as restore:
                        rc, out, err = self._run_cli(argv)
                    if isinstance(reply, Exception):
                        self.assertEqual(rc, 1)
                    else:
                        self.assertEqual(rc, 0, err)
                        self.assertEqual(json.loads(out), reply)
                    restore.assert_called_once_with({("dev", "boot", 4458): False}, root_pid=4458)
                    self.assertFalse(host._mute_state_file(4458).exists())

    def test_idle_failure_preserves_prior_mute(self):
        pid = 4459
        old, late = ("dev", "old", pid), ("dev", "late", pid)
        backend = _FakeWasapiBackend([
            dict(device_id="dev", session_instance_id=k[1], pid=pid, muted=(k == old)) for k in (old, late)
        ])
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}), \
             mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", backend), \
             mock.patch.object(host, "_process_tree", return_value=[pid]):
            path = host._save_mute_snapshot_file(pid, {old: False})
            original = path.read_bytes()
            def answer(_pipe, req, **kwargs):
                if req["op"] == "status":
                    return dict(pid=pid, state="idle", ok=True)
                self.assertEqual(req["op"], "start")
                self.assertTrue(all(s["muted"] for s in backend.sessions))
                if isinstance(result, Exception):
                    raise result
                return result
            args = ["--pid", str(pid), "--mute-boot", "--keep-boot-mute", "start", "-o", str(Path(td) / "one.mp4")]
            exc = host.CaptureError("not sent")
            exc.rpc_sent = False
            with mock.patch.object(host, "pipe_rpc", side_effect=answer):
                for result in (dict(ok=False, error="rejected"), exc):
                    rc, _, err = self._run_cli(args)
                    self.assertEqual(rc, 1, err)
                    self.assertEqual([s["muted"] for s in backend.sessions], [True, False])
                    self.assertEqual(path.read_bytes(), original)
                result = dict(ok=True, state="recording", session_id=8)
                rc, _, err = self._run_cli(args)
                self.assertEqual(rc, 0, err)
                self.assertEqual(host._load_mute_snapshot_file(pid), {old: False, late: False})

    def test_mute_state_cross_process_merge_and_atomic_replace(self):
        pid = os.getpid()
        old, late = ("dev", "old", pid), ("dev", "late", pid)
        child = textwrap.dedent("""
            import sys
            sys.path.insert(0, "host")
            import uecap_agent as host
            pid = int(sys.argv[1])
            print("ready", flush=True)
            host._save_mute_snapshot_file(pid, {("dev", "old", pid): True, ("dev", "late", pid): False})
        """)
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            path = host._save_mute_snapshot_file(pid, {old: False})
            with host._mute_state_lock(pid):
                proc = subprocess.Popen([sys.executable, "-B", "-c", child, str(pid)], cwd=REPO_ROOT,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                        creationflags=subprocess.CREATE_NO_WINDOW)
                self.assertEqual(proc.stdout.readline().strip(), "ready")
                with self.assertRaises(subprocess.TimeoutExpired):
                    proc.wait(timeout=.1)
            _, err = proc.communicate(timeout=10)
            self.assertEqual(proc.returncode, 0, err)
            self.assertEqual(host._load_mute_snapshot_file(pid), {old: False, late: False})
            original = path.read_bytes()
            with mock.patch.object(host.os, "replace", side_effect=OSError("locked")), \
                 self.assertRaises(host.CaptureError):
                host._save_mute_snapshot_file(pid, {("dev", "third", pid): True})
            self.assertEqual(path.read_bytes(), original)
            self.assertEqual(list(Path(td).iterdir()), [path])
            with host._mute_state_lock(pid):
                host._forget_restored_mute_locked(pid, {old: False})
            self.assertEqual(host._load_mute_snapshot_file(pid), {late: False})

    def test_mute_process_and_terminal_restore(self):
        pid = 4460
        prefix = ["--pid", str(pid)]
        backend = _FakeWasapiBackend([
            dict(device_id="dev", session_instance_id=str(i), pid=pid, muted=bool(i)) for i in range(2)
        ])
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}), \
             mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", backend), \
             mock.patch.object(host, "_process_tree", return_value=[pid]), \
             mock.patch.object(host, "pipe_rpc", side_effect=lambda *a, **kw: dict(
                 ok=True, pid=pid, state="completed", recording=False, encoded_frames=1)):
            for restore in (["mute-process", "--mode", "restore"], ["stop", "--restore-mute"], ["wait", "--restore-mute"]):
                for _ in range(2):
                    rc, _, err = self._run_cli([*prefix, "mute-process", "--mode", "mute"])
                    self.assertEqual(rc, 0, err)
                self.assertTrue(all(s["muted"] for s in backend.sessions))
                rc, _, err = self._run_cli([*prefix, *restore])
                self.assertEqual(rc, 0, err)
                self.assertEqual([s["muted"] for s in backend.sessions], [False, True])
                self.assertFalse(host._mute_state_file(pid).exists())


    def test_guarded_stop_never_restores_foreign_session(self):
        with mock.patch.object(host, "pipe_rpc", return_value=dict(
            ok=False, owner_mismatch=True, session_id=8, request_id="new", state="completed"
        )) as rpc, mock.patch.object(host, "_finish_window_restore") as restore:
            rc, _, err = self._run_cli(["--pid", str(os.getpid()), "stop", "--expected-session-id", "7",
                                        "--expected-request-id", "original"])
            self.assertEqual(rc, 1)
            self.assertTrue(json.loads(err)["owner_mismatch"])
            self.assertEqual(rpc.call_args.args[1], dict(op="stop", timeout_ms=30000,
                                                         expected_session_id=7, expected_request_id="original"))
            restore.assert_not_called()

    def test_late_mute_baseline_and_newer_claim(self):
        pid = os.getpid()
        key = ("dev", "late", pid)
        backend = _FakeWasapiBackend([dict(device_id=key[0], session_instance_id=key[1], pid=pid, muted=False)])
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}), \
             mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", backend), \
             mock.patch.object(host, "_process_tree", return_value=[pid]):
            def rpc(_, req, **kwargs):
                if req["op"] == "status":
                    return dict(ok=True, state="idle", pid=pid)
                self.assertEqual(req["op"], "start")
                self.assertTrue(backend.sessions[0]["muted"])
                self.assertIs(host._load_mute_snapshot_file(pid)[key], False)
                old = {}
                with host._mute_state_lock(pid):
                    consumed = host._read_mute_snapshot_locked(pid, old)
                host._change_saved_mute(pid, True)
                with host._mute_state_lock(pid):
                    host._forget_restored_mute_locked(pid, consumed, old)
                self.assertEqual(host._load_mute_snapshot_file(pid), {key: False})
                return dict(ok=success, session_id=7, request_id=req["request_id"], state="recording")
            with mock.patch.object(host, "pipe_rpc", side_effect=rpc):
                for success in (True, False):
                    rc, _, err = self._run_cli(["--pid", str(pid), "--mute-boot", "--keep-boot-mute",
                                               "start", "-o", str(Path(td) / "clip.mp4")])
                    self.assertEqual(rc, 0 if success else 1, err)
                    self.assertTrue(backend.sessions[0]["muted"])
                    host._restore_saved_mute(pid)
                    self.assertFalse(backend.sessions[0]["muted"])

    def test_pause_before_precheck_and_through_split_capture(self):
        pid = os.getpid()
        backend = _FakeWasapiBackend([dict(device_id="dev", session_instance_id="late", pid=pid, muted=False)])
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}), \
             mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", backend), \
             mock.patch.object(host, "_process_tree", return_value=[pid]), \
             mock.patch.object(host, "_query_process_cmdline_checked", return_value=("", "fixture", True)):
            host._change_saved_mute(pid, True)
            state = dict(ok=True, pid=pid, state="idle")
            def rpc(_, req, **kwargs):
                if req["op"] == "start":
                    self.assertFalse(backend.sessions[0]["muted"])
                    # A real second CLI must see the lease while start has yet to ACK.
                    poll = subprocess.run([sys.executable, "-B", "host/uecap_agent.py", "--pid", str(pid),
                                           "mute-process", "--mode", "mute"], cwd=REPO_ROOT, timeout=8,
                                          creationflags=subprocess.CREATE_NO_WINDOW, text=True, capture_output=True)
                    self.assertEqual(poll.returncode, 0, poll.stderr)
                    self.assertTrue(json.loads(poll.stdout)["skipped_audio_capture_active"])
                    state.update(state="recording", session_id=7, request_id=req["request_id"], recording=True)
                return dict(state)
            with mock.patch.object(host, "pipe_rpc", side_effect=rpc):
                rc, _, err = self._run_cli(["--pid", str(pid), "--mute-until-record", "start", "-o",
                                           str(Path(td) / "a.mp4"), "--capture-audio", "--audio-mode", "realtime"])
                self.assertEqual(rc, 0, err)
                self.assertFalse(host._mute_state_file(pid).exists())
                self.assertIsNone(host._change_saved_mute(pid, True))
                self.assertFalse(backend.sessions[0]["muted"])
                state.update(state="completed", recording=False)
                self.assertTrue(host._change_saved_mute(pid, True))
                self.assertFalse(host._pause_file(pid).exists())
                self.assertTrue(backend.sessions[0]["muted"])
                host._restore_saved_mute(pid)
                self.assertFalse(backend.sessions[0]["muted"])
                with host._mute_state_lock(pid):
                    host._set_pause_locked(pid, "dead", {"owner": pid, "created": -1})
                self.assertTrue(host._change_saved_mute(pid, True))
                self.assertFalse(host._pause_file(pid).exists())

    def test_wait_retires_only_its_own_pause(self):
        pid = os.getpid()
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            with host._mute_state_lock(pid):
                for sid in (7, 8):
                    host._set_pause_locked(pid, str(sid), dict(owner=pid, session_id=sid, request_id=str(sid)))
            terminal = dict(ok=True, session_id=7, request_id="7", state="completed", recording=False, encoded_frames=1)
            with mock.patch.object(host, "pipe_rpc", return_value=terminal):
                rc, _, err = self._run_cli(["--pid", str(pid), "wait"])
                self.assertEqual(rc, 0, err)
            with host._mute_state_lock(pid):
                self.assertEqual(set(host._pauses_locked(pid)), {"8"})
            host._retire_audio_pause(pid, dict(terminal, session_id=8, request_id="8"))
            self.assertFalse(host._pause_file(pid).exists())

    def test_explicit_mix_verifies_master_and_tracks(self):
        with tempfile.TemporaryDirectory() as td:
            master = Path(td) / "master.wav"
            paths = [Path(td) / f"part{i}.wav" for i in range(2)]
            for part in paths:
                part.write_bytes(bytes(128))
            audio = dict(ok=True, explicit_mix_generated=True, output_path=str(master),
                         tracks=[dict(wav_path=str(path)) for path in paths + paths])
            for mode in ("wav", "both"):
                st = dict(session_audio=True, audio_delivery=mode, audio=audio)
                with mock.patch.object(host, "_file_has_audio_stream", return_value=True) as probe:
                    self.assertFalse(host._verify_session_audio_deliverables(st, "clip.mp4")[0])
                    master.write_bytes(bytes(128))
                    probe.reset_mock()
                    self.assertTrue(host._verify_session_audio_deliverables(st, "clip.mp4")[0])
                    self.assertEqual(probe.call_count, 4)
                    master.unlink()

    @unittest.skipUnless(os.name == "nt", "Windows CoreAudio test")
    def test_wasapi_mute_watcher_launch_wiring_and_com_lifecycle(self):
        """Verify launch_ue_game arms mute_watcher before spawn, rebinds child PID, and restores on failed/exited boot."""
        events: list[str] = []

        class _FakeWatcher:
            def __init__(self) -> None:
                self.is_running = False
                self.last_error = ""
                self.snap: dict = {}
                self.versions: dict = {}

            def bind_external_snapshot(self, snap, versions=None) -> None:
                self.snap = snap
                if versions is not None:
                    self.versions = versions
                events.append("bind")

            def start(self) -> None:
                self.is_running = True
                events.append("start")

            def set_target_pids(self, pids, *, root_pid=None, snapshot_pid=None, sweep=False) -> None:
                events.append(f"set_pids:{sorted(pids)}:{root_pid}:{snapshot_pid}:{sweep}")

            def sync_sweep(self) -> dict:
                events.append("sync_sweep")
                return {"ok": True}

            def rebind_snapshot_pid(self, new_pid, *, root_pid=None, target_pids=None) -> None:
                events.append(f"rebind:{new_pid}:{root_pid}")

            def stop(self) -> None:
                self.is_running = False
                events.append("stop")

            def restore_and_stop(self, *, owned_only=False, clear_snapshot_file=True) -> dict:
                self.is_running = False
                events.append(f"restore_and_stop:owned={owned_only}")
                return {"ok": True}

        # Case 1: Caller-owned watcher stays running on success and rebinds launcher PID -> child pipe PID.
        w1 = _FakeWatcher()
        fake_tree = mock.Mock(spec=host._LaunchTree)
        fake_tree.pid = 8100
        fake_tree.caller_pids = set()
        fake_tree.all_exited = False
        fake_tree.poll.return_value = None
        fake_tree.refresh.return_value = [8100, 8101]
        with mock.patch.object(host, "_spawn_launch_process", side_effect=lambda *a, **k: (events.append("spawn") or fake_tree)), \
             mock.patch.object(host, "_pipe_availability", side_effect=lambda p: "ready" if p.endswith("_8101") else "missing"), \
             mock.patch.object(host, "pipe_rpc", return_value={"pid": 8101, "hooks_installed": True, "swapchain_width": 1280, "swapchain_height": 720}):
            pipe, cpid = host.launch_ue_game(
                sys.executable, "", "foreground", wait_pipe_s=2.0,
                mute_boot=True, mute_snapshot={}, mute_watcher=w1,
            )
        self.assertEqual(cpid, 8101)
        self.assertTrue(w1.is_running, "caller-owned watcher must remain armed after launch succeeds")
        self.assertLess(events.index("start"), events.index("spawn"))
        self.assertIn("rebind:8101:8101", events)
        self.assertNotIn("stop", events)

        # Case 2: Failed boot where root exited early STILL invokes restore_and_stop(owned_only=True) on watcher!
        events.clear()
        w2 = _FakeWatcher()
        exited_tree = mock.Mock(spec=host._LaunchTree)
        exited_tree.pid = 8200
        exited_tree.caller_pids = set()
        exited_tree.all_exited = True
        exited_tree.poll.return_value = 7
        exited_tree.refresh.return_value = []
        with mock.patch.object(host, "_LAUNCH_EXIT_GRACE_S", 0.0), \
             mock.patch.object(host, "_spawn_launch_process", side_effect=lambda *a, **k: (events.append("spawn") or exited_tree)):
            with self.assertRaisesRegex(host.CaptureError, "exited with code 7"):
                host.launch_ue_game(
                    sys.executable, "", "foreground", wait_pipe_s=2.0,
                    mute_boot=True, mute_snapshot={}, mute_watcher=w2,
                )
        self.assertFalse(w2.is_running)
        self.assertIn("restore_and_stop:owned=True", events)

        # Case 3: Real COM WasapiMuteWatcher start/prepare_for_close/restore_and_stop on non-existent PID (zero audio side effects).
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            real_w = host.WasapiMuteWatcher(root_pid=999999, snapshot_pid=999999, persist_snapshot_file=True, sweep_interval_s=0.1)
            real_w.start(timeout_s=5.0)
            try:
                self.assertTrue(real_w.is_running)
                prep = real_w.prepare_for_close(timeout_s=5.0)
                self.assertTrue(prep["ok"])
                self.assertEqual(prep["held_sessions"], 0)
            finally:
                res = real_w.restore_and_stop(timeout_s=5.0)
            self.assertTrue(res["ok"])
            self.assertFalse(real_w.is_running)
            # Idempotent second call.
            res2 = real_w.restore_and_stop(timeout_s=5.0)
            self.assertTrue(res2["ok"])

    @unittest.skipUnless(os.name == "nt", "Windows CoreAudio test")
    def test_wasapi_watcher_atomicity_reconcile_pid_reuse_and_cli_record(self):
        """Regression tests for WASAPI mute watcher atomicity, reconciliation, PID identity, and CLI lifecycle."""
        # Snapshot write failure BEFORE SetMute(True) leaves OS mute untouched,
        # and subsequent retry after write recovers saves true orig_muted=False!
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            mute_state = {"muted": False}
            w = host.WasapiMuteWatcher(root_pid=5501, snapshot_pid=5501, persist_snapshot_file=True)
            with mock.patch.object(host.WasapiMuteWatcher, "_com_get_mute", side_effect=lambda _pv: mute_state["muted"]), \
                 mock.patch.object(host.WasapiMuteWatcher, "_com_set_mute", side_effect=lambda _pv, m: mute_state.__setitem__("muted", bool(m))), \
                 mock.patch.object(host._ComWasapiBackend, "_addref", return_value=2), \
                 mock.patch.object(host._ComWasapiBackend, "_release", return_value=None):
                with mock.patch.object(host, "_replace_mute_snapshot_locked", side_effect=host.CaptureError("disk_full")):
                    with self.assertRaisesRegex(host.CaptureError, "disk_full"):
                        w._mute_and_hold_session("dev0", "inst0", 5501, 1001, 1002, from_callback=False)
                # Critical atomicity invariant: OS mute was NEVER flipped to True on snapshot write failure!
                self.assertFalse(mute_state["muted"])
                self.assertEqual(w.held_session_count, 0)
                self.assertEqual(w._in_memory_snapshot, {})

                # Next sweep after I/O recovers persists true orig_muted=False and mutes!
                ok_m = w._mute_and_hold_session("dev0", "inst0", 5501, 1001, 1002, from_callback=False)
                self.assertTrue(ok_m)
                self.assertTrue(mute_state["muted"])
                self.assertEqual(w._in_memory_snapshot[("dev0", "inst0", 5501)], False)
                saved = host._load_mute_snapshot_file(5501)
                self.assertEqual(saved[("dev0", "inst0", 5501)], False)

        # Cross-process handoff where unheld originally-unmuted session expired before restore
        # MUST fail restore_and_stop (ok=False), raise CaptureError, and PRESERVE the snapshot file!
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            dead_pid = 999998
            key = ("dev0", "inst_expired", dead_pid)
            host._save_mute_snapshot_file(dead_pid, {key: False})
            self.assertTrue(host._mute_state_file(dead_pid).exists())
            w_rec = host.WasapiMuteWatcher(root_pid=dead_pid, snapshot_pid=dead_pid, persist_snapshot_file=True, sweep_interval_s=0.1)
            w_rec.start(timeout_s=5.0)
            with self.assertRaisesRegex(host.CaptureError, "Failed to restore 1 WASAPI mute session"):
                w_rec.restore_and_stop(timeout_s=5.0)
            self.assertIsNotNone(w_rec._restore_result)
            self.assertFalse(w_rec._restore_result["ok"])
            self.assertEqual(len(w_rec._restore_result["unrestored_sessions"]), 1)
            # Snapshot entry MUST still exist on disk for recovery!
            preserved = host._load_mute_snapshot_file(dead_pid)
            self.assertEqual(preserved.get(key), False)

        # Exited child PID pruned on refresh, and reused PID with different creation time rejected!
        alive_map = {101: True, 102: True}
        created_map = {101: 1000, 102: 2000}
        tree_map = {101: [101, 102]}
        with mock.patch.object(host, "_is_pid_alive", side_effect=lambda p: alive_map.get(p, False)), \
             mock.patch.object(host, "_process_created", side_effect=lambda p: created_map.get(p)), \
             mock.patch.object(host, "_process_tree", side_effect=lambda p: tree_map.get(p, [p])):
            wp = host.WasapiMuteWatcher(root_pid=101, target_pids={101, 102}, persist_snapshot_file=False)
            self.assertTrue(wp._matches_pid(102))
            # Child 102 (e.g. ffmpeg.exe) exits, then unrelated app reuses PID 102 with new creation time 9999!
            tree_map[101] = [101]
            created_map[102] = 9999
            self.assertFalse(wp._matches_pid(102), "Reused PID with different creation time must be rejected")
            refreshed = wp._refresh_tree_pids()
            self.assertEqual(refreshed, {101})
            # Exited child PID completely disappears from active targets too.
            alive_map[102] = False
            self.assertFalse(wp._matches_pid(102))

        # Initial set_target_pids(sweep=True) exception in launch_ue_game still triggers rollback & tree.close()!
        rb_events: list[str] = []
        class _FailSweepWatcher:
            def __init__(self) -> None:
                self.is_running = False
                self.last_error = ""
            def bind_external_snapshot(self, s, v=None) -> None:
                pass
            def start(self) -> None:
                self.is_running = True
                rb_events.append("start")
            def set_target_pids(self, pids, *, root_pid=None, snapshot_pid=None, sweep=False) -> None:
                if sweep:
                    rb_events.append("sweep_raise")
                    raise host.CaptureError("injected_sweep_timeout")
            def restore_and_stop(self, *, owned_only=False) -> dict:
                self.is_running = False
                rb_events.append(f"restore_and_stop:{owned_only}")
                return {"ok": True}
            def stop(self) -> None:
                self.is_running = False
                rb_events.append("stop")

        ft_p2 = mock.Mock(spec=host._LaunchTree)
        ft_p2.pid = 8301
        ft_p2.caller_pids = set()
        ft_p2.all_exited = False
        ft_p2.poll.return_value = None
        ft_p2.refresh.return_value = [8301]
        ft_p2.close.side_effect = lambda: rb_events.append("tree.close")
        w_p2 = _FailSweepWatcher()
        with mock.patch.object(host, "_spawn_launch_process", return_value=ft_p2):
            with self.assertRaisesRegex(host.CaptureError, "injected_sweep_timeout"):
                host.launch_ue_game(
                    sys.executable, "", "foreground", wait_pipe_s=1.0,
                    mute_boot=True, mute_snapshot={}, mute_watcher=w_p2,
                )
        self.assertEqual(rb_events, ["start", "sweep_raise", "restore_and_stop:True", "tree.close"])

        # Direct CLI `--launch-mode foreground --exe ... --mute-boot record` passes continuous watcher
        # into launch_ue_game, keeps it running across record, and calls restore_and_stop(owned_only=True)!
        cli_ev: list[str] = []
        class _CliTrackWatcher:
            def __init__(self, *args, in_memory_snapshot=None, owned_versions=None, **kwargs) -> None:
                self.is_running = False
                self.last_error = ""
                self._snap = in_memory_snapshot if in_memory_snapshot is not None else {}
                self._vers = owned_versions if owned_versions is not None else {}
                cli_ev.append("watcher.init")
            def bind_external_snapshot(self, s, v=None) -> None:
                pass
            def start(self) -> None:
                self.is_running = True
                cli_ev.append("watcher.start")
            def set_target_pids(self, *a, **k) -> None:
                pass
            def sync_sweep(self) -> dict:
                return {"ok": True}
            def rebind_snapshot_pid(self, *a, **k) -> None:
                pass
            def stop(self) -> None:
                self.is_running = False
                cli_ev.append("watcher.stop")
            def restore_and_stop(self, *, owned_only=False) -> dict:
                self.is_running = False
                cli_ev.append(f"watcher.restore_and_stop:owned={owned_only}")
                return {"ok": True}

        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            out_mp4 = Path(td) / "cli_rec.mp4"
            out_mp4.write_bytes(b"0" * 64)
            ft_cli = mock.Mock(spec=host._LaunchTree)
            ft_cli.pid = 8401
            ft_cli.caller_pids = set()
            ft_cli.all_exited = False
            ft_cli.poll.return_value = None
            ft_cli.refresh.return_value = [8401]
            def _fake_rpc(_pipe, payload, **_k):
                op = payload.get("op")
                if op == "status":
                    return {"ok": True, "pid": 8401, "hooks_installed": True, "swapchain_width": 1280, "swapchain_height": 720, "state": "idle"}
                if op == "start":
                    # Watcher MUST still be running during record start!
                    cli_ev.append(f"record_start:watcher_running={active_w[0].is_running}")
                    active_w[0]._snap[("dev0", "inst_cli", 8401)] = False
                    return {"ok": True, "state": "completed", "session_id": 1, "request_id": payload["request_id"], "encoded_frames": 30, "output_path": str(out_mp4)}
                return {"ok": True}
            active_w: list[Any] = []
            def _make_cli_w(*a, **k):
                inst = _CliTrackWatcher(*a, **k)
                active_w.append(inst)
                return inst
            with mock.patch.object(host, "WasapiMuteWatcher", side_effect=_make_cli_w), \
                 mock.patch.object(host, "_spawn_launch_process", return_value=ft_cli), \
                 mock.patch.object(host, "_pipe_availability", return_value="ready"), \
                 mock.patch.object(host, "pipe_rpc", side_effect=_fake_rpc), \
                 mock.patch.object(host, "probe_video_file", return_value={"streams": [{"codec_type": "video", "width": 1280, "height": 720}]}), \
                 mock.patch.object(host, "_verify_completed_session", return_value=(True, "")):
                rc, out, err = self._run_cli([
                    "--launch-mode", "foreground", "--exe", sys.executable, "--mute-boot",
                    "record", "-o", str(out_mp4), "--duration", "1",
                ])
            self.assertEqual(rc, 0, err)
            self.assertIn("record_start:watcher_running=True", cli_ev)
            self.assertIn("watcher.restore_and_stop:owned=True", cli_ev)
            self.assertNotIn("watcher.stop", cli_ev)

    @unittest.skipUnless(os.name == "nt", "Windows CoreAudio test")
    def test_live_restore_reconciliation_mute_until_record_interrupt_and_sweep_errors(self):
        """Regression tests for live restore reconciliation, --mute-until-record watcher stop, Ctrl+C launch rollback, and sweep errors."""
        # 1. _restore_saved_mute() preserves unrestored originally-False entries and fails CLI mute-process --mode restore!
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            pid = 8501
            k_miss = ("dev0", "retired_A", pid)
            k_live = ("dev0", "active_B", pid)
            host._save_mute_snapshot_file(pid, {k_miss: False, k_live: False})
            be_partial = _FakeWasapiBackend([
                {"device_id": "dev0", "session_instance_id": "active_B", "pid": pid, "muted": True},
            ])
            with mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", be_partial), \
                 mock.patch.object(host, "_process_tree", return_value=[pid]):
                rc, out, err = self._run_cli(["--pid", str(pid), "mute-process", "--mode", "restore"])
            self.assertEqual(rc, 1, (out, err))
            self.assertIn("retired_A", err)
            # active_B WAS restored and removed from disk; retired_A MUST remain preserved on disk!
            self.assertFalse(be_partial.sessions[0]["muted"])
            rem = host._load_mute_snapshot_file(pid)
            self.assertEqual(rem, {k_miss: False})

            # Attach --mute-until-record --capture-audio without watcher also refuses to silently delete retired_A.
            be_partial.sessions[0]["muted"] = True
            host._save_mute_snapshot_file(pid, {k_miss: False, k_live: False})
            with mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", be_partial), \
                 mock.patch.object(host, "_process_tree", return_value=[pid]), \
                 mock.patch.object(host, "_query_process_cmdline_checked", return_value=("", "game.exe", True)), \
                 mock.patch.object(host, "pipe_rpc", return_value={"ok": True, "pid": pid, "state": "idle"}):
                rc_aud, _, err_aud = self._run_cli([
                    "--pid", str(pid), "--mute-until-record", "record",
                    "-o", str(Path(td) / "aud.mp4"), "--capture-audio", "--audio-mode", "realtime",
                ])
            self.assertEqual(rc_aud, 1, err_aud)
            self.assertEqual(host._load_mute_snapshot_file(pid), {k_miss: False})

        # 2. Direct CLI `--mute-until-record record` (video-only, NO --capture-audio) stops watcher BEFORE wait loop
        # so it NEVER re-mutes during recording and leaves NO snapshot on exit; also verify _owned_versions updates on re-publish.
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}):
            # 2a. Verify _owned_versions updates when a retired key is re-published.
            ms = {"muted": False}
            w_ver = host.WasapiMuteWatcher(root_pid=8502, snapshot_pid=8502, persist_snapshot_file=True)
            key_v = ("dev0", "inst_v", 8502)
            with mock.patch.object(host.WasapiMuteWatcher, "_com_get_mute", side_effect=lambda _pv: ms["muted"]), \
                 mock.patch.object(host.WasapiMuteWatcher, "_com_set_mute", side_effect=lambda _pv, m: ms.__setitem__("muted", bool(m))), \
                 mock.patch.object(host._ComWasapiBackend, "_addref", return_value=2), \
                 mock.patch.object(host._ComWasapiBackend, "_release", return_value=None):
                w_ver._mute_and_hold_session("dev0", "inst_v", 8502, 1001, 1002, from_callback=False)
                v1 = w_ver._owned_versions[key_v]
                # Retire disk snapshot externally, then re-mute -> must publish and own new version v2 != v1!
                host._mute_state_file(8502).unlink(missing_ok=True)
                ms["muted"] = False
                w_ver._mute_and_hold_session("dev0", "inst_v", 8502, 1001, 1002, from_callback=False)
                v2 = w_ver._owned_versions[key_v]
                self.assertNotEqual(v1, v2)
                disk_vers: dict[Any, str] = {}
                with host._mute_state_lock(8502):
                    host._read_mute_snapshot_locked(8502, disk_vers)
                self.assertEqual(disk_vers.get(key_v), v2)

            # 2b. Video-only `--mute-until-record record` stops watcher before entering wait loop!
            ev_ur: list[str] = []
            out_ur = Path(td) / "ur_rec.mp4"
            out_ur.write_bytes(b"0" * 64)
            active_ur: list[Any] = []
            class _UrWatcher:
                def __init__(self, *a, in_memory_snapshot=None, owned_versions=None, **k) -> None:
                    self.is_running = False
                    self.last_error = ""
                    self._snap = in_memory_snapshot if in_memory_snapshot is not None else {}
                    self._vers = owned_versions if owned_versions is not None else {}
                    active_ur.append(self)
                def bind_external_snapshot(self, s, v=None) -> None:
                    pass
                def start(self) -> None:
                    self.is_running = True
                    self._snap[("dev0", "inst_ur", 8503)] = False
                    ev_ur.append("watcher.start")
                def set_target_pids(self, *a, **k) -> None:
                    pass
                def sync_sweep(self) -> dict:
                    return {"ok": True}
                def rebind_snapshot_pid(self, *a, **k) -> None:
                    pass
                def stop(self) -> None:
                    self.is_running = False
                    ev_ur.append("watcher.stop")
                def restore_and_stop(self, *, owned_only=False) -> dict:
                    self.is_running = False
                    self._snap.clear()
                    ev_ur.append(f"watcher.restore_and_stop:owned={owned_only}")
                    return {"ok": True, "restored": 1}

            ft_ur = mock.Mock(spec=host._LaunchTree)
            ft_ur.pid = 8503
            ft_ur.caller_pids = set()
            ft_ur.all_exited = False
            ft_ur.poll.return_value = None
            ft_ur.refresh.return_value = [8503]
            def _ur_rpc(_pipe, payload, **_k):
                op = payload.get("op")
                if op == "status":
                    return {"ok": True, "pid": 8503, "hooks_installed": True, "swapchain_width": 1280, "swapchain_height": 720, "state": "idle"}
                if op == "start":
                    ev_ur.append(f"start:watcher_running={active_ur[0].is_running}")
                    return {"ok": True, "state": "recording", "recording": True, "session_id": 1, "request_id": payload["request_id"], "output_path": str(out_ur)}
                if op == "wait":
                    ev_ur.append(f"wait:watcher_running={active_ur[0].is_running}")
                    return {"ok": True, "state": "completed", "recording": False, "session_id": 1, "request_id": "r1", "encoded_frames": 30, "output_path": str(out_ur)}
                return {"ok": True}
            with mock.patch.object(host, "WasapiMuteWatcher", side_effect=_UrWatcher), \
                 mock.patch.object(host, "_spawn_launch_process", return_value=ft_ur), \
                 mock.patch.object(host, "_pipe_availability", return_value="ready"), \
                 mock.patch.object(host, "pipe_rpc", side_effect=_ur_rpc), \
                 mock.patch.object(host, "probe_video_file", return_value={"streams": [{"codec_type": "video", "width": 1280, "height": 720}]}), \
                 mock.patch.object(host, "_verify_completed_session", return_value=(True, "")):
                rc_ur, _, err_ur = self._run_cli([
                    "--launch-mode", "foreground", "--exe", sys.executable, "--mute-until-record",
                    "record", "-o", str(out_ur), "--duration", "1",
                ])
            self.assertEqual(rc_ur, 0, err_ur)
            self.assertEqual(ev_ur, [
                "watcher.start",
                "start:watcher_running=True",
                "watcher.restore_and_stop:owned=True",
                "wait:watcher_running=False",
            ])

        # 3. Background launch_ue_game receiving KeyboardInterrupt after native pipe appeared
        # MUST invoke window_ctl(restore), restore mute, populate launch_info, print recovery hint, and re-raise KeyboardInterrupt!
        intr_events: list[str] = []
        class _IntrWatcher:
            def __init__(self) -> None:
                self.is_running = False
                self.last_error = ""
            def bind_external_snapshot(self, s, v=None) -> None:
                pass
            def start(self) -> None:
                self.is_running = True
                intr_events.append("w.start")
            def set_target_pids(self, *a, **k) -> None:
                pass
            def restore_and_stop(self, *, owned_only=False) -> dict:
                self.is_running = False
                intr_events.append(f"w.restore_and_stop:{owned_only}")
                return {"ok": True}
            def stop(self) -> None:
                self.is_running = False
                intr_events.append("w.stop")

        ft_intr = mock.Mock(spec=host._LaunchTree)
        ft_intr.pid = 8504
        ft_intr.caller_pids = set()
        ft_intr.all_exited = False
        ft_intr.poll.return_value = None
        ft_intr.refresh.return_value = [8504]
        ft_intr.close.side_effect = lambda: intr_events.append("tree.close")
        def _intr_rpc(pipe, payload, **_k):
            if payload.get("op") == "status":
                intr_events.append("rpc.status_raise_kbint")
                raise KeyboardInterrupt()
            if payload.get("op") == "window_ctl" and payload.get("mode") == "restore":
                intr_events.append(f"rpc.window_restore:{pipe}")
                return {"ok": True, "found": True, "sticky_bottom": False}
            return {"ok": True}
        linfo: dict[str, Any] = {}
        err_capture = io.StringIO()
        with mock.patch.object(host, "_spawn_launch_process", return_value=ft_intr), \
             mock.patch.object(host, "_pipe_availability", return_value="ready"), \
             mock.patch.object(host, "_push_pid_windows_to_bottom", return_value=0), \
             mock.patch.object(host, "pipe_rpc", side_effect=_intr_rpc), \
             mock.patch("sys.stderr", err_capture):
            with self.assertRaises(KeyboardInterrupt):
                host.launch_ue_game(
                    sys.executable, "", "background", wait_pipe_s=5.0,
                    mute_boot=True, mute_snapshot={}, mute_watcher=_IntrWatcher(),
                    launch_info=linfo,
                )
        self.assertIn(r"rpc.window_restore:\\.\pipe\ue4ss_capture_8504", intr_events)
        self.assertIn("w.restore_and_stop:True", intr_events)
        self.assertIn("tree.close", intr_events)
        self.assertTrue(linfo.get("native_window_restored"))
        self.assertEqual(linfo.get("restore_pid"), 8504)
        self.assertIn("--pid 8504 window-ctl --mode restore", err_capture.getvalue())

        # 3b. With defer_rollback_on_failure=True (used by --close-on-exit), watcher stays running and hands off cleanly!
        w_def = _IntrWatcher()
        linfo_def: dict[str, Any] = {}
        intr_events.clear()
        with mock.patch.object(host, "_spawn_launch_process", return_value=ft_intr), \
             mock.patch.object(host, "_pipe_availability", return_value="ready"), \
             mock.patch.object(host, "_push_pid_windows_to_bottom", return_value=0), \
             mock.patch.object(host, "pipe_rpc", side_effect=_intr_rpc):
            with self.assertRaises(KeyboardInterrupt):
                host.launch_ue_game(
                    sys.executable, "", "background", wait_pipe_s=5.0,
                    mute_boot=True, mute_snapshot={}, mute_watcher=w_def,
                    launch_info=linfo_def, defer_rollback_on_failure=True,
                )
        self.assertTrue(w_def.is_running)
        self.assertTrue(linfo_def.get("deferred_to_caller_close"))
        self.assertEqual(linfo_def.get("root_pid"), 8504)
        self.assertNotIn("w.restore_and_stop:True", intr_events)

        # 4. _sweep_all() and prepare_for_close() deterministically handle GetProcessId() 0x88890004
        #    for both retry-recovers (ok=True) and persistent-failure (ok=False, unattributed_sessions=1).
        w_sw = host.WasapiMuteWatcher(root_pid=os.getpid(), snapshot_pid=os.getpid(), persist_snapshot_file=False, sweep_interval_s=60.0)
        w_sw.start(timeout_s=5.0)
        orig_vtbl = host._ComWasapiBackend._vtbl_fn
        orig_release = host._ComWasapiBackend._release
        fake_ptrs = {0x50001, 0x50002, 0x50003, 0x50004, 0x50005, 0x50006}

        def _make_sweep_vtbl(pid_results: list[tuple[int, int]]):
            calls = {"pid": 0}
            def _vtbl(ptr, index, restype, *argtypes):
                if ptr not in fake_ptrs and index == 3 and len(argtypes) == 3:
                    # IMMDeviceEnumerator::EnumAudioEndpoints(eRender, ACTIVE, &p_coll)
                    def _enum_ep(_self, _flow, _mask, out_coll):
                        ctypes.cast(out_coll, ctypes.POINTER(ctypes.c_void_p))[0] = 0x50001
                        return 0
                    return _enum_ep
                if ptr == 0x50001 and index == 3:  # IMMDeviceCollection::GetCount
                    def _dev_cnt(_self, out_cnt):
                        ctypes.cast(out_cnt, ctypes.POINTER(ctypes.c_uint))[0] = 1
                        return 0
                    return _dev_cnt
                if ptr == 0x50001 and index == 4:  # IMMDeviceCollection::Item
                    def _dev_item(_self, _idx, out_dev):
                        ctypes.cast(out_dev, ctypes.POINTER(ctypes.c_void_p))[0] = 0x50002
                        return 0
                    return _dev_item
                if ptr == 0x50002 and index == 5:  # IMMDevice::GetId
                    def _dev_id(_self, out_wstr):
                        ctypes.cast(out_wstr, ctypes.POINTER(ctypes.c_void_p))[0] = 0
                        return 0
                    return _dev_id
                if ptr == 0x50002 and index == 3:  # IMMDevice::Activate -> IAudioSessionManager2
                    def _dev_act(_self, _iid, _clsctx, _params, out_mgr):
                        ctypes.cast(out_mgr, ctypes.POINTER(ctypes.c_void_p))[0] = 0x50003
                        return 0
                    return _dev_act
                if ptr == 0x50003 and index == 5:  # IAudioSessionManager2::GetSessionEnumerator
                    def _mgr_se(_self, out_se):
                        ctypes.cast(out_se, ctypes.POINTER(ctypes.c_void_p))[0] = 0x50004
                        return 0
                    return _mgr_se
                if ptr == 0x50004 and index == 3:  # IAudioSessionEnumerator::GetCount
                    def _se_cnt(_self, out_cnt):
                        ctypes.cast(out_cnt, ctypes.POINTER(ctypes.c_int))[0] = 1
                        return 0
                    return _se_cnt
                if ptr == 0x50004 and index == 4:  # IAudioSessionEnumerator::GetSession
                    def _se_get(_self, _idx, out_ctl):
                        ctypes.cast(out_ctl, ctypes.POINTER(ctypes.c_void_p))[0] = 0x50005
                        return 0
                    return _se_get
                if ptr == 0x50005 and index == 0:  # QueryInterface -> IAudioSessionControl2
                    def _ctl_qi(_self, _iid, out_ctl2):
                        ctypes.cast(out_ctl2, ctypes.POINTER(ctypes.c_void_p))[0] = 0x50006
                        return 0
                    return _ctl_qi
                if ptr == 0x50006 and index == 14:  # IAudioSessionControl2::GetProcessId
                    def _get_pid(_self, out_pid):
                        idx = min(calls["pid"], len(pid_results) - 1)
                        calls["pid"] += 1
                        hr_val, pid_val = pid_results[idx]
                        if hr_val == 0:
                            ctypes.cast(out_pid, ctypes.POINTER(ctypes.c_uint32))[0] = pid_val
                        return hr_val
                    return _get_pid
                if ptr == 0x50003 and index in (6, 7):  # Register/UnregisterSessionNotification on fake mgr
                    return lambda _self, _sink: 0
                if ptr in fake_ptrs:
                    return lambda *_a: 0
                return orig_vtbl(ptr, index, restype, *argtypes)
            return _vtbl, calls

        def _safe_release(ptr):
            if ptr in fake_ptrs:
                return
            orig_release(ptr)

        try:
            # 4a. First sweep returns 0x88890004, 50ms retry succeeds -> prepare_for_close ok=True.
            vtbl_a, calls_a = _make_sweep_vtbl([(-2004287484, 0), (0, 999999)])
            with mock.patch.object(host._ComWasapiBackend, "_vtbl_fn", side_effect=vtbl_a), \
                 mock.patch.object(host._ComWasapiBackend, "_release", side_effect=_safe_release):
                prep_a = w_sw.prepare_for_close(timeout_s=5.0)
                self.assertEqual(calls_a["pid"], 2, prep_a)
                self.assertTrue(prep_a["ok"], prep_a)
                self.assertEqual(prep_a.get("unattributed_sessions", 0), 0, prep_a)

                # 4b. Both initial sweep and retry return 0x88890004 -> prepare_for_close ok=False.
                vtbl_b, calls_b = _make_sweep_vtbl([(-2004287484, 0), (-2004287484, 0)])
                with mock.patch.object(host._ComWasapiBackend, "_vtbl_fn", side_effect=vtbl_b):
                    prep_b = w_sw.prepare_for_close(timeout_s=5.0)
                self.assertGreaterEqual(calls_b["pid"], 2, prep_b)
                self.assertFalse(prep_b["ok"], prep_b)
                self.assertEqual(prep_b["unattributed_sessions"], 1, prep_b)
                self.assertTrue(any("0x88890004" in e for e in prep_b.get("errors", [])), prep_b)
                w_sw.stop(timeout_s=5.0)
        finally:
            if w_sw.is_running:
                with mock.patch.object(host._ComWasapiBackend, "_vtbl_fn", side_effect=vtbl_a), \
                     mock.patch.object(host._ComWasapiBackend, "_release", side_effect=_safe_release):
                    w_sw.stop(timeout_s=5.0)

    def test_verify_completed_session_auto_derives_source_size_and_output_dims(self):
        """Verify stop/wait auto-derivation of expected_source_size, output dimensions, downscale, and drift checks."""
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = Path(td) / "source_4k.mp4"
            out_mp4.write_bytes(b"\x00\x00\x00\x18ftypmp42")

            base_4k = {
                "ok": True,
                "recording": False,
                "state": "completed",
                "session_id": 101,
                "stop_reason": "max_frames_reached",
                "encoded_frames": 30,
                "expected_frames": 30,
                "output_path": str(out_mp4),
                "output_width": 3840,
                "output_height": 2160,
                "source": {
                    "requested": [3840, 2160],
                    "actual": [3840, 2160],
                    "route": "oversized_windowed",
                    "source_size_verified": True,
                    "source_size_mismatch_count": 0,
                    "first_source_width": 3840,
                    "first_source_height": 2160,
                    "last_source_width": 3840,
                    "last_source_height": 2160,
                    "restore_pending": False,
                },
                "ffprobe": {"streams": [{"width": 3840, "height": 2160, "nb_read_frames": "30"}]},
            }
            ok, err = host._verify_completed_session(base_4k, None, str(out_mp4))
            self.assertTrue(ok, err)

            # Auto-derived source_size rejects unverified, mismatch_count > 0, first/last drift, restore_pending, and ffprobe drift.
            bad_cases = []
            for label, mut in (
                ("unverified", lambda d: d["source"].__setitem__("source_size_verified", False)),
                ("mismatch_count", lambda d: d["source"].__setitem__("source_size_mismatch_count", 2)),
                ("first_mismatch", lambda d: d["source"].__setitem__("first_source_width", 2560)),
                ("last_mismatch", lambda d: d["source"].__setitem__("last_source_height", 1600)),
                ("restore_pending", lambda d: d["source"].__setitem__("restore_pending", True)),
                ("ffprobe_clamped_2k", lambda d: d["ffprobe"]["streams"][0].update(width=2560, height=1600)),
                ("ffprobe_missing_dims", lambda d: (d["ffprobe"]["streams"][0].pop("width"), d["ffprobe"]["streams"][0].pop("height"))),
            ):
                cand = json.loads(json.dumps(base_4k))
                mut(cand)
                bad_cases.append((label, cand))
            for label, cand in bad_cases:
                with self.subTest(case=label):
                    ok_b, _ = host._verify_completed_session(cand, None, str(out_mp4))
                    self.assertFalse(ok_b, f"Expected failure for {label}")

            # Missing output_width/output_height without downscale falls back to derived expected_source_size.
            no_out_dims = json.loads(json.dumps(base_4k))
            no_out_dims.pop("output_width")
            no_out_dims.pop("output_height")
            self.assertTrue(host._verify_completed_session(no_out_dims, None, str(out_mp4))[0])
            no_out_dims["ffprobe"]["streams"][0].update(width=2560, height=1600)
            self.assertFalse(host._verify_completed_session(no_out_dims, None, str(out_mp4))[0])

            # Downscale=2 with source.requested=[3840, 2160] and output_width=1920, output_height=1080.
            ds_ok = json.loads(json.dumps(base_4k))
            ds_ok.update(output_width=1920, output_height=1080, downscale_factor=2)
            ds_ok["ffprobe"]["streams"][0].update(width=1920, height=1080)
            self.assertTrue(host._verify_completed_session(ds_ok, None, str(out_mp4))[0])
            ds_bad = json.loads(json.dumps(ds_ok))
            ds_bad["ffprobe"]["streams"][0].update(width=1280, height=720)
            self.assertFalse(host._verify_completed_session(ds_bad, None, str(out_mp4))[0])

            # Normal session without source.requested still catches output_width/height vs ffprobe stream drift,
            # while allowing minimal stubs without stream width/height.
            plain = {
                "ok": True,
                "recording": False,
                "state": "completed",
                "session_id": 102,
                "stop_reason": "manual_stop",
                "encoded_frames": 20,
                "expected_frames": 20,
                "output_path": str(out_mp4),
                "output_width": 3840,
                "output_height": 2160,
                "ffprobe": {"streams": [{"width": 3840, "height": 2160, "nb_read_frames": "20"}]},
            }
            self.assertTrue(host._verify_completed_session(plain, 102, str(out_mp4))[0])
            plain_drift = json.loads(json.dumps(plain))
            plain_drift["ffprobe"]["streams"][0].update(width=2560, height=1600)
            ok_pd, err_pd = host._verify_completed_session(plain_drift, 102, str(out_mp4))
            self.assertFalse(ok_pd)
            self.assertIn("2560x1600", err_pd)
            plain_stub = json.loads(json.dumps(plain))
            plain_stub["ffprobe"] = {"streams": [{"nb_read_frames": "20"}]}
            self.assertTrue(host._verify_completed_session(plain_stub, 102, str(out_mp4))[0])

    def test_stop_wait_start_record_source_size_and_downscale_cli_parity(self):
        """Verify stop/wait auto-gate source.requested and start/record parity for source-size, monitor, timeout, and downscale."""
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = Path(td) / "parity_4k.mp4"
            out_mp4.write_bytes(b"\x00\x00\x00\x18ftypmp42")

            def _make_done(out_w: int, out_h: int, verified: bool = True, mm: int = 0) -> dict:
                return {
                    "ok": True,
                    "pid": 5120,
                    "recording": False,
                    "state": "completed",
                    "session_id": 33,
                    "request_id": "req-parity",
                    "stop_reason": "max_frames_reached",
                    "encoded_frames": 15,
                    "expected_frames": 15,
                    "output_path": str(out_mp4),
                    "output_width": out_w,
                    "output_height": out_h,
                    "source": {
                        "requested": [3840, 2160],
                        "actual": [3840, 2160],
                        "route": "oversized_windowed",
                        "source_size_verified": verified,
                        "source_size_mismatch_count": mm,
                        "first_source_width": 3840,
                        "first_source_height": 2160,
                        "last_source_width": 3840,
                        "last_source_height": 2160,
                        "restore_pending": False,
                    },
                }

            # 1. `stop` and `wait` both enforce source.requested verification and ffprobe parity (including downscale).
            for subcmd in ("stop", "wait"):
                with mock.patch.object(host, "pipe_rpc", return_value=_make_done(3840, 2160, verified=True)), \
                     mock.patch.object(host, "probe_video_file", return_value={"streams": [{"width": 3840, "height": 2160, "nb_read_frames": "15"}]}):
                    rc_ok, out_ok, err_ok = self._run_cli(["--pipe", r"\\.\pipe\ue4ss_capture_5120", subcmd])
                    self.assertEqual(rc_ok, 0, (subcmd, err_ok))
                    self.assertEqual(json.loads(out_ok)["state"], "completed")

                with mock.patch.object(host, "pipe_rpc", return_value=_make_done(1920, 1080, verified=True)), \
                     mock.patch.object(host, "probe_video_file", return_value={"streams": [{"width": 1920, "height": 1080, "nb_read_frames": "15"}]}):
                    rc_ds, _, err_ds = self._run_cli(["--pipe", r"\\.\pipe\ue4ss_capture_5120", subcmd])
                    self.assertEqual(rc_ds, 0, (subcmd, err_ds))

                with mock.patch.object(host, "pipe_rpc", return_value=_make_done(3840, 2160, verified=False)), \
                     mock.patch.object(host, "probe_video_file", return_value={"streams": [{"width": 3840, "height": 2160, "nb_read_frames": "15"}]}):
                    rc_bad_v, _, err_bad_v = self._run_cli(["--pipe", r"\\.\pipe\ue4ss_capture_5120", subcmd])
                    self.assertEqual(rc_bad_v, 2, (subcmd, err_bad_v))
                    self.assertIn("not verified", json.loads(err_bad_v)["verification_error"])

                with mock.patch.object(host, "pipe_rpc", return_value=_make_done(3840, 2160, verified=True)), \
                     mock.patch.object(host, "probe_video_file", return_value={"streams": [{"width": 2560, "height": 1600, "nb_read_frames": "15"}]}):
                    rc_bad_p, _, err_bad_p = self._run_cli(["--pipe", r"\\.\pipe\ue4ss_capture_5120", subcmd])
                    self.assertEqual(rc_bad_p, 2, (subcmd, err_bad_p))
                    self.assertIn("2560x1600", json.loads(err_bad_p)["verification_error"])

            # 2. `start` and `record` forward identical source_size / monitor / engine_ack_timeout_ms payloads,
            # and `record --source-size 3840x2160 --downscale 2` validates downscaled 1920x1080 output strictly.
            sent_by_cmd: dict[str, dict] = {}
            for subcmd in ("start", "record"):
                def _rpc(_pipe, payload, timeout_s=None, _sub=subcmd):
                    op = payload.get("op")
                    if op == "status":
                        return {
                            "ok": True, "pid": 5120, "state": "idle", "recording": False,
                            "capabilities": {"source_size": True, "monitor_routing": True},
                        }
                    if op == "start":
                        sent_by_cmd[_sub] = dict(payload)
                        return {
                            "ok": True, "pid": 5120, "state": "recording", "recording": True,
                            "session_id": 33, "request_id": payload["request_id"],
                        }
                    if op == "wait":
                        done = _make_done(1920, 1080, verified=True)
                        done["request_id"] = sent_by_cmd[_sub]["request_id"]
                        return done
                    return {"ok": True}

                with mock.patch.object(host, "pipe_rpc", side_effect=_rpc), \
                     mock.patch.object(host, "probe_video_file", return_value={"streams": [{"width": 1920, "height": 1080, "nb_read_frames": "15"}]}):
                    rc, _, err = self._run_cli([
                        "--pipe", r"\\.\pipe\ue4ss_capture_5120",
                        subcmd, "-o", str(out_mp4),
                        "--source-size", "3840x2160", "--downscale", "2",
                        "--monitor", "m2", "--engine-ack-timeout-ms", "20000",
                    ])
                self.assertEqual(rc, 0, (subcmd, err))

            for key in ("source_size", "monitor", "engine_ack_timeout_ms", "downscale_factor"):
                self.assertEqual(sent_by_cmd["start"][key], sent_by_cmd["record"][key], key)
            self.assertEqual(sent_by_cmd["start"]["source_size"], "3840x2160")
            self.assertEqual(sent_by_cmd["start"]["monitor"], "m2")
            self.assertEqual(sent_by_cmd["start"]["engine_ack_timeout_ms"], 20000)
            self.assertEqual(sent_by_cmd["start"]["downscale_factor"], 2)

            # `record --source-size 3840x2160 --downscale 2` rejects non-downscaled or wrong ffprobe dimensions.
            def _rpc_rec_bad(_pipe, payload, timeout_s=None):
                op = payload.get("op")
                if op == "status":
                    return {"ok": True, "pid": 5120, "state": "idle", "recording": False, "capabilities": {"source_size": True}}
                if op == "start":
                    return {"ok": True, "pid": 5120, "state": "recording", "recording": True, "session_id": 33, "request_id": payload["request_id"]}
                if op == "wait":
                    return _make_done(1920, 1080, verified=True)
                return {"ok": True}

            with mock.patch.object(host, "pipe_rpc", side_effect=_rpc_rec_bad), \
                 mock.patch.object(host, "probe_video_file", return_value={"streams": [{"width": 3840, "height": 2160, "nb_read_frames": "15"}]}):
                rc_bad_ds, _, err_bad_ds = self._run_cli([
                    "--pipe", r"\\.\pipe\ue4ss_capture_5120",
                    "record", "-o", str(out_mp4), "--source-size", "3840x2160", "--downscale", "2",
                ])
            self.assertEqual(rc_bad_ds, 2, err_bad_ds)
            self.assertIn("1920x1080", json.loads(err_bad_ds)["verification_error"])

    def test_unmute_vanished_session_snapshot_and_empty_source_size_monitor_rejected(self):
        """Verify vanished originally-muted session after unmute preserves snapshot, and empty --source-size=/--monitor= fail closed."""
        with tempfile.TemporaryDirectory() as td:
            # 1. Three-way vanished-session restore matrix:
            #    (a) orig=False + mute -> vanished -> Exit 1, snapshot preserved
            #    (b) orig=True  + mute -> vanished -> Exit 0, snapshot consumed
            #    (c) orig=True  + unmute -> vanished -> Exit 1, snapshot preserved; reappearing session restores True!
            def _run_matrix(pid: int, orig_muted: bool, mode: str) -> tuple[int, str, Path, dict[tuple[str, str, int], bool]]:
                state = {("dev0", "inst0", pid): orig_muted}
                visible = {"on": True}
                snap_path = Path(td) / f"uecap_mute_state_{pid}.json"

                def _set_mute(root_pid: int, mute: bool, snapshot=None):
                    changed = []
                    for k, cur in list(state.items()):
                        if snapshot is not None and k not in snapshot:
                            snapshot[k] = cur
                        state[k] = mute
                        changed.append({
                            "device_id": k[0], "session_instance_id": k[1], "pid": k[2],
                            "orig_muted": cur, "muted": mute,
                        })
                    return (snapshot if snapshot is not None else {}), changed

                def _restore_mute(snap, root_pid=None):
                    if not visible["on"]:
                        return {"restored": 0, "preserved_muted": 0, "skipped_untracked": 0, "sessions": []}
                    rows = []
                    restored_n = 0
                    preserved_n = 0
                    for k, want in snap.items():
                        if k in state:
                            state[k] = bool(want)
                            if want:
                                preserved_n += 1
                            else:
                                restored_n += 1
                            rows.append({
                                "device_id": k[0], "session_instance_id": k[1], "pid": k[2],
                                "restored_muted": bool(want),
                            })
                    return {"restored": restored_n, "preserved_muted": preserved_n, "skipped_untracked": 0, "sessions": rows}

                with mock.patch.object(host, "_mute_state_file", return_value=snap_path), \
                     mock.patch.object(host, "set_process_audio_mute", side_effect=_set_mute), \
                     mock.patch.object(host, "restore_process_audio_mute", side_effect=_restore_mute), \
                     mock.patch.object(host, "_live_pauses_locked", return_value={}):
                    rc1, _, err1 = self._run_cli(["--pid", str(pid), "mute-process", "--mode", mode])
                    self.assertEqual(rc1, 0, err1)
                    visible["on"] = False
                    rc2, out2, err2 = self._run_cli(["--pid", str(pid), "mute-process", "--mode", "restore"])
                    if mode == "unmute" and orig_muted:
                        self.assertEqual(rc2, 1, (out2, err2))
                        self.assertTrue(snap_path.exists(), "Snapshot must stay preserved when unmuted session vanishes")
                        # Once endpoint/session returns, retry restore recovers orig_muted=True and clears snapshot.
                        visible["on"] = True
                        rc3, out3, err3 = self._run_cli(["--pid", str(pid), "mute-process", "--mode", "restore"])
                        self.assertEqual(rc3, 0, (out3, err3))
                        self.assertTrue(state[("dev0", "inst0", pid)])
                        self.assertFalse(snap_path.exists())
                return rc2, (out2 or err2), snap_path, state

            rc_a, _, sp_a, _ = _run_matrix(6101, False, "mute")
            self.assertEqual(rc_a, 1)
            self.assertTrue(sp_a.exists())

            rc_b, _, sp_b, _ = _run_matrix(6102, True, "mute")
            self.assertEqual(rc_b, 0)
            self.assertFalse(sp_b.exists())

            rc_c, _, _, _ = _run_matrix(6103, True, "unmute")
            self.assertEqual(rc_c, 1)

            # 2. Legacy snapshot lacking applied_muted with orig_muted=True fails closed when vanished.
            leg_pid = 6104
            leg_snap = Path(td) / f"uecap_mute_state_{leg_pid}.json"
            leg_snap.write_text(json.dumps([
                {"device_id": "dev0", "session_instance_id": "legacy0", "pid": leg_pid, "orig_muted": True}
            ]), encoding="utf-8")
            with mock.patch.object(host, "_mute_state_file", return_value=leg_snap), \
                 mock.patch.object(host, "restore_process_audio_mute",
                                   return_value={"restored": 0, "preserved_muted": 0, "skipped_untracked": 0, "sessions": []}):
                rc_leg, _, err_leg = self._run_cli(["--pid", str(leg_pid), "mute-process", "--mode", "restore"])
            self.assertEqual(rc_leg, 1, err_leg)
            self.assertTrue(leg_snap.exists())

            # 3. WasapiMuteWatcher.restore_and_stop(owned_only=False) preserves vanished unmuted snapshot entry
            #    (applied_muted=False) and consumes vanished muted-only orig_muted=True entry (applied_muted=True).
            wpid = 6105
            wsnap = Path(td) / f"uecap_mute_state_{wpid}.json"
            wsnap.write_text(json.dumps([
                {"device_id": "__nonexistent_dev0__", "session_instance_id": "unmuted0", "pid": wpid, "orig_muted": True, "applied_muted": False}
            ]), encoding="utf-8")
            w = host.WasapiMuteWatcher(root_pid=wpid, snapshot_pid=wpid, persist_snapshot_file=True, sweep_interval_s=5.0)
            with mock.patch.object(host, "_mute_state_file", return_value=wsnap):
                w.start(timeout_s=5.0)
                with self.assertRaises(host.CaptureError) as cm_w:
                    w.restore_and_stop(owned_only=False, timeout_s=5.0)
            self.assertIn("session_unheld_or_expired_not_restored", str(cm_w.exception))
            self.assertTrue(wsnap.exists())
            saved_rows = json.loads(wsnap.read_text(encoding="utf-8"))
            self.assertEqual(len(saved_rows), 1)
            self.assertIs(saved_rows[0].get("applied_muted"), False)

            wsnap_ok = Path(td) / f"uecap_mute_state_{wpid}_ok.json"
            wsnap_ok.write_text(json.dumps([
                {"device_id": "__nonexistent_dev0__", "session_instance_id": "muted0", "pid": wpid, "orig_muted": True, "applied_muted": True}
            ]), encoding="utf-8")
            w2 = host.WasapiMuteWatcher(root_pid=wpid, snapshot_pid=wpid, persist_snapshot_file=True, sweep_interval_s=5.0)
            with mock.patch.object(host, "_mute_state_file", return_value=wsnap_ok):
                w2.start(timeout_s=5.0)
                w2_res = w2.restore_and_stop(owned_only=False, timeout_s=5.0)
            self.assertTrue(w2_res.get("ok"), w2_res)
            self.assertEqual(w2_res.get("unverified_orig_muted"), 1, w2_res)
            self.assertFalse(wsnap_ok.exists())

            # 4. Explicit empty --source-size= and --monitor= fail closed on both record and start.
            out_mp4 = Path(td) / "empty_opt.mp4"
            for subcmd in ("record", "start"):
                rc_ss, _, err_ss = self._run_cli([
                    "--pipe", r"\\.\pipe\ue4ss_capture_6106",
                    subcmd, "-o", str(out_mp4), "--source-size=",
                ])
                self.assertEqual(rc_ss, 1, (subcmd, err_ss))
                self.assertIn("invalid_source_size", err_ss)

                rc_mon, _, err_mon = self._run_cli([
                    "--pipe", r"\\.\pipe\ue4ss_capture_6106",
                    subcmd, "-o", str(out_mp4), "--monitor=",
                ])
                self.assertEqual(rc_mon, 1, (subcmd, err_mon))
                self.assertIn("invalid_monitor", err_mon)

            # 5. Legacy snapshot (no applied_muted, orig_muted=True) loaded into attach `--mute-boot record`
            #    must NOT be promoted to applied_muted=True when the session is vanished; restore fails closed
            #    and preserves the legacy entry until the session reappears.
            mig_pid = 6107
            mig_snap = Path(td) / f"uecap_mute_state_{mig_pid}.json"
            mig_snap.write_text(json.dumps([
                {
                    "device_id": "__nonexistent_dev_mig__",
                    "session_instance_id": "legacy_unmuted",
                    "pid": mig_pid,
                    "orig_muted": True,
                    "version": "legacy-ver-1",
                }
            ]), encoding="utf-8")
            mig_mp4 = Path(td) / "mig_record.mp4"
            mig_mp4.write_bytes(b"\x00\x00\x00\x18ftypmp42")

            def _mig_rpc(_pipe, payload, timeout_s=None):
                op = payload.get("op")
                if op == "status":
                    return {"ok": True, "pid": mig_pid, "state": "idle", "recording": False}
                if op == "audio_status":
                    return {"ok": True, "active": False}
                if op == "start":
                    return {
                        "ok": True, "pid": mig_pid, "state": "recording", "recording": True,
                        "session_id": 77, "request_id": payload["request_id"],
                    }
                if op == "wait":
                    return {
                        "ok": True, "pid": mig_pid, "state": "completed", "recording": False,
                        "session_id": 77, "output_path": str(mig_mp4),
                        "encoded_frames": 5, "expected_frames": 5, "stop_reason": "max_frames_reached",
                    }
                return {"ok": True}

            with mock.patch.object(host, "_mute_state_file", return_value=mig_snap), \
                 mock.patch.object(host, "set_process_audio_mute", return_value=({}, [])), \
                 mock.patch.object(host, "pipe_rpc", side_effect=_mig_rpc), \
                 mock.patch.object(host, "probe_video_file", return_value={"streams": [{"width": 1920, "height": 1080, "nb_read_frames": "5"}]}):
                rc_mig, _, err_mig = self._run_cli([
                    "--pid", str(mig_pid), "--pipe", rf"\\.\pipe\ue4ss_capture_{mig_pid}",
                    "--mute-boot", "record", "-o", str(mig_mp4),
                ])
            self.assertEqual(rc_mig, 1, err_mig)
            self.assertTrue(mig_snap.exists(), "Legacy snapshot must remain preserved when session is vanished")
            mig_rows = json.loads(mig_snap.read_text(encoding="utf-8"))
            self.assertEqual(len(mig_rows), 1)
            self.assertNotIn("applied_muted", mig_rows[0])

            # Post-stop fallback branch on WasapiMuteWatcher must also not assume applied_muted=True for unconfirmed keys.
            fb_pid = 6108
            fb_key = ("__nonexistent_dev_fb__", "legacy_fb", fb_pid)
            w_fb = host.WasapiMuteWatcher(
                root_pid=fb_pid,
                snapshot_pid=fb_pid,
                in_memory_snapshot={fb_key: True},
                persist_snapshot_file=False,
                sweep_interval_s=60.0,
            )
            w_fb.start(timeout_s=5.0)
            w_fb.stop(timeout_s=5.0)
            with mock.patch.object(
                host, "restore_process_audio_mute",
                return_value={"restored": 0, "preserved_muted": 0, "skipped_untracked": 0, "sessions": []},
            ):
                with self.assertRaises(host.CaptureError):
                    w_fb.restore_and_stop(owned_only=True, timeout_s=5.0)

            # 6. Failed re-mute (AUDCLNT_E_DEVICE_INVALIDATED) + failed rollback must preserve prior applied_muted=False
            #    instead of writing applied_muted=True, so restore stays fail-closed until the session returns.
            dev_pid = 6109
            dev_snap = Path(td) / f"uecap_mute_state_{dev_pid}.json"
            dev_state = {("dev_inv", "inst_inv", dev_pid): True}
            dev_mode = {"phase": "ok"}

            class _DevInvalidBackend(host._ComWasapiBackend):
                def _visit_render_sessions(self, target_pids, callback, *, include_cross_proc_ancestors=False):
                    if dev_mode["phase"] == "vanished":
                        return
                    for (d_id, i_id, p_id), cur_val in list(dev_state.items()):
                        if p_id not in target_pids:
                            continue
                        def _get(_k=(d_id, i_id, p_id)):
                            return dev_state[_k]
                        def _set(val, _k=(d_id, i_id, p_id)):
                            if dev_mode["phase"] == "fail_mute" and val is True:
                                dev_mode["phase"] = "vanished"
                                raise host.CaptureError("ISimpleAudioVolume::SetMute failed: 0x88890004")
                            dev_state[_k] = bool(val)
                        callback(d_id, i_id, p_id, _get, _set, False, False)

            inv_be = _DevInvalidBackend()
            with mock.patch.object(host, "_mute_state_file", return_value=dev_snap), \
                 mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", inv_be), \
                 mock.patch.object(host, "_process_tree", return_value=[dev_pid]), \
                 mock.patch.object(host, "_live_pauses_locked", return_value={}):
                rc_u, _, err_u = self._run_cli(["--pid", str(dev_pid), "mute-process", "--mode", "unmute"])
                self.assertEqual(rc_u, 0, err_u)
                self.assertFalse(dev_state[("dev_inv", "inst_inv", dev_pid)])

                dev_mode["phase"] = "fail_mute"
                rc_m, _, err_m = self._run_cli(["--pid", str(dev_pid), "mute-process", "--mode", "mute"])
                self.assertEqual(rc_m, 1, err_m)
                self.assertTrue(dev_snap.exists())
                saved_inv = json.loads(dev_snap.read_text(encoding="utf-8"))
                self.assertEqual(len(saved_inv), 1)
                self.assertIs(saved_inv[0]["orig_muted"], True)
                self.assertIs(saved_inv[0].get("applied_muted"), False)

                # While device remains unavailable, restore fails closed and retains snapshot.
                rc_r1, _, err_r1 = self._run_cli(["--pid", str(dev_pid), "mute-process", "--mode", "restore"])
                self.assertEqual(rc_r1, 1, err_r1)
                self.assertTrue(dev_snap.exists())

                # Once endpoint returns, restore recovers orig_muted=True and clears snapshot.
                dev_mode["phase"] = "ok"
                rc_r2, _, err_r2 = self._run_cli(["--pid", str(dev_pid), "mute-process", "--mode", "restore"])
                self.assertEqual(rc_r2, 0, err_r2)
                self.assertTrue(dev_state[("dev_inv", "inst_inv", dev_pid)])
                self.assertFalse(dev_snap.exists())

            # 7. Multi-session partial rollback: session A succeeds mute then rolls back to False, while
            #    session B fails mute with 0x88890004 (both when B vanishes on rollback AND when rollback throws on B).
            #    Snapshot MUST record applied_muted=False for A (not stale True) so vanishing A stays protected!
            for rb_b_behavior in ("vanish_b", "throw_b"):
                ms_pid = 6110 if rb_b_behavior == "vanish_b" else 6111
                ms_snap = Path(td) / f"uecap_mute_state_{ms_pid}.json"
                key_a = ("dev_a", "inst_a", ms_pid)
                key_b = ("dev_b", "inst_b", ms_pid)
                ms_state = {key_a: True, key_b: True}
                ms_phase = {"mode": "ok"}

                class _MultiDevBackend(host._ComWasapiBackend):
                    def _visit_render_sessions(self, target_pids, callback, *, include_cross_proc_ancestors=False):
                        for k in (key_a, key_b):
                            if k[2] not in target_pids:
                                continue
                            if ms_phase["mode"] == "vanish_b" and k == key_b:
                                continue
                            if ms_phase["mode"] == "vanish_a" and k == key_a:
                                continue
                            if ms_phase["mode"] == "vanish_both":
                                continue
                            def _get(_k=k):
                                return ms_state[_k]
                            def _set(val, _k=k):
                                if ms_phase["mode"] == "fail_mute_b" and _k == key_b and val is True:
                                    ms_phase["mode"] = rb_b_behavior
                                    raise host.CaptureError("ISimpleAudioVolume::SetMute failed: 0x88890004")
                                if ms_phase["mode"] == "throw_b" and _k == key_b:
                                    raise host.CaptureError("ISimpleAudioVolume::SetMute rollback failed: 0x88890004")
                                ms_state[_k] = bool(val)
                            callback(k[0], k[1], k[2], _get, _set, False, False)

                ms_be = _MultiDevBackend()
                with mock.patch.object(host, "_mute_state_file", return_value=ms_snap), \
                     mock.patch.object(host, "_DEFAULT_WASAPI_BACKEND", ms_be), \
                     mock.patch.object(host, "_process_tree", return_value=[ms_pid]), \
                     mock.patch.object(host, "_live_pauses_locked", return_value={}):
                    rc_mu, _, err_mu = self._run_cli(["--pid", str(ms_pid), "mute-process", "--mode", "unmute"])
                    self.assertEqual(rc_mu, 0, (rb_b_behavior, err_mu))
                    self.assertFalse(ms_state[key_a])
                    self.assertFalse(ms_state[key_b])

                    ms_phase["mode"] = "fail_mute_b"
                    rc_mm, _, err_mm = self._run_cli(["--pid", str(ms_pid), "mute-process", "--mode", "mute"])
                    self.assertEqual(rc_mm, 1, (rb_b_behavior, err_mm))
                    self.assertFalse(ms_state[key_a], f"A must have rolled back to False ({rb_b_behavior})")
                    self.assertFalse(ms_state[key_b])
                    self.assertTrue(ms_snap.exists())
                    rows_ms = {(r["device_id"], r["session_instance_id"], r["pid"]): r for r in json.loads(ms_snap.read_text(encoding="utf-8"))}
                    self.assertIs(rows_ms[key_a].get("orig_muted"), True, (rb_b_behavior, rows_ms))
                    self.assertIs(rows_ms[key_a].get("applied_muted"), False, (rb_b_behavior, rows_ms))
                    self.assertIs(rows_ms[key_b].get("orig_muted"), True, (rb_b_behavior, rows_ms))
                    self.assertIs(rows_ms[key_b].get("applied_muted"), False, (rb_b_behavior, rows_ms))

                    # If A vanishes before next restore while B is restored, A's snapshot entry MUST stay preserved!
                    ms_phase["mode"] = "vanish_a"
                    rc_mr1, _, err_mr1 = self._run_cli(["--pid", str(ms_pid), "mute-process", "--mode", "restore"])
                    self.assertEqual(rc_mr1, 1, (rb_b_behavior, err_mr1))
                    self.assertTrue(ms_state[key_b], "B should be restored to True")
                    self.assertTrue(ms_snap.exists())
                    rem_rows = json.loads(ms_snap.read_text(encoding="utf-8"))
                    self.assertEqual(len(rem_rows), 1, rem_rows)
                    self.assertEqual(rem_rows[0]["device_id"], "dev_a")
                    self.assertIs(rem_rows[0].get("applied_muted"), False)

                    # Once A returns, retry restore sets A back to True and clears snapshot.
                    ms_phase["mode"] = "ok"
                    rc_mr2, _, err_mr2 = self._run_cli(["--pid", str(ms_pid), "mute-process", "--mode", "restore"])
                    self.assertEqual(rc_mr2, 0, (rb_b_behavior, err_mr2))
                    self.assertTrue(ms_state[key_a])
                    self.assertFalse(ms_snap.exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
